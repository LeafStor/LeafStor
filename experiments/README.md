# Object cost experiments

These Linux-only harnesses compare the existing serialized M1 object engine
with a per-object-file baseline. They use synthetic keys and private regular
files. They do not open block devices, change the production backend API, or
implement M2 features.

## Reproduce

```sh
make test
make sanitize CC=clang
make cost-experiments cost-experiment-tests
python3 scripts/run-object-cost.py --output /path/to/new/results
```

Use an ext4 directory for the disposable fixtures, specified with `--tmpdir`
when necessary. The output directory must not already exist. The runner pins
itself and its children to CPU 2; select another available CPU with `--cpu`.
It preserves fixtures on failure and removes its own fixtures after success.
It never accepts an existing image as a benchmark target. A quick tool check
uses `--quick --trials 1 --samples 8 --warmup 2`; this is not the five-trial
performance experiment. `--binary` can select a separately built sanitizer
executable for that check.

Default runs have five paired trials of seven cases: empty, 4 KiB, 64 KiB and
1 MiB values with 64 prefix-sharing keys; 4 KiB values with 1 or 160 keys; and
4 KiB values with 64 random 73-byte keys. All fit the existing single-leaf
namespace. Each case populates the keys, performs 32 warm-up overwrites, then
measures 256 overwrites. It verifies/warms every key before 256 exact GETs.
Case order is shuffled, backend order alternates, and each pair uses the same
seed and request sequence. Setup, payload generation and the external byte
comparison are outside operation timing. Every case closes and verifies every
value in a new process.

The workload intentionally avoids long-running space pressure: a 512 MiB
member leaves 508 MiB for the volume, enough for all unreclaimed writes in
the largest case. The separate churn experiment measures that limitation.

## The two paths

`bench_image.c` adapts the unmodified LeafStor volume API to buffered
`pread`/`pwrite` and `fsync`. Submission records one pending request;
`bench_image_poll` executes it and delivers a deferred callback on the owner
thread. The image is preallocated, claimed with `flock`, and verified by
device/inode/length and synthetic identity. A 4 MiB sentinel protects the
member reserve. Image and directory creation are outside measured operations.

`bench_files.c` hex-encodes the length-delimited key as a filename. The tested
key limit is 100 bytes, below the native filename limit after encoding.
The default layout stores an exact-length payload and a 32-byte checksummed
metadata record in `user.leafstor.cost`. The xattr avoids adding a data block
to a block-aligned payload. PUT writes a new private file and its xattr,
fsyncs the file, renames it over the old name, then fsyncs the directory before
success. GET verifies metadata, length and payload CRC32C before copying bytes
to the caller. Both paths use the same CRC32C implementation. An optional
in-file-header mode exists for focused tests; it is not the primary baseline.

Both paths therefore request durable whole-object replacement through their
respective barrier protocols. This is not a physical-power-loss test, a proof
that the host/hypervisor honors those barriers, or an equivalence proof for
all failure modes. The file baseline has no ordered listing index. No result
establishes LIST performance, arbitrary key-length support, large-namespace
scaling or concurrent service.

## What is measured

- Sum of operation wall times and process CPU times; raw operation latencies.
- Per-trial p50/p95/p99, with p99 descriptive at only 256 observations.
- Backend request/file read-write bytes, flush calls and xattr traffic.
- `/proc/self/io` deltas and peak process RSS, with their accounting limits.
- Process reopen cost and a separate complete value-verification pass.
- File allocation via `st_blocks`, plus an independent decode of both
  LeafStor root graphs to count their protected blocks.

Application-submitted write bytes are **not total filesystem/device write
amplification**. LeafStor includes its own metadata in that counter; filesystem
inode/directory/journal traffic is not included in file-content writes.
`/proc/self/io` does not reliably attribute all journal traffic either.

Peak RSS includes setup and excludes the operating-system page cache. The
LeafStor initialization scans the preallocated image. These are warm-cache
tests, without global cache dropping. A new process is not a cold device cache.

The image's `st_blocks` measures reserved capacity. The union of protected
graphs measures required live/recovery references; it does not measure the
allocator's current unavailable space, because retired blocks stay reserved
until reopen. Neither quantity is directly comparable to per-file data blocks
as a complete storage-overhead metric. File `st_blocks` also omits shared
filesystem structures such as inode tables.

LeafStor OPEN validates both graphs and reconstructs allocation. Opening the
file-baseline directory does less work. Report the subsequent full verification
pass separately rather than interpreting directory-open time as equivalent
recovery. All timing claims are restricted to the tested implementation and
host environment.

## Interpretation fixed before the full run

The runner emits paired geometric ratios `LeafStor / files` and a 95% Student-t
interval on log ratios across independent trial seeds. A provisional advantage
requires at least 15% improvement, all five paired trials in the same direction,
and an interval excluding 1. The intervals are exploratory and are not adjusted
for multiple comparisons. An interval spanning 1 is inconclusive. Raw data and
individual trial values accompany the summary; requests within one trial are
not treated as independent replications.

Byte mismatches, unexpected writes on rejection or failed integrity checks
invalidate the affected experiment. Success does not establish raw-device,
SPDK cross-backend or hardware power-loss compatibility.

## Bounded churn experiment

`object-churn fill PRIVATE_DIRECTORY` creates a 16 MiB member and repeatedly
replaces one 4 KiB object until `NO_SPACE`, with a 1,024-attempt safety cap.
It verifies that failure preserves the last acknowledged value and submits no
private writes or flushes. `resume` opens the same identity in a fresh process,
verifies that value and performs 32 more overwrites. `verify` checks the final
value in a third process without writing. The fixture oracle supplies expected
identity and bytes; the engine rebuilds its index exclusively from the image.

The reported retained/protected allocation counts in this experiment are
explicitly derived from this single-key layout. They are not observed device
or filesystem allocations. The test does not fill the host filesystem.
