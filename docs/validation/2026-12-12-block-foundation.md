# Block foundation validation · 2026-12-12

[Current progress](../../PROGRESS.md) · [Current Rust development guide](../development.md) · [Historical M1 scope](https://github.com/LeafStor/LeafStor/blob/2144abd/docs/first-milestone.md)

**Historical execution evidence.** This report describes the C prototype recorded in [revision `2144abd`](https://github.com/LeafStor/LeafStor/tree/2144abd). Its compiler names and commands apply to that revision. LeafStor's current implementation is Rust; use the current development guide above for builds and tests.

We tested that block-volume prototype on **Ubuntu 24.04.5 LTS (x86-64)**.
The builds and tests ran without root privileges on branch
`spdk-block-foundation`, based on `d8c563a`.
The [historical development guide](https://github.com/LeafStor/LeafStor/blob/2144abd/docs/development.md) and [Makefile](https://github.com/LeafStor/LeafStor/blob/2144abd/Makefile) describe the commands below.

## Block simulator

| Command | Compiler | Result |
| --- | --- | --- |
| `make test` | GCC 13.3.0 | All 15 deterministic block tests passed. |
| `make sanitize CC=clang` | Clang 18.1.3 | All 15 passed with ASan, leak detection and UBSan enabled. No diagnostics were reported. |

The sanitizer executable contained both `__asan_init` and
`__ubsan_handle_type_mismatch_v1`.

The deterministic cases cover member offsets, reserve preservation, rejected
inputs, identity and geometry, sequential transfer splitting, short I/O,
submission failures, drain-before-close, ownership loss, caller-buffer lifetime,
successful flush survival, unflushed write loss and partial persistence during
a failed flush. The simulator exercises selected outcomes.

## SPDK AIO image

`JOBS=6 bash scripts/build-spdk.sh "$SPDK_DIR"` built SPDK v26.09 at
`0bbb7fe4dccfb31e8d446da8822360704949d1e9` with DPDK 26.03.0.
`make spdk SPDK_DIR="$SPDK_DIR"` linked the harness with GCC 13.3.0.
The SPDK build and the disposable image used ext4.

The first run failed to acquire the single-writer claim. A debugger trace
showed that SPDK's automatic lvol probe had opened a second writable descriptor.
The tested harness disabled automatic examination and claimed the AIO bdev before
writing. It also used a private runtime directory for each DPDK process.

`bash scripts/spdk-smoke.sh` then passed. The 16 MiB image held a 4 MiB
reserve followed by 3,072 volume blocks of 4 KiB each.

- A mismatched fixture ID and a competing advisory lock each prevented opening
  the fixture. The image remained byte-for-byte identical to the baseline.
- Out-of-range writes were rejected before backend submission. The writer
  completed five requests, writing LBAs 0 and 3,071, flushing and reading both.
- A second process opened the same image and read both blocks. An independent
  Python comparison of the entire image after each process found only the two
  expected changes, at member byte offsets 4,194,304 and 16,773,120. The reserve
  retained its sentinel throughout.

## Scope

These checks cover a subset of [M1-01 at the tested revision](https://github.com/LeafStor/LeafStor/blob/2144abd/docs/first-milestone.md#exit-evidence).
The image run exercised a process restart. It did not exercise object
publication, recovery or reclamation. No physical device was bound to SPDK,
so device ownership, hardware barriers and power-loss behavior remain unverified.

AI assisted the implementation and review. The results cover only the
checks listed above.
