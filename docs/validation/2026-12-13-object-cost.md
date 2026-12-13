# First object-cost experiment · 2026-12-13

[Progress](../../PROGRESS.md) · [Experiment harness](../../experiments/README.md) · [Evaluation plan](../evaluation.md)

**No repeatable LeafStor performance advantage was established in this small,
serial, warm-cache experiment.** Small-object GET and overwrite CPU cost were
higher than the per-object-file baseline. Durable overwrite wall times were
too variable to establish an advantage. A separate bounded churn test confirmed
that the current reopen-only reclamation prevents sustained overwrites even
with a constant 4 KiB live dataset.

This is evidence about the current M1 implementation. It does not disprove an
object-native layout at large namespace sizes, ordered LIST, concurrent load,
or on a raw device. Those cases were not run. Both compared paths still use
ext4, so this experiment does not measure the benefit of removing a filesystem.

## Source and environment

The experiment branch starts at `4a7222f` (merged README PR #2), after PR #1
merged the engine at `613560c`. The production core, public APIs and version 1
disk format were unchanged. New code is confined to `experiments/`, a runner
and build targets. [Build metadata](data/2026-12-13-object-cost/build.json)
records executable hashes and flags;
[environment metadata](data/2026-12-13-object-cost/environment.json) records
source hashes. Hostname and mount paths were removed before publication.

| Item | Recorded configuration |
| --- | --- |
| OS | Ubuntu 24.04.5 LTS under WSL2 |
| Kernel | `6.18.58.1-microsoft-standard-WSL2` |
| CPU | AMD Ryzen 5 1600; 12 logical CPUs visible; benchmark pinned to CPU 2 |
| Memory | Approximately 7.7 GiB guest RAM |
| Compiler | GCC 13.3.0, C17, `-O2 -g`, repository warning flags |
| Storage | Disposable regular files on the WSL ext4 virtual disk |
| I/O | Buffered POSIX reads/writes and `fsync`, serialized requests |
| LeafStor capacity | Preallocated 512 MiB member, with 4 MiB member reserve |
| Cache state | Warm reads after a complete verified GET pass; no global cache drop |

The VM and host were not placed under a dedicated performance governor or
hardware isolation policy. Wall-time variability is visible in the retained
trials, especially for writes. Process CPU and application byte counts help
separate some costs, but no device/NAND write-amplification claim is made.

## Comparison and correctness boundaries

LeafStor uses its existing object engine through an experiment-only POSIX
adapter, which preserves deferred completion and the two-flush publication
protocol. The file baseline writes a fresh payload file, stores checksummed
metadata in an xattr, fsyncs the file, renames it over the old encoded key,
then fsyncs the directory before success. Both paths verify payload CRC32C
before exposing GET bytes and use the same checksum routine.

The baseline's exact-length payload plus 32-byte xattr avoids an artificial
extra data block at 4 KiB boundaries. Keys are encoded reversibly as hex,
including slashes and NUL in focused tests. The baseline is limited to
100-byte keys and has no ordered-listing index. It is a comparator for the
tested exact GET and durable overwrite operations, not a complete replacement
for LeafStor's intended API.

The original evaluation proposes XFS and raw-device comparisons as well.
This initial run uses the available ext4 guest filesystem and does not claim
to complete that broader evaluation. No raw device was accessed, no SPDK
performance run was made, and no physical-power-loss experiment was performed.
The new POSIX/file paths were not subjected to crash-cut injection. The existing
deterministic crash tests exercise the object engine through its simulator;
the new paths received process-restart, corruption and adapter-contract checks.

## Trial design

The [saved plan](data/2026-12-13-object-cost/plan.json) was written before the
full run. Seven cases each have five paired trials. Case order is shuffled;
backend order alternates. Each pair uses the same seed and operation sequence.

- 64 shared-prefix keys with empty, 4 KiB, 64 KiB or 1 MiB values.
- 1 and 160 shared-prefix keys with 4 KiB values.
- 64 random 73-byte keys with 4 KiB values.

Each candidate populates its keys, performs 32 overwrite warm-ups, then times
256 overwrites. A complete verified GET pass warms the dataset before 256
timed GETs. Key/payload generation and the external byte oracle are outside
the operation timers. Initialization and bucket creation are outside timing.
All cases fit the current one-leaf-per-bucket implementation.

There were **35,840 timed operations** in 70 candidate runs. Every candidate
then closed and verified every key in a new process: **70 successful reopens
and 4,810 verified values**. These demonstrate process-restart integrity in
the observed environment, not hardware power-loss survival.

Ratios below are geometric means of paired per-trial ratios, with 95% Student-t
intervals on log ratios. A ratio below 1 favors LeafStor. Absolute times are
arithmetic averages across trial means; their quotient need not equal the
paired geometric ratio. With 256 samples, p99 represents only a few tail
observations and is retained as descriptive data.

The predeclared strong-signal threshold required at least 15% improvement,
all five trials in the same direction, and an interval excluding 1. **No metric
passed. Even without requiring a 15% improvement, none of the measured timing
metrics had an interval entirely below 1.** The intervals are exploratory and
not adjusted for multiple comparisons.

## Warm GET results

Main cases use 64 shared-prefix keys. Units are microseconds per GET.

| Value size | LeafStor | Files + xattr | Paired ratio | 95% interval |
| --- | ---: | ---: | ---: | --- |
| Empty | 82.97 | 6.87 | 12.09× | 11.67–12.53 |
| 4 KiB | 102.69 | 26.47 | 3.88× | 3.70–4.06 |
| 64 KiB | 377.78 | 306.76 | 1.23× | 1.21–1.26 |
| 1 MiB | 4,837.66 | 4,768.43 | 1.014× | 1.0001–1.0291 |

LeafStor was slower in every paired trial for these means. The 1 MiB difference
is small; it is not evidence of a LeafStor advantage or a useful architectural
distinction by itself. The additional 4 KiB cases had ratios of 3.74× for one
key, 4.07× for 160 keys and 3.88× for random keys. Increasing this small leaf's
occupancy or changing prefix sharing did not reveal a GET advantage.

The counters show that each LeafStor GET reads a 16 KiB leaf in addition to
the payload, even in a warm process. A 4 KiB GET therefore submits 20 KiB of
reads; the file baseline reads 4 KiB and a 32-byte xattr. The current engine
also verifies and decodes that leaf on each request. These are concrete extra
operations, consistent with the larger fixed cost of small GETs. This was not
a CPU profile that separately attributed checksum, decoding and allocation time.

## Durable overwrite results

The same 64-key cases, now in milliseconds per acknowledged overwrite:

| Value size | LeafStor | Files + xattr | Paired ratio | 95% interval |
| --- | ---: | ---: | ---: | --- |
| Empty | 5.02 | 4.76 | 1.05× | 0.84–1.31 |
| 4 KiB | 4.20 | 5.72 | 0.79× | 0.49–1.28 |
| 64 KiB | 8.21 | 7.18 | 1.10× | 0.76–1.61 |
| 1 MiB | 37.31 | 23.22 | 1.42× | 0.67–3.00 |

Every interval includes 1. In particular, the attractive 4 KiB average does
**not** establish faster writes: LeafStor was faster in only three of five
pairs, and the interval is wide. No throughput claim is based on it.

CPU cost was more consistent:

| Value size | LeafStor CPU, µs/op | File CPU, µs/op | Paired ratio | 95% interval |
| --- | ---: | ---: | ---: | --- |
| Empty | 466.85 | 183.79 | 2.54× | 2.41–2.68 |
| 4 KiB | 515.72 | 283.62 | 1.82× | 1.71–1.94 |
| 64 KiB | 831.12 | 654.84 | 1.27× | 1.22–1.32 |
| 1 MiB | 6,114.93 | 6,205.35 | 0.985× | 0.969–1.002 |

The 1 MiB CPU figure was slightly lower in all five pairs, but its roughly
1.5% difference still has an interval including 1. It is retained rather than
discarded, but it does not establish a benefit.

For every measured 4 KiB LeafStor overwrite, backend counters observed
**40 KiB of writes**: payload 4 KiB, leaf 16 KiB, catalog 16 KiB and slot 4 KiB,
plus two flushes. The baseline submitted a 4 KiB payload, a 32-byte xattr and
two fsyncs. File-content counters omit inode/directory/journal traffic, so
this is not a claim that total device writes were 10× higher. The logical
40 KiB LeafStor cost itself is measured, not merely the earlier arithmetic.

## Bounded overwrite exhaustion

A separate 16 MiB member exports 12 MiB after its reserve. It contains one
4 KiB key, repeatedly overwritten without reopening.

| Observation | Result |
| --- | --- |
| Successful PUTs before `NO_SPACE` | 339, including the first insertion |
| Successful overwrites | 338 |
| Current live payload | 4 KiB throughout overwrites |
| Failed attempt | One metadata read, zero writes and zero flushes |
| Value after failure | Last acknowledged bytes intact |
| Fresh-process reopen | Same bytes recovered |
| Writes after reopen | 32 more overwrites succeeded |
| Third-process verification | Final generation 373 and every byte correct |
| Member reserve | Sentinel unchanged in all phases |

The layout-derived unavailable allocation before reopen was 3,067 of 3,072
blocks. Only 22 blocks (88 KiB including volume anchors) are required by the
two final protected graphs after reopen. These counts are labelled derived in
the raw records. The test confirms the effect of retaining retired blocks until
reopen; it does not validate an online reclaimer or an allocator improvement.

## Space, memory and reopening

The file baseline's xattrs fit without extra file data blocks in this run:
64 × 4 KiB values occupied 256 KiB of file blocks, plus a 4 KiB directory.
This omits shared inode-table and filesystem metadata costs. LeafStor's two
protected graphs for the same live set occupied 340 KiB inside the volume,
including the older slot's payload and fixed anchors, excluding the separate
4 MiB member reserve. Retired blocks still occupy allocator space until reopen.

The preallocated image itself reserved about 512 MiB in ext4. That is fixture
capacity, not an estimate of LeafStor's live metadata cost. None of these
incomplete accounting views proves a total space advantage. Peak RSS is also
retained only as process high-water data; it excludes the operating-system
page cache and cannot establish total-memory savings.

For 64 × 4 KiB values, process OPEN averaged 1.17 ms for LeafStor and 0.02 ms
for the file baseline. The subsequent full value-verification pass averaged
6.89 ms and 1.85 ms respectively. OPEN performs different work: LeafStor
validates both graphs and reconstructs allocation, while the baseline opens
and locks a directory. These numbers do not compare filesystem mount recovery
with LeafStor recovery and do not establish a recovery architecture winner.

## Decision

The evidence does **not** currently justify expanding allocator or threading
complexity on the assumption that bypassing per-object files saves runtime
cost. It also does not justify declaring the whole design unsuccessful:
large-namespace density, ordered listing, concurrency and the raw path remain
unmeasured.

A bounded next investigation would isolate the repeated metadata-read,
checksum and decoding costs, then compare a small metadata-cache experiment
against the same file baseline. Any shared CRC optimization must be applied
to both candidates. Preserve the existing durability and integrity tests, and
retain an explicit stop condition if the targeted workload still shows no
benefit. The current data supports that focused investigation, rather than
assuming an advantage and immediately building full M2 allocation and shards.

## Checks and reproduction

| Check actually run | Result |
| --- | --- |
| `make -j3 test` without SPDK | 15 block, 5 format and 9 object groups passed |
| `make -j3 sanitize CC=clang` | Same groups passed with ASan, leak detection and UBSan |
| `make cost-experiment-tests` | Image adapter and file baseline focused tests passed |
| Clang sanitizer builds of both focused tests | Passed |
| Clang sanitizer build of the cost driver, quick three-case paired run | Passed, including separate-process value verification |
| GCC and Clang-sanitized churn fill/resume/verify | Passed |
| Full release run | All 70 candidate runs, fresh-process checks and churn phases passed |

The adapter tests cover deferred completion, transfer splitting, exclusive
ownership, identity mismatch, non-regular-file refusal, bounds, reserve
protection and short-read fencing. File tests cover exact byte-key separation,
overwrite/reopen, empty values and corruption rejection without partial output.
The core and simulator continue to build without SPDK. POSIX↔SPDK image
reopening, raw-device ownership, physical power loss, the remaining fault
campaign, large trees and concurrent readers remain unverified here.

Reproduce using the commands in [experiments/README.md](../../experiments/README.md).
The full run used:

```sh
make -j3 cost-experiments
python3 scripts/run-object-cost.py --output /path/to/new/results --tmpdir /path/to/ext4/scratch
```

Evidence files:

- [Raw operation and validation summaries](data/2026-12-13-object-cost/results.jsonl)
- [Every timed latency](data/2026-12-13-object-cost/latencies.csv.gz)
- [Synthetic expected-value fixture oracles](data/2026-12-13-object-cost/expected-fixtures.zip), bundled after the run; disposable images were removed after successful verification
- [Paired summaries in CSV](data/2026-12-13-object-cost/summary.csv) and [JSON](data/2026-12-13-object-cost/summary.json)
- [Predeclared plan](data/2026-12-13-object-cost/plan.json), [environment/source hashes](data/2026-12-13-object-cost/environment.json), [build/binary hashes](data/2026-12-13-object-cost/build.json)

AI assisted the harness implementation, experiment execution and independent
review. The measurements above are executions, not projected M2 results.
