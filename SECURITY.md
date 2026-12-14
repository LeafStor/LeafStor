# Security policy

## Current status

LeafStor is an [experimental Rust storage system](PROGRESS.md). There are no supported binaries, storage volumes or release branches. No document authorizes running an experiment on a device containing valuable data.

The first milestone pairs a disposable fault-injection image with a dedicated, explicitly authorized disposable test device. The device adapter must refuse ambiguous device identity, conflicting ownership, mounted or otherwise in-use targets and unsupported persistence guarantees. Formatting must be separate from opening an existing volume. CRC32C detects accidental damage. It cannot establish the authenticity of untrusted media.

## Trust boundaries

The M1 harness is local. Remote management, metrics and protocol endpoints remain design proposals. Keep administrative credentials separate from data access. Validate authorization, target identity and expected revision at the server before any mutation. A metrics scrape must never trigger a storage operation. Never expose raw keys, credentials or topology-changing controls through public diagnostics.

Treat device metadata and recovered job state as untrusted input. Check size, identity and ownership before issuing I/O. A valid object checksum cannot resolve disputed RAID membership. See the [block contract](docs/block-storage.md) and [management design](docs/management.md).

## How to report a problem

Ordinary design errors with synthetic examples are welcome in public issues. If a finding includes an exploitable vulnerability, a secret, private data or a way to compromise contributors, keep the details private.

1. If the repository offers **Security → Report a vulnerability**, use that private form. Include the affected revision, the assumption that fails, a minimal synthetic reproduction and the likely impact.
2. If the form is unavailable, open a public issue titled **Private reporting channel requested** using the private-contact template. Include no details of the finding. Wait for the maintainer to enable a private route before sharing details.
3. If credentials were exposed, revoke or rotate them at the source promptly. Never paste them into a report. Do not upload production images, traces, real object keys or customer data.

A maintainer will assess the report, coordinate any changes and discuss disclosure with the reporter. The project has no guaranteed response deadline.
