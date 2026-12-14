# Object PUT and GET on a block volume · 2026-12-12

[Current progress](../../PROGRESS.md) · [Current Rust image tests](../development.md#object-image-test) · [Historical M1 requirements](https://github.com/LeafStor/LeafStor/blob/2069121/docs/first-milestone.md#exit-evidence)

**Historical execution evidence.** This report describes the C prototype at [revision `2069121`](https://github.com/LeafStor/LeafStor/tree/2069121). Its compiler names and commands apply to that revision. LeafStor's current implementation is Rust; use the current development guide above for builds and tests.

At revision `2069121`, a new process recovered the bucket, exact key and value using only volume blocks and the expected identity. LeafStor stores no per-object file, directory or external key index. The SPDK AIO harness used one disposable file on ext4 as the whole block member. Its separate manifest contains only the fixture binding and expected volume UUID.

## Reproduction

Ubuntu 24.04.5 LTS, x86-64. The builds and tests ran without root privileges. The [historical development guide](https://github.com/LeafStor/LeafStor/blob/2069121/docs/development.md) covers that revision's dependencies and `SPDK_DIR`; its [Makefile](https://github.com/LeafStor/LeafStor/blob/2069121/Makefile) defines the commands below.

| Command | Observed result |
| --- | --- |
| `make -B -j3 test` | GCC 13.3.0 passed 15 block, 5 format and 9 object test groups. |
| `make -B -j3 sanitize CC=clang` | Clang 18.1.3 passed the same groups under ASan, leak detection and UBSan without diagnostics. |
| `make spdk SPDK_DIR="$SPDK_DIR"` | GCC linked the harness against SPDK v26.09 at `0bbb7fe4dccfb31e8d446da8822360704949d1e9` with DPDK 26.03.0. |
| `bash scripts/spdk-smoke.sh` | The original block image checks passed. |
| `bash scripts/object-smoke.sh` | Independent processes passed initialization, creation, PUT, GET, replacement, rejection and corruption checks. |

## Image round trip

The [image test](https://github.com/LeafStor/LeafStor/blob/2069121/scripts/object-smoke.sh) used a 16 MiB member. Its first 4 MiB retained the sentinel. The exported volume contained 3,072 blocks of 4 KiB each. Initialization wrote two matching generation-1 slots. Creating bucket `lab` published generation 2. The table records observed volume LBAs, which can change with allocation history.

| Generation | Operation | Catalog | Leaf | Payload | Logical bytes |
| ---: | --- | ---: | ---: | --- | ---: |
| 3 | PUT `logs/2026/a.bin` | 24 | 20 | 16–17 | 4,097 |
| 4 | Replace the same key | 32 | 28 | 4–6 | 8,193 |
| 6 | PUT `large` | 20 | 16 | 36–291 | 1,048,576 |

Generation 5 added an empty object with no extent. Its key contained repeated slashes, a dot segment and NUL. Those bytes remained part of the key.

The first payload began at member byte offset `4,194,304 + 16 × 4,096 = 4,259,840`. Only the first byte in its second block belonged to the object. A separate Python decoder verified the slot and page CRC32C values, reconstructed the keys from the page prefix and suffixes, checked direct extents and zero padding, and compared every block outside the permitted write set. The new allocations avoided both previously protected graphs.

A fresh GET process returned exactly the [specified bytes](https://github.com/LeafStor/LeafStor/blob/2069121/docs/first-milestone.md#demonstration-trace) after each PUT to `logs/2026/a.bin`. Another GET missed the neighboring key. The final three keys also round-tripped after generation 6. The script checked that a blank-volume GET, repeated initialization, UUID mismatches, short and excess PUT bodies and failed reads left the member unchanged. After deliberate damage to the last byte of `large`, GET returned an integrity error and emitted zero payload bytes.

## Deterministic recovery tests

The [object tests](https://github.com/LeafStor/LeafStor/blob/2069121/tests/test_object.c) used volatile and durable arrays with 4 KiB transfers. These are selected [failure cases](https://github.com/LeafStor/LeafStor/blob/2069121/docs/verification.md#durability-pressure-and-replay) under the [recovery assumptions](https://github.com/LeafStor/LeafStor/blob/2069121/docs/recovery.md#failure-model).

| Cut or condition | Observed result |
| --- | --- |
| First PUT | The published generation stayed at 2 through both barriers. The callback saw generation 3 after the new root became visible. |
| C01 | At each of 11 replacement writes before flush 1, recovery selected the original value. An abandoned run became reusable after reopen. |
| C02 | Losing the new slot recovered the original. A complete new slot recovered the replacement. Tearing the slot after byte 48 left the original accessible read-only. |
| C03 and C04 | The replacement survived after flush 2 persisted but before its callback, and survived two reopens after acknowledgment. |
| C05 and C09 | Damaged metadata blocked publication or reopen. Invalid lengths issued no writes. A failed first flush preserved the original. A failed slot write or final flush reported an unknown outcome and stopped further requests. |
| Warm restart | A volatile generation-4 slot survived process restart while durable media still held generation 2 in that slot. The first subsequent mutation stabilized the roots before overwriting LBA 8. A simulated loss after only that block persisted recovered generation 4. Failing the stabilization flush issued no private writes. |

Tests also covered exact byte keys, bucket isolation, invalid UTF-8, capacity limits, overlapping references, slot generation conflicts, out-of-space and checksum failure before exposing data.

## Limits

This evidence supported the first merge review for that revision. It left raw device ownership, physical power loss, arbitrary reordered persistence, automatic repair, concurrent readers, tree splits and performance unverified. The simulator supplied the crash cuts. The SPDK image run demonstrated process restart and file-backed I/O. The [full M1 criteria at that revision](https://github.com/LeafStor/LeafStor/blob/2069121/docs/first-milestone.md#exit-evidence) required an authorized disposable block device and the remaining fault coverage. See [current progress](../../PROGRESS.md) for today's results and limits.

AI assisted implementation and review. The results above describe executions of this revision.
