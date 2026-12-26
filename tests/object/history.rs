// SPDX-License-Identifier: Apache-2.0
//! Replayable M1 histories. The expected views advance from the chosen cut,
//! never from the generation or bytes returned by the store under test.
use super::{BLOCK, Device, E, RESERVE, UUID, initialized, poll, reopen};
use leafstor::{
    block::VolumeState,
    executor::block_on,
    format,
    object::Store,
    sim::{Fault, Operation, SimBackend},
};
use std::collections::{BTreeMap, BTreeSet};
use std::task::Poll;

type Name = (&'static str, &'static [u8]);
type View = BTreeMap<Name, usize>;
type Blocks = BTreeSet<u64>;
const NAMES: [Name; 4] = [
    ("lab", b"logs/a"),
    ("aux", b"logs/a"),
    ("lab", b"logs/a\0"),
    ("lab", b"logs//../b"),
];

// Four names and seven lengths cycle independently. Attempt numbers are
// unique even when an interrupted PUT leaves the generation unchanged.
fn body(step: usize) -> Vec<u8> {
    let len = [0, 1, 4095, 4096, 4097, 8192, 8193][step % 7];
    (0..len).map(|i| ((i + step * 31) % 251) as u8).collect()
}

async fn put(store: &mut Store<SimBackend>, step: usize) -> Result<(), E> {
    let (bucket, key) = NAMES[step % NAMES.len()];
    store
        .put_with_metadata(
            bucket,
            key,
            &body(step),
            step as i64,
            (step as u128).to_le_bytes(),
        )
        .await
}

struct History {
    generation: u64,
    current: View,
    previous: View,
}

fn fixture() -> (Store<SimBackend>, Device, History) {
    let (mut store, device) = initialized(96);
    block_on(store.create_bucket("aux")).unwrap();
    let mut model = History {
        generation: 3,
        current: View::new(),
        previous: View::new(),
    };
    for step in 0..NAMES.len() {
        block_on(put(&mut store, step)).unwrap();
        model.commit(step);
    }
    (store, device, model)
}

// Walk each root separately using the v1 codecs. Neither Store's selected
// catalog nor the allocator's bitmap supplies the set of protected LBAs.
fn graph(volume: &[u8], generation: u64, expected: &View) -> Blocks {
    let capacity = (volume.len() / BLOCK) as u64;
    let offset = ((generation - 1) % 2) as usize * BLOCK;
    let slot = format::slot_decode(&volume[offset..offset + BLOCK], &UUID, capacity).unwrap();
    assert_eq!(slot.generation, generation);
    let mut used = Blocks::new();
    let mut run = |lba: u64, count: u64| {
        assert!(lba >= 4 && lba + count <= capacity);
        for block in lba..lba + count {
            assert!(
                used.insert(block),
                "generation {generation} reuses LBA {block}"
            );
        }
        &volume[lba as usize * BLOCK..(lba + count) as usize * BLOCK]
    };
    let catalog = format::catalog_decode(run(slot.catalog_lba, 4), &UUID, capacity, &slot).unwrap();
    assert_eq!(catalog.buckets.len(), 2);
    let mut seen = 0;
    for (bucket, (name, id)) in catalog.buckets.iter().zip([("aux", 2), ("lab", 1)]) {
        assert_eq!((bucket.name.as_str(), bucket.id), (name, id));
        let leaf =
            format::leaf_decode(run(bucket.root, 4), &UUID, capacity, generation, bucket).unwrap();
        for entry in leaf.entries {
            let step = *expected
                .get(&(name, entry.key.as_slice()))
                .unwrap_or_else(|| {
                    panic!(
                        "generation {generation}: unexpected key {name}/{:?}",
                        entry.key
                    )
                });
            let bytes = body(step);
            assert_eq!(entry.mtime_ns, step as i64);
            assert_eq!(entry.tag, (step as u128).to_le_bytes());
            assert_eq!(entry.size, bytes.len() as u64);
            assert_eq!(entry.crc, format::crc32c(&bytes));
            if !bytes.is_empty() {
                let extent = run(entry.lba, bytes.len().div_ceil(BLOCK) as u64);
                assert!(extent.starts_with(&bytes), "bad payload at step {step}");
                assert!(extent[bytes.len()..].iter().all(|&b| b == 0));
            }
            seen += 1;
        }
    }
    assert_eq!(seen, expected.len());
    used
}

impl History {
    fn commit(&mut self, step: usize) {
        self.previous.clone_from(&self.current);
        self.current.insert(NAMES[step % NAMES.len()], step);
        self.generation += 1;
    }

    fn protected(&self, member: &[u8]) -> Blocks {
        let volume = &member[RESERVE..];
        let mut used = graph(volume, self.generation, &self.current);
        used.extend(graph(volume, self.generation - 1, &self.previous));
        used
    }

    fn check_values(&self, store: &mut Store<SimBackend>) {
        assert_eq!(store.generation(), self.generation);
        for (&(bucket, key), &step) in &self.current {
            let actual = block_on(store.get(bucket, key)).unwrap();
            assert!(
                actual == body(step),
                "wrong value for {bucket}/{key:?} at step {step}"
            );
        }
    }

    fn recover(&self, store: Store<SimBackend>, device: &Device, crash: bool) -> Store<SimBackend> {
        device.borrow_mut().reset_trace();
        let mut store = reopen(store, device, crash);
        assert!(!store.read_only());
        self.check_values(&mut store);
        assert_only_reads(device);
        store
    }
}

fn assert_only_reads(device: &Device) {
    assert!(
        device
            .borrow()
            .trace
            .iter()
            .all(|t| t.operation == Operation::Read)
    );
}

// The simulator splits transfers at 4 KiB. Convert member offsets back to
// volume blocks and allow publication only to the inactive slot.
fn private_writes(device: &Device, generation: u64, protected: &Blocks) -> Blocks {
    let mut written = Blocks::new();
    for t in &device.borrow().trace {
        if t.operation != Operation::Write {
            continue;
        }
        assert_eq!(t.length, BLOCK as u64);
        let offset = t.offset.checked_sub(RESERVE as u64).unwrap();
        assert_eq!(offset % BLOCK as u64, 0);
        let lba = offset / BLOCK as u64;
        if lba < 4 {
            assert_eq!(lba, generation % 2);
        } else {
            assert!(
                !protected.contains(&lba),
                "generation {generation} overwrote LBA {lba}"
            );
            assert!(written.insert(lba), "duplicate write at LBA {lba}");
        }
    }
    written
}

#[test]
fn overwrite_until_full_reopen_and_reuse_only_unprotected_runs() {
    let (store, device, mut model) = fixture();
    let mut store = model.recover(store, &device, true);
    let mut reserved = model.protected(&device.borrow().volatile_bytes);
    let mut written = Blocks::new();
    let mut reuses = 0;
    let mut full = 0;
    for step in NAMES.len()..NAMES.len() + 128 {
        device.borrow_mut().reset_trace();
        let result = block_on(put(&mut store, step));
        if result == Err(E::NoSpace) {
            model.check_values(&mut store);
            assert_only_reads(&device);
            assert!(
                model
                    .protected(&device.borrow().volatile_bytes)
                    .is_subset(&reserved)
            );
            store = model.recover(store, &device, full % 2 == 0);
            reserved = model.protected(&device.borrow().volatile_bytes);
            full += 1;
            device.borrow_mut().reset_trace();
            block_on(put(&mut store, step)).unwrap();
        } else {
            result.unwrap();
        }
        let fresh = private_writes(&device, model.generation, &reserved);
        reuses += fresh.intersection(&written).count();
        written.extend(&fresh);
        reserved.extend(fresh);
        model.commit(step);
        assert_eq!(store.generation(), model.generation);
        assert!(
            model
                .protected(&device.borrow().durable_bytes)
                .is_subset(&reserved)
        );
    }
    assert!(full >= 2 && reuses > 0);
    let store = model.recover(store, &device, true);
    model.recover(store, &device, false);
    model.protected(&device.borrow().volatile_bytes);
    println!(
        "generation {}, {full} NoSpace recoveries, {reuses} repeated block writes",
        model.generation
    );
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Cut {
    PrivateWrite,
    Prepared,
    SlotIo,
    LostSlot,
    CachedSlot,
    PersistedSlot,
    BeforeAck,
    Acknowledged,
    TornSlot,
}

// Each attempt follows OPEN. Count barriers instead of assuming a particular
// number of payload or metadata commands. Pumping completes a device request
// before the writer observes its completion on the next poll.
fn interrupt(store: &mut Store<SimBackend>, device: &Device, step: usize, cut: Cut) {
    device.borrow_mut().reset_trace();
    device.borrow_mut().auto_complete = false;
    let mut future = Box::pin(put(store, step));
    let mut flushes = 0;
    loop {
        if let Poll::Ready(result) = poll(future.as_mut()) {
            match cut {
                Cut::Acknowledged => {
                    result.unwrap();
                    assert_eq!(flushes, 3);
                }
                Cut::PrivateWrite | Cut::Prepared | Cut::BeforeAck => panic!("missed {cut:?}"),
                _ => assert_eq!(result, Err(E::Unknown), "step {step}, {cut:?}"),
            }
            break;
        }
        let mut d = device.borrow_mut();
        let event = *d.trace.last().unwrap();
        assert!(d.pump());
        let next = d.submissions + 1;
        match event.operation {
            Operation::Read => {}
            Operation::Write if event.offset >= (RESERVE + 4 * BLOCK) as u64 => {
                assert_eq!(flushes, 1, "reopen must stabilize before reuse");
                if cut == Cut::PrivateWrite {
                    break;
                }
            }
            Operation::Write => {
                assert_eq!(flushes, 2);
                let prefix = match cut {
                    Cut::LostSlot | Cut::CachedSlot => 0,
                    Cut::PersistedSlot => usize::MAX,
                    Cut::TornSlot => event.offset as usize + 48,
                    _ => continue,
                };
                d.fault_at(next, Fault::FlushPrefix(prefix));
            }
            Operation::Flush => {
                flushes += 1;
                match (flushes, cut) {
                    (2, Cut::Prepared) | (3, Cut::BeforeAck) => break,
                    (2, Cut::SlotIo) => d.fault_at(next, Fault::Io),
                    _ => {}
                }
            }
        }
    }
    drop(future);
    device.borrow_mut().auto_complete = true;
    if cut != Cut::Acknowledged {
        assert_eq!(store.volume().state(), VolumeState::Fenced);
        assert_eq!(block_on(store.get("lab", b"logs/a")), Err(E::Closed));
    }
}

#[test]
fn interrupted_overwrites_recover_whole_views_across_reused_blocks() {
    use Cut::*;
    // Nine steps rotate through all four names, seven lengths and both slots.
    // A cached slot must survive the crash on the very next private write.
    let cycle = [
        CachedSlot,
        PrivateWrite,
        SlotIo,
        Acknowledged,
        Prepared,
        LostSlot,
        PersistedSlot,
        BeforeAck,
        Acknowledged,
    ];
    let (store, device, mut model) = fixture();
    let mut store = model.recover(store, &device, true);
    let end = NAMES.len() + 12 * cycle.len();
    for (step, cut) in (NAMES.len()..end).zip(cycle.into_iter().cycle()) {
        let protected = model.protected(&device.borrow().volatile_bytes);
        let previous = model.generation;
        interrupt(&mut store, &device, step, cut);
        assert!(!private_writes(&device, previous, &protected).is_empty());
        if cut == CachedSlot {
            // The next process sees a newer slot than stable media does.
            model.protected(&device.borrow().durable_bytes);
        }
        if matches!(cut, CachedSlot | PersistedSlot | BeforeAck | Acknowledged) {
            model.commit(step);
        }
        assert_eq!(
            store.generation(),
            previous + u64::from(cut == Acknowledged),
            "premature publication at step {step}, {cut:?}"
        );
        store = model.recover(store, &device, cut != CachedSlot);
    }

    // A torn slot is terminal for writable M1 recovery. Check the sole
    // surviving graph without performing a repair or advancing its generation.
    let protected = model.protected(&device.borrow().volatile_bytes);
    interrupt(&mut store, &device, end, TornSlot);
    private_writes(&device, model.generation, &protected);
    device.borrow_mut().reset_trace();
    let mut store = reopen(store, &device, true);
    assert!(store.read_only());
    model.check_values(&mut store);
    graph(
        &device.borrow().durable_bytes[RESERVE..],
        model.generation,
        &model.current,
    );
    assert_eq!(
        block_on(store.put("lab", b"logs/a", b"no")),
        Err(E::ReadOnly)
    );
    assert_only_reads(&device);
    println!(
        "torn slot recovered read-only at generation {}",
        model.generation
    );
}
