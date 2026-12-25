// SPDX-License-Identifier: MIT
// liboneios-display.so: the native half of OneiOSDisplay (java/OneiOSDisplay.java). It owns the
// socket, the mapped frame and the copy into the layer's buffers; the Java half owns the layers.
#define _GNU_SOURCE
#include "xhd.h"
#include <android/native_window.h>
#include <android/hardware_buffer.h>
#include <android/native_window_jni.h>
#include <android/surface_control.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FORMAT_BGRA_8888 5              // HAL_PIXEL_FORMAT_BGRA_8888: the guest's bytes as they are; not for surfaceflinger (xhd.h)
#define FORMAT_RGBX_8888 2
#define FORMAT_RGBA_8888 1

struct context { int fd; struct xhd_frame frame; };

// SIGTERM, SIGINT and SIGHUP end the run loop through a pipe, so the Java half removes the layers.
static int signal_pipe[2] = { -1, -1 };
static volatile int stopping;
static void on_signal(int number)
{
  int saved = errno;
  char byte = (char)number;
  stopping = 1;
  if (signal_pipe[1] >= 0 && write(signal_pipe[1], &byte, 1) < 0) { }
  errno = saved;
}

JNIEXPORT jlong JNICALL Java_OneiOSDisplay_nOpen(JNIEnv *env, jclass type, jstring socket_path, jint wait_ms)
{
  (void)type;
  if (signal_pipe[0] < 0 && !pipe2(signal_pipe, O_CLOEXEC | O_NONBLOCK)) {
    struct sigaction action = { .sa_handler = on_signal, .sa_flags = SA_RESTART };
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGHUP, &action, NULL);
  }
  const char *path = (*env)->GetStringUTFChars(env, socket_path, NULL);
  if (!path) return 0;
  struct context *c = calloc(1, sizeof *c);
  int fd = c ? xhd_connect(path, wait_ms, &stopping) : -ENOMEM;
  if (fd < 0) fprintf(stderr, "oneios-display: %s: %s\n", path, stopping ? "stopped while waiting" : strerror(-fd));
  (*env)->ReleaseStringUTFChars(env, socket_path, path);
  if (fd < 0) { free(c); return 0; }
  c->fd = fd;
  c->frame.memfd = -1;
  return (jlong)(intptr_t)c;
}

// Reports the panel's mode, then takes xnuhost's hello. JNI_FALSE: no usable hello (nClose is still the caller's).
JNIEXPORT jboolean JNICALL Java_OneiOSDisplay_nHello(JNIEnv *env, jclass type, jlong handle, jint width, jint height, jint hz)
{
  (void)env; (void)type;
  struct context *c = (struct context *)(intptr_t)handle;
  int error = xhd_send_panel(c->fd, (uint32_t)width, (uint32_t)height, (uint32_t)hz);
  if (error) fprintf(stderr, "oneios-display: the panel's mode could not be sent: %s\n", strerror(-error));
  error = xhd_recv_hello(c->fd, &c->frame, 10000);
  if (error) fprintf(stderr, "oneios-display: no usable hello from xnuhost: %s\n", strerror(-error));
  return error ? JNI_FALSE : JNI_TRUE;
}

JNIEXPORT jintArray JNICALL Java_OneiOSDisplay_nInfo(JNIEnv *env, jclass type, jlong handle)
{
  (void)type;
  struct context *c = (struct context *)(intptr_t)handle;
  jint values[4] = { (jint)c->frame.width, (jint)c->frame.height, (jint)c->frame.stride, (jint)c->frame.format };
  jintArray array = (*env)->NewIntArray(env, 4);
  if (array) (*env)->SetIntArrayRegion(env, array, 0, 4, values);
  return array;
}

JNIEXPORT jintArray JNICALL Java_OneiOSDisplay_nFit(JNIEnv *env, jclass type, jint sw, jint sh, jint dw, jint dh)
{
  (void)type;
  struct xhd_fit fit;
  xhd_fit((uint32_t)sw, (uint32_t)sh, (uint32_t)dw, (uint32_t)dh, &fit);
  jint values[4] = { (jint)fit.x, (jint)fit.y, (jint)fit.w, (jint)fit.h };
  jintArray array = (*env)->NewIntArray(env, 4);
  if (array) (*env)->SetIntArrayRegion(env, array, 0, 4, values);
  return array;
}

// ---- the present path without the CPU caches' maintenance (ONEIOS_DISPLAY_PRESENT=ahb; default: the window path) ----
// The window's buffers are the CPU's cached ones: each lock and post cleans and invalidates the caches over the whole
// buffer whatever the damage (OneOS cdb297bbf measured 85% of the helper's time on the S25). Here the frames go into
// AHardwareBuffers of this process that the CPU only writes (CPU_WRITE_RARELY: nothing to maintain), on a child surface
// of the layer's window (ASurfaceControl_createFromWindow), posted with ASurfaceTransaction. Each buffer gets what it
// misses: the damage of every frame since it was last filled. Three buffers, at most two transactions in flight, a
// buffer filled again only after the compositor's release fence. Any failure here: NULL, and the window path runs.
#define AHB_SLOTS 3

struct ahb_present {
  ASurfaceControl *sc;
  AHardwareBuffer *buffer[AHB_SLOTS];
  uint32_t stride[AHB_SLOTS];          // in pixels
  int release[AHB_SLOTS];              // the compositor's release fence for each buffer, or -1
  struct xhd_rect stale[AHB_SLOTS];    // what each buffer misses
  int shown, layout, inflight, wake[2];
  pthread_mutex_t lock;
};
struct ahb_done { struct ahb_present *p; int replaced; };

// Runs on a binder thread. p is alive while inflight > 0, so the wake byte is written before the count drops.
static void ahb_completed(void *context, ASurfaceTransactionStats *stats)
{
  struct ahb_done *done = context;
  struct ahb_present *p = done->p;
  int fence = ASurfaceTransactionStats_getPreviousReleaseFenceFd(stats, p->sc);   // the buffer this one replaced
  pthread_mutex_lock(&p->lock);
  if (done->replaced >= 0) {
    if (p->release[done->replaced] >= 0) close(p->release[done->replaced]);
    p->release[done->replaced] = fence;
  } else if (fence >= 0) {
    close(fence);
  }
  char byte = 1;
  if (p->wake[1] >= 0 && write(p->wake[1], &byte, 1) < 0) { }
  p->inflight--;
  pthread_mutex_unlock(&p->lock);
  free(done);
}

static int ahb_inflight(struct ahb_present *p)
{
  pthread_mutex_lock(&p->lock);
  int n = p->inflight;
  pthread_mutex_unlock(&p->lock);
  return n;
}

static void ahb_wait(struct ahb_present *p, int ms)
{
  struct pollfd w = { p->wake[0], POLLIN, 0 };
  if (poll(&w, 1, ms) > 0) {
    char sink[16];
    while (read(p->wake[0], sink, sizeof sink) > 0) { }
  }
}

static void ahb_close(struct ahb_present *p)
{
  if (p->sc) {
    ASurfaceTransaction *t = ASurfaceTransaction_create();
    if (t) {
      ASurfaceTransaction_setVisibility(t, p->sc, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
      ASurfaceTransaction_reparent(t, p->sc, NULL);
      ASurfaceTransaction_apply(t);
      ASurfaceTransaction_delete(t);
    }
  }
  // The completions refer to p: it is let go only when none is left (else kept: the process ends soon anyway).
  for (int i = 0; i < 20 && p->wake[0] >= 0 && ahb_inflight(p) > 0; i++) ahb_wait(p, 50);
  if (ahb_inflight(p) > 0) return;
  for (int k = 0; k < AHB_SLOTS; k++) {
    if (p->buffer[k]) AHardwareBuffer_release(p->buffer[k]);
    if (p->release[k] >= 0) close(p->release[k]);
  }
  if (p->sc) ASurfaceControl_release(p->sc);
  if (p->wake[0] >= 0) { close(p->wake[0]); close(p->wake[1]); }
  pthread_mutex_destroy(&p->lock);
  free(p);
}

// The buffers and the child surface; NULL when this phone does not give them (the window path then).
static struct ahb_present *ahb_open(ANativeWindow *window, const struct xhd_frame *f, int format)
{
  if (f->format != XHD_FORMAT_BGRX || (format != FORMAT_BGRA_8888 && format != FORMAT_RGBX_8888)) return NULL;
  struct ahb_present *p = calloc(1, sizeof *p);
  if (!p) return NULL;
  pthread_mutex_init(&p->lock, NULL);
  p->shown = -1;
  p->wake[0] = p->wake[1] = -1;
  for (int k = 0; k < AHB_SLOTS; k++) {
    p->release[k] = -1;
    p->stale[k] = (struct xhd_rect){ 0, 0, f->width, f->height };
  }
  AHardwareBuffer_Desc d = { .width = f->width, .height = f->height, .layers = 1, .format = (uint32_t)format,
                             .usage = AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY | AHARDWAREBUFFER_USAGE_CPU_READ_NEVER |
                                      AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY };
  if (!AHardwareBuffer_isSupported(&d)) {
    d.format = FORMAT_RGBX_8888;
    if (!AHardwareBuffer_isSupported(&d)) {
      fprintf(stderr, "oneios-display: no write-only buffers here: the window path\n");
      ahb_close(p);
      return NULL;
    }
  }
  p->layout = (int)d.format;
  p->sc = ASurfaceControl_createFromWindow(window, "OneiOS frame");
  int ok = p->sc != NULL && !pipe2(p->wake, O_CLOEXEC | O_NONBLOCK);
  if (!p->sc) fprintf(stderr, "oneios-display: no child surface of the layer's window (ASurfaceControl_createFromWindow)\n");
  for (int k = 0; ok && k < AHB_SLOTS; k++) {
    int failed = AHardwareBuffer_allocate(&d, &p->buffer[k]);
    ok = !failed;
    if (ok) {
      AHardwareBuffer_Desc got;
      AHardwareBuffer_describe(p->buffer[k], &got);
      p->stride[k] = got.stride;
    } else {
      fprintf(stderr, "oneios-display: buffer %d of %ux%u format %u: AHardwareBuffer_allocate %d\n", k, d.width, d.height, d.format, failed);
    }
  }
  if (!ok) {
    fprintf(stderr, "oneios-display: the write-only buffers or the child surface could not be made: the window path\n");
    ahb_close(p);
    return NULL;
  }
  fprintf(stderr, "oneios-display: %d write-only buffers (format %u, CPU_WRITE_RARELY: no CPU cache to maintain) on a child surface\n",
          AHB_SLOTS, d.format);
  return p;
}

// One frame: damage d goes into the next buffer together with what that buffer misses, then it is posted. 0, or -1.
static int ahb_post(struct ahb_present *p, const struct xhd_frame *f, struct xhd_rect d, int first)
{
  for (int k = 0; k < AHB_SLOTS; k++) xhd_rect_union(&p->stale[k], &d);
  for (int i = 0; i < 40 && ahb_inflight(p) >= 2; i++) ahb_wait(p, 25);     // at most two in flight (a second or so)
  const int k = (p->shown + 1) % AHB_SLOTS;
  pthread_mutex_lock(&p->lock);
  int fence = p->release[k];
  p->release[k] = -1;
  pthread_mutex_unlock(&p->lock);
  if (fence >= 0) {
    struct pollfd w = { fence, POLLIN, 0 };
    poll(&w, 1, 200);
    close(fence);
  }
  struct xhd_rect r = p->stale[k];
  if (!xhd_rect_clip(&r, f->width, f->height)) return -1;
  ARect area = { (int32_t)r.x, (int32_t)r.y, (int32_t)(r.x + r.w), (int32_t)(r.y + r.h) };
  void *bits = NULL;
  if (AHardwareBuffer_lock(p->buffer[k], AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY, -1, &area, &bits) || !bits) return -1;
  xhd_copy(bits, (size_t)p->stride[k] * 4, f->pixels, f->stride, r, p->layout != FORMAT_BGRA_8888);
  int written = -1;
  if (AHardwareBuffer_unlock(p->buffer[k], &written)) return -1;
  p->stale[k] = (struct xhd_rect){ 0, 0, 0, 0 };
  ASurfaceTransaction *t = ASurfaceTransaction_create();
  struct ahb_done *done = malloc(sizeof *done);
  if (!t || !done) {
    if (written >= 0) close(written);
    free(done);
    if (t) ASurfaceTransaction_delete(t);
    return -1;
  }
  ASurfaceTransaction_setBuffer(t, p->sc, p->buffer[k], written);           // the transaction owns the fence
  ARect damage = { (int32_t)d.x, (int32_t)d.y, (int32_t)(d.x + d.w), (int32_t)(d.y + d.h) };
  ASurfaceTransaction_setDamageRegion(t, p->sc, &damage, 1);
  if (first) {
    ASurfaceTransaction_setVisibility(t, p->sc, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
    ASurfaceTransaction_setBufferTransparency(t, p->sc, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
  }
  *done = (struct ahb_done){ p, p->shown };
  ASurfaceTransaction_setOnComplete(t, done, ahb_completed);
  pthread_mutex_lock(&p->lock);
  p->inflight++;
  pthread_mutex_unlock(&p->lock);
  ASurfaceTransaction_apply(t);
  ASurfaceTransaction_delete(t);
  p->shown = k;
  return 0;
}

// Posts frames until the socket closes (0), a signal asks to stop (1) or xnuhost says a newer helper took over (2);
// negative on an error.
// Pacing: the next buffer is only handed out when surfaceflinger has taken the last one, so
// ANativeWindow_lock blocks to the panel's vsync, and every flush that came meanwhile is one post.
JNIEXPORT jint JNICALL Java_OneiOSDisplay_nRun(JNIEnv *env, jclass type, jlong handle, jobject surface, jint format)
{
  (void)type;
  struct context *c = (struct context *)(intptr_t)handle;
  const struct xhd_frame *f = &c->frame;
  ANativeWindow *window = ANativeWindow_fromSurface(env, surface);
  if (!window) { fprintf(stderr, "oneios-display: no native window for the layer\n"); return -1; }
  ANativeWindow_setBuffersGeometry(window, (int32_t)f->width, (int32_t)f->height, format);
  // ONEIOS_DISPLAY_PRESENT=ahb: the write-only buffers (above); unset or anything else: the window path, as before.
  const char *present = getenv("ONEIOS_DISPLAY_PRESENT");
  struct ahb_present *ahb = present && !strcmp(present, "ahb") ? ahb_open(window, f, format) : NULL;
  struct xhd_rect pending = { 0, 0, f->width, f->height };
  unsigned long frames = 0;
  bool other_tried = false;
  int result;
  for (;;) {
    struct pollfd fds[2] = { { c->fd, POLLIN, 0 }, { signal_pipe[0], POLLIN, 0 } };
    int ready = poll(fds, 2, pending.w ? 0 : -1);
    if (ready < 0 && errno != EINTR) { result = -3; break; }
    if (stopping || (ready > 0 && fds[1].revents)) { result = 1; break; }
    int drained = xhd_drain(c->fd, f, &pending);
    if (drained == XHD_DRAIN_LEAVE) { result = 2; break; }
    if (drained < 0) { result = 0; break; }
    if (!pending.w) continue;
    if (ahb) {
      if (ahb_post(ahb, f, pending, frames == 0)) {
        fprintf(stderr, "oneios-display: a write-only buffer could not be posted\n");
        result = -2;
        break;
      }
      if (frames++ == 0) fprintf(stderr, "oneios-display: first frame posted (write-only buffers, %ux%u)\n", f->width, f->height);
      pending = (struct xhd_rect){ 0, 0, 0, 0 };
      continue;
    }
    // The first posts fill whole buffers; after that the window copies back what the last frame
    // had and hands out the rectangle that has to be drawn (it may be larger than what was asked).
    ARect dirty = { (int32_t)pending.x, (int32_t)pending.y, (int32_t)(pending.x + pending.w), (int32_t)(pending.y + pending.h) };
    if (frames < 4) dirty = (ARect){ 0, 0, (int32_t)f->width, (int32_t)f->height };
    ANativeWindow_Buffer buffer;
    int error = ANativeWindow_lock(window, &buffer, &dirty);
    if (error) {
      if (frames == 0 && !other_tried) {                       // no buffers in this format here: the other byte order
        other_tried = true;
        int other = format == FORMAT_BGRA_8888 ? FORMAT_RGBX_8888 : FORMAT_BGRA_8888;
        fprintf(stderr, "oneios-display: no buffer in format %d (%d), using %d\n", format, error, other);
        format = other;
        ANativeWindow_setBuffersGeometry(window, (int32_t)f->width, (int32_t)f->height, format);
        continue;
      }
      fprintf(stderr, "oneios-display: the layer's buffer could not be locked (%d)\n", error);
      result = -2;
      break;
    }
    struct xhd_rect r = { 0, 0, 0, 0 };
    if (dirty.left < 0) dirty.left = 0;
    if (dirty.top < 0) dirty.top = 0;
    if (dirty.right > dirty.left && dirty.bottom > dirty.top) {
      r = (struct xhd_rect){ (uint32_t)dirty.left, (uint32_t)dirty.top, (uint32_t)(dirty.right - dirty.left), (uint32_t)(dirty.bottom - dirty.top) };
      uint32_t width = (uint32_t)buffer.width < f->width ? (uint32_t)buffer.width : f->width;
      uint32_t height = (uint32_t)buffer.height < f->height ? (uint32_t)buffer.height : f->height;
      if (buffer.width > 0 && buffer.height > 0 && buffer.stride >= buffer.width && xhd_rect_clip(&r, width, height))
        xhd_copy(buffer.bits, (size_t)buffer.stride * 4, f->pixels, f->stride, r, buffer.format != FORMAT_BGRA_8888);
    }
    ANativeWindow_unlockAndPost(window);
    if (frames++ == 0)
      fprintf(stderr, "oneios-display: first frame posted (%dx%d buffer, stride %d, format %d)\n", buffer.width, buffer.height, buffer.stride, buffer.format);
    pending = (struct xhd_rect){ 0, 0, 0, 0 };
  }
  if (ahb) ahb_close(ahb);
  ANativeWindow_release(window);
  fprintf(stderr, "oneios-display: %s after %lu frames\n", result == 0 ? "the socket closed" : result == 1 ? "asked to stop" : result == 2 ? "a newer helper took over" : "error", frames);
  return result;
}

// ---- the helper's own buffers ----------------------------------------------------------------------------------------
// Instead of copying the memfd's frame into the layer's buffer queue, the helper allocates RING_BUFFERS Android buffers,
// hands xnuhost their dma-bufs (xhd.h: buffer, ready), and shows whichever buffer xnuhost names (show) with
// ASurfaceTransaction_setBufferWithRelease; when surfaceflinger lets one go, it goes back to xnuhost with its release
// fence (release). xnuhost writes the guest's frame straight into the buffers, so the frame is copied once, not twice.
// Needs ASurfaceControl_fromJava (Android 14) and setBufferWithRelease (Android 16), looked up at run time.
#include <android/hardware_buffer.h>
#include <android/surface_control.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/socket.h>
#include <time.h>

#define RING_BUFFERS 4
#define RING_UNSUPPORTED (-100)            // nRunRing: no ring here; the caller runs the copying loop

typedef struct { int version, numFds, numInts, data[]; } ring_native_handle;
typedef const ring_native_handle *(*ring_get_handle_fn)(const AHardwareBuffer *);
typedef ASurfaceControl *(*ring_from_java_fn)(JNIEnv *, jobject);
typedef void (*ring_set_release_fn)(ASurfaceTransaction *, ASurfaceControl *, AHardwareBuffer *, int, void *, void (*)(void *, int));

static pthread_mutex_t ring_lock = PTHREAD_MUTEX_INITIALIZER;
static int ring_fd = -1;                   // xnuhost's socket while the ring runs (release callbacks come on binder threads)
static unsigned long ring_released;

static void ring_release(void *context, int fence)
{
  uintptr_t v = (uintptr_t)context;
  struct xhd_message m = { { 'X', 'H', 'D', 'R' }, (uint32_t)(v & 0xff), (uint32_t)(v >> 8), fence >= 0, 0 };
  pthread_mutex_lock(&ring_lock);
  if (ring_fd >= 0) xhd_send_fd(ring_fd, &m, fence);
  ring_released++;
  pthread_mutex_unlock(&ring_lock);
  if (fence >= 0) close(fence);
}

static long long ring_now_ms(void)
{
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

JNIEXPORT jint JNICALL Java_OneiOSDisplay_nRunRing(JNIEnv *env, jclass type, jlong handle, jobject layer)
{
  (void)type;
  struct context *c = (struct context *)(intptr_t)handle;
  const struct xhd_frame *f = &c->frame;
  void *nw = dlopen("libnativewindow.so", RTLD_NOW);
  ring_get_handle_fn get_handle = nw ? (ring_get_handle_fn)dlsym(nw, "AHardwareBuffer_getNativeHandle") : NULL;
  ring_from_java_fn from_java = (ring_from_java_fn)dlsym(RTLD_DEFAULT, "ASurfaceControl_fromJava");
  ring_set_release_fn set_release = (ring_set_release_fn)dlsym(RTLD_DEFAULT, "ASurfaceTransaction_setBufferWithRelease");
  if (!get_handle || !from_java || !set_release) {
    fprintf(stderr, "oneios-display: own buffers: not on this Android (getNativeHandle %p, fromJava %p, setBufferWithRelease %p)\n",
            (void *)get_handle, (void *)from_java, (void *)set_release);
    return RING_UNSUPPORTED;
  }
  // The buffers: R,G,B,A, written by xnuhost's CPU in that order (XHD_BUFFER_RGBX), shown by the composer or composed by
  // surfaceflinger's RenderEngine; not B,G,R,A, which Android 16's first release cannot compose on a GLES RenderEngine (xhd.h).
  AHardwareBuffer *buffers[RING_BUFFERS] = { 0 };
  int result = RING_UNSUPPORTED;
  unsigned made = 0;
  const char *cpu = getenv("ASOFT_DISPLAY_CPU");    // experiments: "often" (cached), "rarely" (default)
  const uint64_t cpu_usage = cpu && !strcmp(cpu, "often") ? AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN : AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY;
  for (; made < RING_BUFFERS; made++) {
    AHardwareBuffer_Desc d = { .width = f->width, .height = f->height, .layers = 1, .format = FORMAT_RGBA_8888,
                               .usage = cpu_usage | AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE };
    int error = AHardwareBuffer_allocate(&d, &buffers[made]);
    if (error) { fprintf(stderr, "oneios-display: own buffers: allocation %u refused (%d)\n", made, error); break; }
    AHardwareBuffer_describe(buffers[made], &d);
    const ring_native_handle *h = get_handle(buffers[made]);
    off_t size = h && h->numFds > 0 ? lseek(h->data[0], 0, SEEK_END) : -1;
    if (!h || size < (off_t)((size_t)d.stride * 4 * d.height)) {
      fprintf(stderr, "oneios-display: own buffers: buffer %u has no dma-buf of its size (%d fds, %lld bytes)\n", made, h ? h->numFds : -1, (long long)size);
      AHardwareBuffer_release(buffers[made]);
      buffers[made] = NULL;
      break;
    }
    struct xhd_message b = { { 'X', 'H', 'D', 'B' }, made | XHD_BUFFER_RGBX, d.width, d.height, d.stride * 4 };
    if (xhd_send_fd(c->fd, &b, h->data[0])) { AHardwareBuffer_release(buffers[made]); buffers[made] = NULL; break; }
    if (made == 0) fprintf(stderr, "oneios-display: own buffers: %ux%u, stride %u, %lld bytes each, CPU writes %s\n", d.width, d.height, d.stride,
                           (long long)size, cpu_usage == AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN ? "often (cached)" : "rarely");
  }
  if (made >= 2) {
    struct xhd_message go = { { 'X', 'H', 'D', 'G' }, made, 0, 0, 0 }, answer;
    if (!xhd_send_fd(c->fd, &go, -1) && !xhd_wait_kind(c->fd, "XHDA", &answer, 3000) && answer.a == made) result = 0;
    else fprintf(stderr, "oneios-display: own buffers: xnuhost did not take them (an older xnuhost, or one without R,G,B,A buffers): copying from the memfd\n");
  }
  if (result == RING_UNSUPPORTED) {
    for (unsigned i = 0; i < made; i++) AHardwareBuffer_release(buffers[i]);
    return result;
  }
  ASurfaceControl *sc = from_java(env, layer);
  pthread_mutex_lock(&ring_lock);
  ring_fd = c->fd;
  ring_released = 0;
  pthread_mutex_unlock(&ring_lock);
  fprintf(stderr, "oneios-display: own buffers: %u, xnuhost writes the frames into them\n", made);
  unsigned long shown = 0, noted = 0;
  long long since = ring_now_ms();
  for (;;) {
    struct pollfd fds[2] = { { c->fd, POLLIN, 0 }, { signal_pipe[0], POLLIN, 0 } };
    int ready = poll(fds, 2, -1);
    if (ready < 0 && errno != EINTR) { result = -3; break; }
    if (stopping || (ready > 0 && fds[1].revents)) { result = 1; break; }
    struct xhd_message m;
    ssize_t n = recv(c->fd, &m, sizeof m, MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
    if (n <= 0) { fprintf(stderr, "oneios-display: xnuhost closed the socket\n"); result = 0; break; }
    if (n == (ssize_t)sizeof m && !memcmp(m.magic, "XHDX", 4)) { result = 2; break; }       // a newer helper took over
    if (n != (ssize_t)sizeof m || memcmp(m.magic, "XHDS", 4) || m.a >= made) continue;          // flushes: the memfd's, not shown now
    ASurfaceTransaction *t = ASurfaceTransaction_create();
    set_release(t, sc, buffers[m.a], -1, (void *)(uintptr_t)(m.a | (uintptr_t)m.b << 8), ring_release);
    ASurfaceTransaction_apply(t);
    ASurfaceTransaction_delete(t);
    if (shown++ == 0) fprintf(stderr, "oneios-display: first frame shown from its own buffer %u\n", m.a);
    long long now = ring_now_ms();
    if (now - since >= 10000) {
      pthread_mutex_lock(&ring_lock);
      unsigned long back = ring_released;
      pthread_mutex_unlock(&ring_lock);
      fprintf(stderr, "oneios-display: %lld s: shown %lu, back %lu\n", (now - since) / 1000, shown - noted, back);
      noted = shown;
      since = now;
    }
  }
  pthread_mutex_lock(&ring_lock);
  ring_fd = -1;                                 // late release callbacks (the layer's removal) send nothing
  pthread_mutex_unlock(&ring_lock);
  ASurfaceControl_release(sc);
  for (unsigned i = 0; i < made; i++) AHardwareBuffer_release(buffers[i]);     // the transactions hold their own references
  fprintf(stderr, "oneios-display: %s after %lu frames in its own buffers\n", result == 0 ? "the socket closed" : result == 1 ? "asked to stop" : result == 2 ? "a newer helper took over" : "error", shown);
  return result;
}

JNIEXPORT void JNICALL Java_OneiOSDisplay_nClose(JNIEnv *env, jclass type, jlong handle)
{
  (void)env; (void)type;
  struct context *c = (struct context *)(intptr_t)handle;
  if (!c) return;
  close(c->fd);
  xhd_frame_close(&c->frame);
  free(c);
}
