# M1 · One object on one block device

[System architecture](architecture.md) · [Block contract](block-storage.md) · [Object layout](format.md) · [Roadmap](../ROADMAP.md)

**Definition of done.** A local client creates a bucket, writes a known object, receives a durable success, stops the process, reopens the same exclusively owned disposable block device and reads exactly the original bytes. Repeat with a replacement, a crash and an interrupted publication. A simulator makes failures reproducible. An image-only demonstration does not complete M1.

The [physical SSD run](validation/2026-12-26-ssd.md) now exercises this trace on a dedicated NVMe partition through SPDK AIO and the Linux NVMe driver. The earlier [zram run](validation/2026-12-26-m1.md) remains separate volatile-device evidence. Both test process restart while the host stays powered; physical power loss still requires separate evidence.

## Smallest useful implementation

Implement the block and object engine in Rust, with an ironspdk device adapter behind the [LeafStor backend contract](block-storage.md#current-implementation-boundary). The core and deterministic simulator must build and test without SPDK; device-specific runtime and FFI belong to the adapter.

| Build now | Boundary for later |
| --- | --- |
| Device discovery by identity, exclusive claim, aligned reads and writes, flush and close | Multi-device discovery, hot plug and replacement |
| One fixed, fully allocated volume over one device, one active writer | Dynamic pool allocation, RAID and topology changes |
| Explicit initialize, open, create bucket, PUT, GET and close through a local harness | S3 wire protocol, remote clients, management server and UI |
| One catalog, one root leaf per bucket, zero-length and single-extent objects up to 1 MiB | Tree splits, larger or fragmented objects, range reads, HEAD, LIST and DELETE |
| Checksums, private allocations, two commit flushes, alternating slots and allocation rebuild on reopen | Background reclamation, general cache eviction and concurrent readers |
| Local diagnostics for volume identity, generation, operation result and flush failures | Remote metrics, alert routing and persistent management jobs |

Use the [version 1 page layout](format.md) from the start. Reject an unsupported page kind or object mode on open. Reject an oversized object, full leaf or lack of a contiguous run before publication. Never truncate a key or silently split data into an unsupported representation. M1 may conservatively retain retired allocations until reopen. Report exhaustion rather than reusing protected blocks.

The [object image test](development.md#object-image-test) exercises the local Rust object path. See [current checks](../PROGRESS.md#current-checks) for the backends actually tested. Before the first new write after reopen, the prototype [flushes the recovered roots](recovery.md#first-write-after-reopen) once to protect against cached slot writes from the previous process.

## Demonstration trace

1. Use an independent fixture with a known identity and a blank disposable target. Save the expected member identity and volume UUID in a local fixture manifest as part of setup. Verify ownership, geometry and capacity. Opening an unfamiliar device must leave every byte untouched. Initialization is an explicit, separate action.
2. Establish the fixed volume, initialize both slots at generation 1 and create bucket `lab` at generation 2.
3. PUT `logs/2026/a.bin` with 4,097 deterministic bytes. Define byte i as i modulo 251, starting at zero. A successful commit advances the catalog to generation 3. The payload occupies two logical blocks. Only the first 4,097 bytes belong to the object.
4. Close, discard all process state and reopen. Check identity, generation, key, size, checksum and all bytes against the independent fixture. Verify a neighboring key misses.
5. Replace the object with a distinct 8,193-byte payload whose byte i is 255 minus (i modulo 251). Repeat with interruption at each publication boundary. Before slot submission only the old object is valid. From submission until the second flush succeeds, either complete version is valid. Once that flush succeeds, recovery must select the replacement.
6. Repeat on a disposable single block device with no mounted filesystem in the payload path. Record the adapter, geometry, observed flush behavior and what kind of restart was actually exercised. Never describe a process kill as a physical power cut.

## Exit evidence

| ID | Evidence |
| --- | --- |
| M1-01 | Standalone block tests cover first and last block, overflow, alignment, short I/O, lost ownership, busy targets and unsupported barriers. |
| M1-02 | A successful 4,097-byte round trip on the device survives process restart and matches an independent byte comparison. Empty and 1 MiB values also round-trip. |
| M1-03 | The image fault injector exercises both flushes and torn slot writes. No acknowledged value disappears under the [failure model](recovery.md#failure-model). |
| M1-04 | The two root slots stay outside the member reserve. Reopen reconstructs protected allocations. An abandoned private run becomes reclaimable. |
| M1-05 | Full leaf, oversized body, body-length mismatch and out-of-space return identifiable errors with the previous root intact. A damaged payload yields an integrity error. |

Publish a short reproduction log with synthetic data and anonymized device characteristics. State which failure classes were simulated and which were exercised on hardware. No throughput target, dashboard or RAID implementation blocks this milestone.
