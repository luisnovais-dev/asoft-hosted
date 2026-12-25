# CPU placement: `cpu-pin` and `cpu-pin-core-ctl`

Settings of xnuhost (`--set KEY=VALUE`, or a line in the image set's or the runtime's `xnuhost.conf`). Both are read in
`src/config.c` and used in `src/main.c` (`place_mask`).

## `cpu-pin`

- `1` (default): a vCPU and the iOS thread it runs share one host CPU, the rank-th CPU of the vCPU's mask among the
  vCPUs of its kind.
- `0`: a vCPU may run on any CPU of its kind (the cluster mask).
- `2`: bench runs only (no CPU plan): vCPU i on host CPU i.

## `cpu-pin-core-ctl`

Qualcomm's `core_ctl` isolates CPUs by offlining them. A 1:1 pin to an isolated CPU is refused by the kernel with
`EINVAL`. Upstream OneiOS's S23 measurement (its `docs/s23.md`, not reproduced here): 1:1 pins gave 1.5 frames/s with
`EINVAL`; cluster masks gave 14–23 frames/s. Not yet measured on this fork's phone build.

- unset (default): 1:1 pins, as before this key existed.
- `1`: 1:1 pins, explicitly.
- `0`: no 1:1 pin. Each vCPU takes its plan's whole mask, as `cpu-pin=0` does for that vCPU. The iOS thread then runs
  on any CPU of the mask, so the hand-off between the two is no longer a switch on one core.

The key only takes effect while `cpu-pin` is on (`cpu-pin=1`, the default). With `cpu-pin=0` the masks are already
whole, and with `cpu-pin=2` the pins are single CPUs by construction.

The value is accepted as `0`, `1`, `yes`, `no`, `true` or `false`. Anything else is a bad setting.
The command line wins over the image set's `xnuhost.conf`; the image set's value wins over the unset default.

Upstream: OneiOS `38af425c3` adds the key (default unset); its galaxy-s23 row sets `cpu-pin-core-ctl=0`
(`9f26911e6`, `86cdde6d4`). This fork has no device rows, so nothing here sets the value for a device; set it with
`--set cpu-pin-core-ctl=0` or in the image set.

Tests: `tests/test_xnuhost.c` (`test_config`) covers parsing, the unset default and the precedence of the command line
and the image set. The placement itself (`place_mask` in `src/main.c`) is not covered by a host test: `main.c` needs
Linux's `sched_setaffinity` and is not linked into the host test.
