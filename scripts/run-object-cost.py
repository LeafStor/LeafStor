#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Paired, serial object-cost experiments on disposable regular files only."""
import argparse
import csv
import gzip
import json
import math
import os
from pathlib import Path
import platform
import random
import shutil
import statistics
import struct
import subprocess
import tempfile
import time

BLOCK = 4096
RESERVE = 4 * 1024**2
TABLE = []
for value in range(256):
    for _ in range(8):
        value = (value >> 1) ^ (0x82F63B78 if value & 1 else 0)
    TABLE.append(value)


def crc32c(data):
    value = 0xFFFFFFFF
    for byte in data:
        value = TABLE[(value ^ byte) & 255] ^ (value >> 8)
    return value ^ 0xFFFFFFFF


def check_crc(data, offset):
    stored = struct.unpack_from('<I', data, offset)[0]
    if stored != crc32c(data[:offset] + bytes(4) + data[offset + 4:]):
        raise RuntimeError('independent metadata checksum mismatch')
    return stored


def footprint(fixture, backend):
    """Distinguish allocated file blocks from the two protected LeafStor graphs."""
    if backend == 'files':
        directory = fixture / 'objects'
        entries = list(directory.iterdir())
        if any(not entry.is_file() or entry.is_symlink() for entry in entries):
            raise RuntimeError('unexpected object-directory entry')
        return dict(type='footprint', backend=backend, object_files=len(entries),
                    file_logical_bytes=sum(p.stat().st_size for p in entries),
                    file_allocated_bytes=sum(p.stat().st_blocks * 512 for p in entries),
                    directory_allocated_bytes=directory.stat().st_blocks * 512,
                    xattr_value_bytes=sum(len(os.getxattr(p, 'user.leafstor.cost')) for p in entries),
                    note='st_blocks omits inode-table and shared filesystem metadata costs')
    image = fixture / 'member.img'
    stat = image.stat()
    capacity = (stat.st_size - RESERVE) // BLOCK
    protected, payload_blocks, metadata_blocks = set(range(4)), set(), set()
    graphs = []
    with image.open('rb', buffering=0) as stream:
        def read(lba, blocks):
            if lba < 0 or lba + blocks > capacity:
                raise RuntimeError('out-of-volume graph reference')
            stream.seek(RESERVE + lba * BLOCK)
            data = stream.read(blocks * BLOCK)
            if len(data) != blocks * BLOCK:
                raise RuntimeError('short image read')
            return data

        for slot_index in range(2):
            slot = read(slot_index, 1)
            check_crc(slot, 68)
            if slot[:8] != b'LEAFSTOR':
                raise RuntimeError('invalid slot magic')
            generation, catalog_lba = struct.unpack_from('<QQ', slot, 40)
            used, payload_used, metadata_used = set(), set(), set()

            def claim(lba, count, metadata):
                if lba < 4 or lba + count > capacity:
                    raise RuntimeError('invalid allocation in graph')
                blocks = set(range(lba, lba + count))
                if used.intersection(blocks):
                    raise RuntimeError('overlapping allocations within a generation')
                used.update(blocks)
                (metadata_used if metadata else payload_used).update(blocks)

            def page(lba, kind):
                if lba % 4:
                    raise RuntimeError('unaligned page')
                claim(lba, 4, True)
                data = read(lba, 4)
                check_crc(data, 40)
                magic, version, actual_kind, level, self_lba, born = struct.unpack_from('<4sHBBQQ', data)
                if (magic, version, actual_kind, level, self_lba) != (b'LSPG', 1, kind, 0, lba):
                    raise RuntimeError('unexpected page header')
                if not 1 <= born <= generation or data[56:72] != slot[16:32]:
                    raise RuntimeError('page identity/generation mismatch')
                return data

            catalog = page(catalog_lba, 1)
            if struct.unpack_from('<I', catalog, 40)[0] != struct.unpack_from('<I', slot, 56)[0]:
                raise RuntimeError('catalog reference CRC mismatch')
            bucket_count = struct.unpack_from('<H', catalog, 32)[0]
            key_count = 0
            for bucket in range(bucket_count):
                root = struct.unpack_from('<Q', catalog, 128 + bucket * 96 + 8)[0]
                leaf = page(root, 3)
                count, prefix_len = struct.unpack_from('<HH', leaf, 32)
                prefix = leaf[128:128 + prefix_len]
                previous = None
                for index in range(count):
                    offset, cell_len = struct.unpack_from('<HH', leaf, 128 + prefix_len + index * 4)
                    suffix_len, mode = struct.unpack_from('<HB', leaf, offset)
                    if cell_len != 64 + suffix_len or offset + cell_len > len(leaf):
                        raise RuntimeError('invalid leaf cell')
                    key = prefix + leaf[offset + 64:offset + cell_len]
                    if previous is not None and previous >= key:
                        raise RuntimeError('leaf keys not ordered')
                    previous = key
                    size = struct.unpack_from('<Q', leaf, offset + 8)[0]
                    lba, length, checksum = struct.unpack_from('<QII', leaf, offset + 40)
                    if mode == 0:
                        if (size, lba, length, checksum) != (0, 0, 0, 0):
                            raise RuntimeError('invalid empty object')
                    elif mode == 1 and size == length and 0 < size <= 1024**2:
                        claim(lba, (size + BLOCK - 1) // BLOCK, False)
                    else:
                        raise RuntimeError('unsupported object mode')
                key_count += count
            protected.update(used)
            metadata_blocks.update(metadata_used)
            payload_blocks.update(payload_used)
            graphs.append(dict(generation=generation, keys=key_count,
                               graph_bytes=len(used) * BLOCK))
    return dict(type='footprint', backend=backend, file_logical_bytes=stat.st_size,
                file_allocated_bytes=stat.st_blocks * 512, member_reserve_bytes=RESERVE,
                protected_volume_bytes=len(protected) * BLOCK,
                protected_payload_bytes=len(payload_blocks) * BLOCK,
                protected_metadata_bytes=(len(metadata_blocks) + 4) * BLOCK,
                slots=graphs,
                note='protected graph footprint is NOT current allocated or automatically reclaimable space')


def command(cmd, timeout=600):
    result = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    if result.returncode:
        raise RuntimeError(f'command failed ({result.returncode}): {cmd}\n{result.stdout}\n{result.stderr}')
    return result.stdout


def sync_directory(path):
    fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def environment(repo, scratch, cpu):
    data = dict(recorded_utc=time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()),
                platform=platform.platform(), python=platform.python_version(),
                uname=list(platform.uname()), cpu_affinity=sorted(os.sched_getaffinity(0)),
                selected_cpu=cpu, scratch_filesystem=command(['stat', '-f', '-c', '%T', str(scratch)]).strip(),
                compiler=command(['cc', '--version']).splitlines()[0],
                clock_ticks=os.sysconf('SC_CLK_TCK'),
                note='WSL virtual disk, buffered POSIX I/O, warm page cache, no hardware power cut')
    for name, path in [('os_release', '/etc/os-release'), ('cpuinfo', '/proc/cpuinfo'),
                       ('meminfo', '/proc/meminfo'), ('mountinfo', '/proc/self/mountinfo')]:
        data[name] = Path(path).read_text()
    # Git worktrees created by Windows may have an unreadable .git path in WSL.
    data['source_files'] = {}
    import hashlib
    for pattern in ['src/*.c', 'src/*.h', 'include/leafstor/*.h', 'experiments/*.c',
                    'experiments/*.h', 'scripts/run-object-cost.py', 'Makefile']:
        for path in repo.glob(pattern):
            data['source_files'][str(path.relative_to(repo))] = hashlib.sha256(path.read_bytes()).hexdigest()
    return data


def summarize(rows, output):
    phases = [row for row in rows if row.get('type') == 'phase']
    summaries = []
    # Student t 0.975 quantiles for the intended small number of paired trials.
    critical = {1: 12.706, 2: 4.303, 3: 3.182, 4: 2.776, 5: 2.571,
                6: 2.447, 7: 2.365, 8: 2.306, 9: 2.262}
    for case in sorted({row['case'] for row in phases}):
        for phase in ('overwrite', 'get'):
            selected = [row for row in phases if row['case'] == case and row['phase'] == phase]
            pairs = {}
            for row in selected:
                pairs.setdefault(row['trial'], {})[row['backend']] = row
            if any(set(pair) != {'leaf', 'files'} for pair in pairs.values()):
                raise RuntimeError('incomplete paired trial')
            summary = dict(case=case, phase=phase, trials=len(pairs), metrics={})
            for field, per_op in [('wall_ns', True), ('cpu_ns', True), ('p50_ns', False),
                                  ('p95_ns', False), ('p99_ns', False)]:
                values = {backend: [pair[backend][field] / (pair[backend]['samples'] if per_op else 1)
                                    for pair in pairs.values()] for backend in ('leaf', 'files')}
                logs = [math.log(a / b) for a, b in zip(values['leaf'], values['files'])]
                center = statistics.mean(logs)
                interval = None
                if len(logs) > 1:
                    radius = critical.get(len(logs) - 1, 1.96) * statistics.stdev(logs) / math.sqrt(len(logs))
                    interval = [math.exp(center - radius), math.exp(center + radius)]
                summary['metrics'][field] = dict(
                    leaf_mean_ns=statistics.mean(values['leaf']), files_mean_ns=statistics.mean(values['files']),
                    paired_leaf_over_files=math.exp(center), ratio_95ci=interval,
                    leaf_faster_trials=sum(a < b for a, b in zip(values['leaf'], values['files'])),
                    leaf_trial_ns=values['leaf'], files_trial_ns=values['files'])
            summaries.append(summary)
    (output / 'summary.json').write_text(json.dumps(summaries, indent=2) + '\n')
    with (output / 'summary.csv').open('w', newline='') as stream:
        writer = csv.writer(stream)
        writer.writerow(['case', 'phase', 'metric', 'trials', 'leaf_mean_us', 'files_mean_us',
                         'leaf_over_files', 'ratio_ci_low', 'ratio_ci_high', 'leaf_faster_trials'])
        for entry in summaries:
            for name, metric in entry['metrics'].items():
                ci = metric['ratio_95ci'] or [None, None]
                writer.writerow([entry['case'], entry['phase'], name, entry['trials'],
                                 metric['leaf_mean_ns'] / 1000, metric['files_mean_ns'] / 1000,
                                 metric['paired_leaf_over_files'], *ci, metric['leaf_faster_trials']])
    return summaries


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--tmpdir', type=Path, default=Path(tempfile.gettempdir()))
    parser.add_argument('--trials', type=int, default=5, choices=range(1, 11))
    parser.add_argument('--samples', type=int, default=256)
    parser.add_argument('--warmup', type=int, default=32)
    parser.add_argument('--cpu', type=int, default=2)
    parser.add_argument('--binary', type=Path, help='override object-cost executable (e.g. sanitizer build)')
    parser.add_argument('--quick', action='store_true')
    args = parser.parse_args()
    if not __debug__:
        raise RuntimeError('run without Python -O')
    if platform.system() != 'Linux' or not 1 <= args.samples <= 256 or not 0 <= args.warmup <= 32:
        raise RuntimeError('requires Linux, 1..256 samples, 0..32 warm-up writes')
    repo = Path(__file__).resolve().parents[1]
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    scratch = Path(tempfile.mkdtemp(prefix='leafstor-cost-', dir=args.tmpdir)).resolve()
    sync_directory(scratch.parent)
    try:
        os.sched_setaffinity(0, {args.cpu})
        (output / 'environment.json').write_text(json.dumps(environment(repo, scratch, args.cpu), indent=2) + '\n')
        binary, churn = scratch / 'object-cost', scratch / 'object-churn'
        shutil.copy2(args.binary.resolve() if args.binary else repo / 'build/object-cost', binary)
        shutil.copy2(repo / 'build/object-churn', churn)
        cases = [dict(name=f'{size}-64-prefix', size=size, keys=64, style='prefix')
                 for size in (0, 4096, 65536, 1048576)]
        cases += [dict(name=f'4096-{keys}-prefix', size=4096, keys=keys, style='prefix') for keys in (1, 160)]
        cases += [dict(name='4096-64-random', size=4096, keys=64, style='random')]
        if args.quick:
            cases = cases[:2] + [cases[3]]
        plan = dict(trials=args.trials, samples=args.samples, warmup_overwrites=args.warmup,
                    get_warmup='one full verified GET per key', cases=cases, image_bytes=512 * 1024**2,
                    seed_rule='20261213 + case_index*100 + trial', order='shuffled cases, alternating backend order',
                    timing='operation only; fixture/key generation and byte oracle excluded',
                    interpretation='Exploratory paired ratios. A candidate signal requires >=15% improvement, '
                    'all five trials in the same direction, and the paired 95% log-ratio t interval excluding 1. '
                    'Intervals are not adjusted for multiple comparisons; tail percentiles are descriptive.',
                    limitations=['serial small namespace', 'warm cache', 'buffered ext4 on WSL',
                                 'no LIST or ordered index in file baseline', 'no raw-device/power-loss claims',
                                 'application bytes omit filesystem metadata and journal traffic'])
        (output / 'plan.json').write_text(json.dumps(plan, indent=2) + '\n')
        rows = []
        with (output / 'results.jsonl').open('w') as results, gzip.open(output / 'latencies.csv.gz', 'wt') as latency:
            latency.write('case,trial,backend,phase,index,latency_ns\n')

            def record(row, **extra):
                row.update(extra)
                rows.append(row)
                results.write(json.dumps(row, sort_keys=True) + '\n')
                results.flush()

            for trial in range(args.trials):
                order = list(enumerate(cases))
                random.Random(20261213 + trial).shuffle(order)
                for case_index, case in order:
                    backends = ['leaf', 'files'] if (trial + case_index) % 2 == 0 else ['files', 'leaf']
                    seed = 20261213 + case_index * 100 + trial
                    for sequence, backend in enumerate(backends):
                        fixture = scratch / f"t{trial}-{case['name']}-{backend}"
                        fixture.mkdir(mode=0o700)
                        sync_directory(scratch)
                        start = time.monotonic()
                        cmd = [str(binary), 'run', backend, str(fixture), str(case['size']), str(case['keys']),
                               str(args.warmup), str(args.samples), str(seed), str(plan['image_bytes']), case['style']]
                        for line in command(cmd).splitlines():
                            record(json.loads(line), case=case['name'], trial=trial, order=sequence)
                        for line in command([str(binary), 'verify', str(fixture)]).splitlines():
                            record(json.loads(line), case=case['name'], trial=trial, order=sequence)
                        record(footprint(fixture, backend), case=case['name'], trial=trial, seed=seed)
                        for line in (fixture / 'latencies.csv').read_text().splitlines()[1:]:
                            latency.write(f"{case['name']},{trial},{backend},{line}\n")
                        (output / f"expected-t{trial}-{case['name']}-{backend}.txt").write_bytes(
                            (fixture / 'expected.txt').read_bytes())
                        print(f"PASS trial={trial + 1}/{args.trials} case={case['name']} backend={backend} "
                              f"elapsed={time.monotonic() - start:.1f}s", flush=True)
                        if not fixture.is_relative_to(scratch) or fixture.is_symlink():
                            raise RuntimeError('fixture cleanup escaped scratch directory')
                        shutil.rmtree(fixture)
            fixture = scratch / 'churn'
            fixture.mkdir(mode=0o700)
            for operation in ('fill', 'resume', 'verify'):
                for line in command([str(churn), operation, str(fixture)]).splitlines():
                    record(json.loads(line), type='churn', case='4k-churn', trial=0)
                print(f'PASS churn {operation}', flush=True)
            for path in fixture.iterdir():
                if path.suffix != '.img' and path.is_file():
                    shutil.copy2(path, output / ('churn-' + path.name))
        summaries = summarize(rows, output)
        print(f'COMPLETED {len(summaries)} phase comparisons; results: {output}', flush=True)
    except BaseException:
        print(f'FAILED: retained disposable fixtures at {scratch}', flush=True)
        raise
    else:
        # scratch was created by this process, resolved once, and never accepts a user image path.
        shutil.rmtree(scratch)


if __name__ == '__main__':
    main()
