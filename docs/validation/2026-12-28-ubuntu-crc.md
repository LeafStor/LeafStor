# Ubuntu server review and CRC32C validation · 2026-12-28

[Progress](../../PROGRESS.md) · [CPU samples](2026-12-28-crc-profile.csv) · [Completed SSD comparison](2026-12-28-ssd-crc.md) · [WSL2 profile](2026-12-27-crc.md)

The six commits from `255a6d6` through `5eee09c` were reviewed and tested on the original Ubuntu SSD server. No confirmed blocking correctness defect was found. All portable, native AIO, image, compatibility and supervisor/report checks below passed. The subsequent [physical-SSD comparison](2026-12-28-ssd-crc.md) also completed for both versions: LeafStor improved by 3.1–9.7× and won the accelerated 1 MiB direct-read comparison, while XFS led the other 11 latency cases. The December 26 SSD results remain historical evidence for the original worker.

## Review scope

- The CRC32C change preserves the v1 polynomial, finalized checksum chaining, byte coverage, field offsets and public API. The dependency's source selects SSE4.2 at runtime on x86-64 and retains a software fallback. Independent reference tests cover unaligned inputs, transfer boundaries and sealed metadata. Commit barriers, acknowledgment ordering and reclamation were not changed.
- The supervisor now retains the partition-free requirement through whole-device ownership retries and checks the layout again under the exclusive claim before writable handoff. Adopted partitions receive a final layout/identity check too.
- The report generator now validates worker labels, workload seeds, warm-up status, phase sizes and complete unique pairs before producing output. Replaying the actual December 26 records reproduced all 140 committed summary rows exactly; the original evidence was left intact.
- The profiling report's medians and paired ratios agree with its committed CSVs. Simulated GET timing includes simulator copying and trace-vector growth; it is not an isolated engine cost or a prediction of device speed. The optional image comparison discards temporary worker diagnostics, so a repeat should capture binary and environment provenance separately. Fixed-delay perf sampling also needs setup timing checked on the target host.

This is a source review and selected regression campaign, not a proof covering every failure ordering. ARM, big-endian execution and the software fallback were not rerun here. The earlier SSE4.2-disabled QEMU checks remain separate evidence.

## Host and checks

Ubuntu 22.04.5 LTS, kernel 6.14.6, AMD EPYC 9355, Rust/Cargo 1.100.1. The adapter used ironspdk 0.2.7 and the existing SPDK v26.09 checkout at `0bbb7fe4dccfb31e8d446da8822360704949d1e9`, with DPDK 26.03.0. Tests used synthetic data and disposable regular files. SPDK jobs ran sequentially on CPU 0 with PCI discovery and hugepages disabled.

| Check | This host's result |
| --- | --- |
| Portable debug and release | 51 tests passed in each: 20 block, 5 file, 7 format, 3 adversarial parser, 16 object/recovery |
| Formatting and Clippy | Passed; core and adapter Clippy used `--all-targets` with warnings denied |
| Adapter/worker unit tests | Three passed |
| Native AIO contract | Passed competing claim, cancellation/drain, descriptor lifetime and injected flush-completion failures |
| File and SPDK image suites | Both passed block and object tests, fresh-process byte comparisons and corruption rejection |
| Backend interchange | New file ↔ new SPDK passed both directions without reformatting |
| Version interchange | Preserved pre-acceleration file binary ↔ new file binary passed both directions |
| Lab image self-test | Original/replacement/empty/1 MiB checks, all five process-kill checkpoints and four-size candidate verification passed |
| Supervisor safeguards | All 11 tests passed |
| Report validation | All 11 synthetic tests passed; real baseline replay reproduced all 140 summary rows |
| Physical SSD repeats | Old and accelerated workers each passed five process kills, 40 measured trials and eight warm-ups; [separate hardware results](2026-12-28-ssd-crc.md) |

The first lab self-test invocation refused the rebuilt worker's group-writable mode before creating fixtures. Applying the runbook's `chmod 755` allowed the complete self-test to pass. This exercised the executable-permission refusal, not a storage failure. Native AIO's competing-claim diagnostic and the intentional missing-key exit are expected checks.

## Paired CPU measurements on the SSD host

The control source was `2e8df97`, before checksum acceleration; the candidate was `5eee09c`. Both used the same `crc-profile` driver, Rust release defaults and CPU 0. Trial zero was warm-up; six measured pairs alternated version order. No other validation job ran during these pairs. Frequency and unrelated host scheduling were not controlled.

Values are medians of six trial means in microseconds per call. Speedup is the median of paired old/new ratios, which need not equal the ratio of displayed medians.

| Operation | Old µs | New µs | Paired speedup |
| --- | ---: | ---: | ---: |
| CRC32C, 4 KiB | 13.8210 | 0.1334 | 103.61× |
| CRC32C, 16 KiB | 55.3642 | 0.5646 | 98.05× |
| CRC32C, 64 KiB | 221.5448 | 2.0164 | 109.88× |
| CRC32C, 1 MiB | 3,544.0848 | 30.3255 | 116.87× |
| Encode 16 KiB leaf | 56.3630 | 1.5871 | 35.51× |
| Decode 16 KiB leaf | 66.4758 | 10.2930 | 6.46× |
| Simulated GET, 4 KiB | 79.6570 | 11.2722 | 7.08× |
| Simulated GET, 1 MiB | 3,997.7758 | 446.6820 | 8.96× |

These measurements reuse warm in-memory fixtures. Each case runs for at least 100 ms, with untimed validation. The simulator records two logical reads per GET and copies data; its trace vector also grows during each measured batch. The physical worker and filesystem baseline share the checksum implementation, so both must be measured with the accelerated build before claiming a new relative advantage.

The [CSV](2026-12-28-crc-profile.csv) includes all 112 warm-up and measured batch rows. The reproduction procedure in the [earlier profile](2026-12-27-crc.md#reproduce-the-comparison) applies; this run used normal release builds without the optional line-table setting. No new perf-sampling attribution or image-performance claim is made here.

## Physical repeat completed

Read-only inspection matched the previously authorized NVMe device's entire saved snapshot, including disk sequence, and found its 1 GiB test partition unmounted. The original incomplete attempt remains available as the strict resume source. The completed baseline's `COMPLETE` marker and raw logs were preserved.

The maintainer ran two full experiments with the revised supervisor: first the exact preserved December 26 worker, then the accelerated worker. Each version compared LeafStor with XFS using the same checksum implementation, all correctness gates and the usual five measured trials plus warm-up per size. This gives a contemporary control as well as the historical baseline. The two version runs were sequential blocks, not interleaved version pairs. The [hardware report](2026-12-28-ssd-crc.md) records the rising temperature and unchanged error/thermal counters alongside that limitation.

The maintainer executed the privileged step in their terminal because sudo requires their password. Both runs produced `COMPLETE`; analysis verified their raw records, diagnostics and hashes. The runner verified hashes, required new output directories, adopted only the previously recorded disposable partition, and retained all supervisor identity, ownership and layout checks.

Local artifacts under `bench-results/ubuntu-2026-12-28-crc/` include test logs, the read-only baseline replay, CPU pairs, a host/build manifest, preserved workers, `ssd-pair.sha256` and the reviewable `run-ssd-pair.sh`. Completed physical outputs are `bench-results/ssd-nvme1-2026-12-28-baseline/` and `bench-results/ssd-nvme1-2026-12-28-crc/`. These paths are local ignored evidence, not committed device fixtures.

| Worker | SHA-256 |
| --- | --- |
| Preserved baseline | `2f7a844d0805732f0de426b03f7cb2d9c140d78e0b3e3ded57d9f9bb7f7c57ac` |
| Accelerated candidate | `cf41b8b66b8ef4ef4f2c3bc2dd1a77ca16b0a5e62d2b5ee2fdc1ec8d6c074d9d` |

Recommend maintainer merge review of the CRC compatibility and test-runner changes with the completed hardware evidence. Continue M2 using the measured small-object and write gaps as optimization targets. Physical power loss, RAID, large trees, concurrency and steady-state reclamation remain outside this campaign.
