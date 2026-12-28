# Physical SSD acceptance and comparison

[Development](development.md) · [Progress](../PROGRESS.md) · [M1 contract](first-milestone.md)

**Scope.** Run physical experiments on a Linux server. This workflow accepts a dedicated NVMe namespace only. SAS is a future Linux target and needs its own device identification and acceptance checks.

The opt-in [supervisor](../scripts/ssd-lab.py) runs the portable object engine through the ironspdk adapter on a real Linux block device, then compares it with atomic filesystem objects on XFS. This is SPDK **AIO through the Linux NVMe driver**, not SPDK's userspace PCI NVMe driver. No driver binding or hugepage setup is required. The core, disk format and commit protocol are unchanged.

## Current evidence

On the Ubuntu 22.04.5 host, the new worker passed fresh-process original/replacement/empty/1 MiB comparisons and all five SIGKILL checkpoints using disposable **images**. All four benchmark sizes passed both candidates' byte comparisons, direct filesystem reads and fresh-process verification. Eight Python safeguard checks and three Rust adapter/worker unit tests passed. The Python checks include transient/persistent device users, identity changes and strict resume geometry. The existing 49 portable tests passed in debug and release, plus the native AIO contract, both image suites and two-way backend compatibility. Formatting and Clippy passed. Local logs are under `bench-results/ssd-code-checks/` and `bench-results/ssd-selftest-final-2026-12-26/`.

The first authorized physical-device attempt on 2026-12-26 created the expected 1 GiB partition after obtaining a whole-device exclusive claim. It stopped before LeafStor I/O because the ownership scan observed another process's block descriptor. That process had exited by investigation time; its identity could not be recovered from the journal. The expected disk sequence and exact partition geometry were verified read-only afterward. The failed attempt is preserved under `bench-results/ssd-nvme1-2026-12-26/` and has no acceptance or performance result. The supervisor now waits at most 20 seconds for detected users to close normally, rechecks identity and ownership each time, and scans again under the exclusive claim. Persistent users and all other safety failures still stop the run.

The resumed [physical SSD run](validation/2026-12-26-ssd.md) completed all correctness gates and 48 candidate trials, including eight warm-ups. Raw worker I/O, private XFS mounting, exclusive claims and the resume path were exercised on hardware. All final objects matched after process restart. XFS had lower mean latency in 11 of 12 comparable workloads; no general performance advantage was demonstrated. Recommend review of this acceptance/benchmark change, with performance and power-loss testing remaining development work. Results are in `bench-results/ssd-nvme1-2026-12-26-r2/`.

The [December 28 server review](validation/2026-12-28-ubuntu-crc.md) passed the revised supervisor/report tests, accelerated image self-test, native AIO and compatibility suites. The stricter reporter also reproduced the original physical summary exactly. Both [subsequent physical repeats](validation/2026-12-28-ssd-crc.md) completed: the preserved old worker and accelerated worker each passed all recovery gates, 40 measured trials and eight warm-ups. LeafStor latency improved by 3.1–9.7×; its accelerated 1 MiB direct GET had 28.8% lower latency than accelerated filesystem objects, while XFS won the other 11 cases. The revised supervisor's strict resume and under-claim layout checks were exercised on hardware.

## Build and non-destructive checks

Run both regression suites as an ordinary Linux user with Python 3.10 or newer. The [supervisor tests](../scripts/test-ssd-lab.py) simulate ownership and layout changes. The [report tests](../scripts/test-ssd-report.py) use synthetic results. Neither suite requires SPDK or a block device.

```sh
python3 -I -B scripts/test-ssd-lab.py
python3 -I -B scripts/test-ssd-report.py
```

Use the [pinned SPDK prerequisites and build](development.md#spdk-image-integration), plus the host's `xfsprogs`, `nvme-cli` and `util-linux`. These packages were already available on this test host. The supervisor never installs packages or invokes sudo itself.

```sh
export SPDK=/tmp/leafstor-spdk-v26.09
export PKG_CONFIG_PATH="$SPDK/build/lib/pkgconfig"
cargo build --locked --release -p leafstor-ironspdk
chmod 755 target/release/leafstor-spdk-lab
python3 -I -B scripts/ssd-lab.py inspect
python3 -I -B -u scripts/ssd-lab.py self-test \
  --worker target/release/leafstor-spdk-lab \
  --output bench-results/ssd-selftest-new
```

Each output directory must be new. The self-test uses only temporary files and removes its fixtures. SPDK requires its ordinary runtime lock and an available CPU 0. Run outside a filesystem sandbox that makes `/var/tmp/spdk_cpu_lock_000` read-only. Do not run two SPDK jobs concurrently on that core.

## Destructive hardware execution

Obtain the owner's explicit authorization for **one particular disposable, dedicated namespace**, including its serial, WWID and exact capacity. Existing XFS signatures are not permission to erase them. The owner must prevent other users or services from accessing the test device throughout the run.

The supervisor **destroys the existing whole-device layout** by writing GPT with a single 1 GiB partition at a 1 MiB offset. This destroys access to any previous whole-device filesystem even though subsequent workload writes are bounded to that partition. The rest of the disk is unused; the old filesystem is not preserved or restored. The test partition remains after completion. Other drives are not selected or modified.

After device-specific authorization, substitute the verified values in this template. `--destroy` is a required explicit acknowledgment; omitting it refuses before inspecting or opening the target. Run the root supervisor in a private mount namespace. The worker remains unprivileged.

```sh
sudo unshare --mount --propagation private /usr/bin/python3 -I -B -u \
  /home/curtis/LeafStor/scripts/ssd-lab.py run \
  --worker /home/curtis/LeafStor/target/release/leafstor-spdk-lab \
  --output /home/curtis/LeafStor/bench-results/ssd-hardware-new \
  --device /dev/NAMESPACE --serial SERIAL --wwid WWID --bytes EXACT_BYTES \
  --destroy
```

Do not reuse the template's placeholders. A fresh run requires a namespace with no partitions. The supervisor checks this before and after obtaining the exclusive claim, including each ownership retry. It reads the layout again while holding the claim before allowing the GPT write. Any partition at these checks stops a fresh run, even if it matches the test layout.

An identity change, mounted device, holder, swap use, persistent process block descriptor, exclusive-claim failure or incorrect geometry stops the run. A permission error while checking other process descriptors also stops it. Detected block-descriptor users receive a bounded wait to exit, without process termination or bypassing the ownership check.

To resume an incomplete attempt that already created its test partition, add `--resume-from PATH_TO_OLD_RESULTS` and select a **new** output directory, keeping the explicit device, serial, WWID, capacity and `--destroy` arguments. Resume requires the saved device snapshot to match the current device exactly, including disk sequence. It requires exactly one `p1`, at 1 MiB with length 1 GiB, and revalidates the partition node, parent and exclusive descriptor. Resume reuses that partition without rewriting GPT, then restarts correctness and the entire measurement matrix. Old logs remain intact and the new environment/report references them; no incomplete samples are promoted to successful evidence.

The supervisor validates the host device node, creates a temporary private alias with the same device number, obtains a kernel `O_EXCL` claim and checks the descriptor's disk sequence and capacity. A second exclusive open through the host node must fail. The alias is inside a root-owned `0700` directory; its partition node is worker-owned `0600`, allowing SPDK's `/proc/self/fd` reopen without changing `/dev` permissions. The supervisor retains the claim while each worker executes and drains. The worker validates its inherited descriptor again and refuses a non-direct AIO reopen. No writable device path is accepted by the worker. This is a supervised test binding, not persistent production member discovery.

For XFS, `mkfs.xfs` builds a fresh regular-file template with the SSD's logical sector size. The supervisor copies it through the claimed partition descriptor, then mounts that partition privately. This avoids conflicting with the formatter's own exclusive block-device open. Timed operations use the SSD-mounted filesystem, not the template file. Normal unmount must succeed before another candidate runs. Interruptions kill and reap the owned worker; unmount failure stops further trials.

## Correctness gate and matched workload

Before measuring performance, separate workers initialize, create a bucket, write the 4,097-byte fixture, reopen and independently compare its bytes. They verify replacement, a missing key, empty and 1 MiB values. Five workers receive SIGKILL at completed private write, prepared-data flush, slot write, final flush and acknowledged-operation checkpoints. The first 4 MiB member reserve is independently checked after every acceptance operation and raw trial. SIGKILL leaves the kernel and SSD powered; this is process-restart acceptance, **not power-loss evidence**. Completed slot writes at the process-only cut are expected to remain readable on the running kernel/device.

| Setting | Both candidates |
| --- | --- |
| Device/space | Same 1 GiB partition, recreated before every candidate |
| Runtime | Release build, CPU 0, QD1, one serialized client |
| Objects | 128 synthetic byte keys; 0 B, 4 KiB, 64 KiB and 1 MiB sizes tested separately |
| Operations per trial | 128 creates, 256 replacements, 512 direct reads |
| Repetitions | One recorded warm-up plus five measured trials; alternating candidate order |
| Data/verification | Same deterministic payloads, all reads byte-compared, every final object verified by a new process |
| Write success | LeafStor's two commit flushes; filesystem file fsync, atomic rename and parent-directory fsync |

The filesystem baseline encodes keys reversibly into filenames and stores a 64-byte size/time/tag/CRC32C header plus the exact payload length, without padding. It matches useful object metadata/integrity work. It is not a bare file benchmark. Both candidates generate keys, encoded filenames and all three payload versions outside operation timing. XFS also runs 512 warm buffered reads as a separately labeled application-cache case. Its direct read requests use aligned buffers and accept the exact short length at EOF.

Raw LeafStor requests may be up to 1 MiB. Existing image fault tests retain 4 KiB transfer splitting. Linux/SPDK can split a logical request into several device commands. The worker checks direct I/O at startup; SPDK's fallback to a buffered file open is not accepted for physical results.

No online reclamation, concurrent readers, SSD steady state, large tree, full-drive throughput, RAID or physical power-cut behavior is measured. A fresh partition does not reset the SSD's internal state. The four-size matrix performs 48 candidate runs plus correctness; preparation alone writes about 49 GiB. No discard, global cache dropping or host power cycle is performed.

## Reporting

Only a completed run with all correctness gates passing creates `COMPLETE`. Build the report with:

```sh
python3 -I -B scripts/ssd-report.py bench-results/ssd-hardware-new
```

The report generator checks the full hardware matrix before writing `report.md` and `summary.csv`. The default is five measured trials per size and candidate. The supervisor accepts five through ten. Only trial zero has `warmup=true`. Both candidates must report the seed `20261226 + trial * 10000 + object_bytes` for each pair. For example, trial 1 at 4 KiB uses `20275322`. The worker identity, phase sizes and verified counts must match the scheduled workload, including warm-ups. Image self-tests and incomplete matrices cannot supply hardware results.

Preserve `environment.json`, `results.jsonl`, worker diagnostics and `mkfs.txt` alongside both outputs. Environment evidence includes device identity, SMART before/after, CPU, kernel and binary/supervisor hashes.

Compare per-trial mean, p50 and p95 latency, operation rate, payload MiB/s and CPU cost. Show the range across five paired repetitions; do not treat individual operations as independent experimental repetitions. Report warm filesystem reads separately from the two direct-I/O paths. Raw service latency excludes independent comparisons; wall time and CPU include comparisons and loop overhead. Sparse p99 samples are retained but do not support strong tail claims.

Diskstats cover the whole benchmark worker, including initialization and all phases, before the separate verifier starts. LeafStor backend counts are logical requests, not NVMe commands. Neither metric establishes per-operation physical write amplification. Peak RSS includes precomputed fixture payloads (384 MiB at 1 MiB size) and runtime allocations. Interpret gains and regressions by workload; no overall advantage is assumed in advance.
