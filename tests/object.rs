// SPDX-License-Identifier: Apache-2.0
#[path = "object/history.rs"]
mod history;

use leafstor::ObjectError as E;
use leafstor::block::{MEMBER_RESERVE_BYTES, Volume, VolumeState};
use leafstor::executor::block_on;
use leafstor::format::{self, Slot};
use leafstor::object::Store;
use leafstor::sim::{Fault, Operation, SimBackend, SimDevice, Trace};
use std::{
    cell::RefCell,
    future::Future,
    pin::Pin,
    rc::Rc,
    task::{Context, Poll, Waker},
};

const RESERVE: usize = MEMBER_RESERVE_BYTES as usize;
const BLOCK: usize = 4096;
const UUID: [u8; 16] = [0x12, 0x34, 0x56, 0x78, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0];
const KEY: &[u8] = b"logs/2026/a.bin";
type Device = Rc<RefCell<SimDevice>>;

fn original() -> Vec<u8> {
    (0..4097).map(|i| (i % 251) as u8).collect()
}
fn replacement() -> Vec<u8> {
    (0..8193).map(|i| (255 - i % 251) as u8).collect()
}
fn bind(device: &Device, uuid: [u8; 16]) -> Store<SimBackend> {
    let volume = Volume::open(SimBackend::from_device(device.clone()), [1; 16]).unwrap();
    Store::new(volume, uuid).unwrap()
}
fn fresh(blocks: usize) -> (Store<SimBackend>, Device) {
    let backend = SimBackend::new(RESERVE + blocks * BLOCK);
    let device = backend.device.clone();
    let store = Store::new(Volume::open(backend, [1; 16]).unwrap(), UUID).unwrap();
    (store, device)
}
fn initialized(blocks: usize) -> (Store<SimBackend>, Device) {
    let (mut store, device) = fresh(blocks);
    block_on(store.initialize()).unwrap();
    assert_eq!(store.generation(), 1);
    block_on(store.create_bucket("lab")).unwrap();
    assert_eq!(store.generation(), 2);
    (store, device)
}
fn reopen(store: Store<SimBackend>, device: &Device, power_loss: bool) -> Store<SimBackend> {
    drop(store);
    if power_loss {
        device.borrow_mut().crash();
    } else {
        device.borrow_mut().restart();
    }
    device.borrow_mut().clear_fault();
    let mut store = bind(device, UUID);
    block_on(store.open()).unwrap();
    store
}
fn seed() -> (Store<SimBackend>, Device) {
    let (mut store, device) = initialized(64);
    block_on(store.put_with_metadata("lab", KEY, &original(), 3, [3; 16])).unwrap();
    assert_eq!(store.generation(), 3);
    let store = reopen(store, &device, false);
    device.borrow_mut().reset_trace();
    (store, device)
}
fn read_u64(bytes: &[u8], offset: usize) -> u64 {
    u64::from_le_bytes(bytes[offset..offset + 8].try_into().unwrap())
}
fn read_u16(bytes: &[u8], offset: usize) -> usize {
    u16::from_le_bytes(bytes[offset..offset + 2].try_into().unwrap()) as usize
}
fn reseal(bytes: &mut [u8], offset: usize) {
    bytes[offset..offset + 4].fill(0);
    let crc = format::crc32c(bytes);
    bytes[offset..offset + 4].copy_from_slice(&crc.to_le_bytes());
}
fn writes(device: &Device) -> usize {
    device
        .borrow()
        .trace
        .iter()
        .filter(|t| t.operation == Operation::Write)
        .count()
}
fn poll<T>(future: Pin<&mut impl Future<Output = T>>) -> Poll<T> {
    future.poll(&mut Context::from_waker(Waker::noop()))
}
fn assert_image(image: &[u8], generation: u64, degraded: bool) {
    let (mut store, device) = fresh((image.len() - RESERVE) / BLOCK);
    {
        let mut d = device.borrow_mut();
        d.volatile_bytes.copy_from_slice(image);
        d.durable_bytes.copy_from_slice(image);
    }
    block_on(store.open()).unwrap();
    assert_eq!(store.generation(), generation);
    assert_eq!(store.read_only(), degraded);
    assert_eq!(
        block_on(store.get("lab", KEY)).unwrap(),
        if generation == 3 {
            original()
        } else {
            replacement()
        }
    );
    assert!(
        device
            .borrow()
            .trace
            .iter()
            .all(|t| t.operation == Operation::Read)
    );
    if degraded {
        assert_eq!(block_on(store.put("lab", KEY, b"bad")), Err(E::ReadOnly));
    }
    assert_eq!(device.borrow().volatile_bytes, image);
}
fn successful_update_trace() -> Vec<Trace> {
    let (mut store, device) = seed();
    block_on(store.put_with_metadata("lab", KEY, &replacement(), 4, [4; 16])).unwrap();
    assert_eq!(store.generation(), 4);
    device.borrow().trace.clone()
}

#[test]
fn binding_requires_explicit_blank_initialization_and_expected_uuid() {
    let (mut store, device) = fresh(64);
    *device.borrow_mut().volatile_bytes.last_mut().unwrap() = 0xff;
    assert_eq!(block_on(store.initialize()), Err(E::NotEmpty));
    assert_eq!(writes(&device), 0);
    let (store, device) = seed();
    let image = device.borrow().volatile_bytes.clone();
    drop(store);
    let mut wrong = bind(&device, [0x77; 16]);
    assert_eq!(block_on(wrong.open()), Err(E::Identity));
    let mut initialize_again = bind(&device, UUID);
    assert_eq!(block_on(initialize_again.initialize()), Err(E::NotEmpty));
    assert_eq!(device.borrow().volatile_bytes, image);
    assert_eq!(writes(&device), 0);
    let backend = SimBackend::new(RESERVE + 64 * BLOCK);
    assert!(matches!(
        Store::new(Volume::open(backend, [1; 16]).unwrap(), [0; 16]),
        Err(E::Invalid)
    ));
}

#[test]
fn namespace_preserves_byte_keys_and_bucket_isolation() {
    let (mut store, device) = initialized(256);
    assert_eq!(block_on(store.create_bucket("lab")), Err(E::Exists));
    block_on(store.create_bucket("abc")).unwrap();
    let keys: &[&[u8]] = &[
        b"a//b",
        b"a/b",
        b"a/../b",
        b"b",
        b"a\0b",
        b"a",
        "é".as_bytes(),
        "e\u{301}".as_bytes(),
    ];
    for (i, key) in keys.iter().enumerate() {
        block_on(store.put("lab", key, &[i as u8])).unwrap();
    }
    block_on(store.put("abc", keys[0], b"")).unwrap();
    let long_key = vec![b'x'; 1024];
    block_on(store.put("lab", &long_key, &original())).unwrap();
    let mut store = reopen(store, &device, true);
    assert_eq!(store.generation(), 13);
    for (i, key) in keys.iter().enumerate() {
        assert_eq!(block_on(store.get("lab", key)).unwrap(), [i as u8]);
    }
    assert_eq!(block_on(store.get("abc", keys[0])).unwrap(), b"");
    assert_eq!(block_on(store.get("lab", &long_key)).unwrap(), original());
    let before = writes(&device);
    assert_eq!(
        block_on(store.get("lab", &long_key[..1023])),
        Err(E::NotFound)
    );
    for key in [b"".as_slice(), vec![b'x'; 1025].as_slice(), &[0xc0, 0x80]] {
        assert_eq!(block_on(store.put("lab", key, b"")), Err(E::Invalid));
    }
    for bucket in ["", "-lab", "lab-", "A", "a/b", "a\0b"] {
        assert_eq!(block_on(store.create_bucket(bucket)), Err(E::Invalid));
    }
    assert_eq!(writes(&device), before);
    assert_eq!(store.generation(), 13);
}

#[test]
fn lengths_limits_and_no_space_preserve_old_root() {
    let (mut store, device) = seed();
    let image = device.borrow().volatile_bytes.clone();
    assert_eq!(
        block_on(store.put_declared("missing", KEY, b"", 1_048_577)),
        Err(E::TooLarge)
    );
    assert_eq!(
        block_on(store.put_declared("missing", KEY, b"", 1)),
        Err(E::Length)
    );
    assert_eq!(
        block_on(store.put_declared("missing", KEY, b"", 0)),
        Err(E::NotFound)
    );
    assert_eq!(
        block_on(store.put_declared("lab", KEY, &original(), 4096)),
        Err(E::Length)
    );
    assert_eq!(
        block_on(store.put_declared("lab", KEY, &original(), 4098)),
        Err(E::Length)
    );
    assert_eq!(
        block_on(store.put("lab", KEY, &vec![1; 1_048_577])),
        Err(E::TooLarge)
    );
    let mut output = [0xa5; 4096];
    assert_eq!(
        block_on(store.get_into("lab", KEY, &mut output)),
        Err(E::Length)
    );
    assert!(output.iter().all(|b| *b == 0xa5));
    assert_eq!(
        block_on(store.put("lab", KEY, &vec![1; 1_048_576])),
        Err(E::NoSpace)
    );
    assert_eq!(device.borrow().volatile_bytes, image);
    let mut store = reopen(store, &device, true);
    assert_eq!(block_on(store.get("lab", KEY)).unwrap(), original());
    let (mut store, device) = initialized(320);
    let large: Vec<_> = (0..1_048_576).map(|i| (i % 251) as u8).collect();
    block_on(store.put("lab", KEY, &large)).unwrap();
    let mut store = reopen(store, &device, true);
    assert_eq!(block_on(store.get("lab", KEY)).unwrap(), large);
}

#[test]
fn directory_limits_reject_without_publication() {
    let (mut store, device) = initialized(256);
    let mut name = vec![b'q'; 1024];
    for i in 0..14 {
        name[0] = b'a' + i;
        block_on(store.put("lab", &name, b"")).unwrap();
    }
    let before = device.borrow().volatile_bytes.clone();
    name[0] = b'o';
    assert_eq!(block_on(store.put("lab", &name, b"")), Err(E::Full));
    assert_eq!(device.borrow().volatile_bytes, before);
    let mut store = reopen(store, &device, true);
    assert_eq!(store.generation(), 16);
    name[0] = b'n';
    assert_eq!(block_on(store.get("lab", &name)).unwrap(), b"");

    let (mut store, device) = initialized(1100);
    for i in 0..127 {
        block_on(store.create_bucket(&format!("b{i:03}"))).unwrap();
    }
    assert_eq!(block_on(store.create_bucket("b126")), Err(E::Exists));
    assert_eq!(block_on(store.create_bucket("overflow")), Err(E::Full));
    assert_eq!(reopen(store, &device, true).generation(), 129);
}

#[test]
fn interrupted_commits_have_only_complete_old_or_new_values() {
    let (mut store, device) = seed();
    device.borrow_mut().auto_complete = false;
    let data = replacement();
    let mut future = Box::pin(store.put_with_metadata("lab", KEY, &data, 4, [4; 16]));
    assert!(poll(future.as_mut()).is_pending());
    let mut barriers = 0;
    let mut private_writes = 0;
    let mut slot_seen = false;
    let mut final_flush_pumped = false;
    loop {
        let event = *device.borrow().trace.last().unwrap();
        assert!(device.borrow().pending());
        if event.operation == Operation::Flush {
            barriers += 1;
            if barriers == 3 {
                assert!(slot_seen);
                let (durable, volatile) = {
                    let d = device.borrow();
                    (d.durable_bytes.clone(), d.volatile_bytes.clone())
                };
                assert_image(&durable, 3, false);
                assert_image(&volatile, 4, false);
                let mut torn = durable;
                torn[RESERVE + BLOCK..RESERVE + BLOCK + 48]
                    .copy_from_slice(&volatile[RESERVE + BLOCK..RESERVE + BLOCK + 48]);
                assert_image(&torn, 3, true);
                device.borrow_mut().pump();
                // Persisted final flush, but the operation has not observed its completion.
                assert_image(&device.borrow().durable_bytes, 4, false);
                final_flush_pumped = true;
            }
        }
        if event.operation == Operation::Write && event.offset < (RESERVE + 4 * BLOCK) as u64 {
            assert_eq!(barriers, 2);
            assert_eq!(event.offset, (RESERVE + BLOCK) as u64);
            assert!(!slot_seen);
            slot_seen = true;
        }
        if !final_flush_pumped {
            device.borrow_mut().pump();
        }
        if event.operation == Operation::Write && !slot_seen {
            private_writes += 1;
            assert_image(&device.borrow().volatile_bytes, 3, false);
        }
        match poll(future.as_mut()) {
            Poll::Pending => assert!(!final_flush_pumped),
            Poll::Ready(result) => {
                result.unwrap();
                break;
            }
        }
    }
    drop(future);
    assert_eq!(private_writes, 11);
    assert_eq!(barriers, 3); // one reopen stabilization plus two commit barriers
    assert_eq!(store.generation(), 4);
    device.borrow_mut().auto_complete = true;
    for _ in 0..2 {
        store = reopen(store, &device, true);
        assert_eq!(store.generation(), 4);
        assert_eq!(block_on(store.get("lab", KEY)).unwrap(), replacement());
    }
}

#[test]
fn flush_and_slot_failures_fence_and_preserve_recovery_outcomes() {
    let trace = successful_update_trace();
    let flushes: Vec<_> = trace
        .iter()
        .enumerate()
        .filter_map(|(i, t)| (t.operation == Operation::Flush).then_some(i + 1))
        .collect();
    let slot = trace
        .iter()
        .position(|t| t.operation == Operation::Write && t.offset == (RESERVE + BLOCK) as u64)
        .unwrap()
        + 1;
    let trials = [
        (flushes[1], Fault::FlushPrefix(usize::MAX), E::Io, 3, false),
        (slot, Fault::Io, E::Unknown, 3, false),
        (flushes[2], Fault::FlushPrefix(0), E::Unknown, 3, false),
        (
            flushes[2],
            Fault::FlushPrefix(RESERVE + BLOCK + 48),
            E::Unknown,
            3,
            true,
        ),
        (
            flushes[2],
            Fault::FlushPrefix(usize::MAX),
            E::Unknown,
            4,
            false,
        ),
    ];
    for (submission, fault, error, generation, degraded) in trials {
        let (mut store, device) = seed();
        device.borrow_mut().fault_at(submission, fault);
        assert_eq!(
            block_on(store.put_with_metadata("lab", KEY, &replacement(), 4, [4; 16])),
            Err(error)
        );
        assert_eq!(device.borrow().submissions, submission);
        assert_eq!(store.volume().state(), VolumeState::Fenced);
        assert_eq!(block_on(store.put("lab", KEY, b"retry")), Err(E::Closed));
        assert_image(&device.borrow().durable_bytes, generation, degraded);
        if submission == flushes[1] {
            let mut store = reopen(store, &device, true);
            block_on(store.put_with_metadata("lab", KEY, &replacement(), 4, [4; 16])).unwrap();
            assert_image(&device.borrow().durable_bytes, 4, false);
        }
    }
}

#[test]
fn every_private_block_persistence_subset_keeps_the_old_root_until_publication() {
    let (mut store, device) = seed();
    let first_commit_flush = successful_update_trace()
        .iter()
        .enumerate()
        .filter(|(_, t)| t.operation == Operation::Flush)
        .nth(1) // The first barrier stabilizes this reopened volume.
        .unwrap()
        .0
        + 1;
    device
        .borrow_mut()
        .fault_at(first_commit_flush, Fault::FlushPrefix(0));
    assert_eq!(
        block_on(store.put_with_metadata("lab", KEY, &replacement(), 4, [4; 16])),
        Err(E::Io)
    );
    assert_eq!(store.volume().state(), VolumeState::Fenced);
    drop(store);

    // A failed flush can leave any subset of the completed, disjoint 4 KiB
    // writes stable, including metadata without its payload. Preserve all other
    // bytes from the generation-3 member, including the two original slots.
    let (offsets, before, after) = {
        let d = device.borrow();
        let mut offsets = Vec::new();
        for t in d.trace.iter().filter(|t| t.operation == Operation::Write) {
            assert_eq!(t.length, BLOCK as u64);
            let offset = t.offset as usize;
            assert!(offset >= RESERVE + 4 * BLOCK && offset.is_multiple_of(BLOCK));
            assert!(!offsets.contains(&offset));
            offsets.push(offset);
        }
        assert_eq!(offsets.len(), 3 + 4 + 4); // payload, leaf, catalog
        (offsets, d.durable_bytes.clone(), d.volatile_bytes.clone())
    };
    let expected = original();
    for mask in 0..(1usize << offsets.len()) {
        {
            let mut d = device.borrow_mut();
            for (bit, &offset) in offsets.iter().enumerate() {
                let source = if mask & (1 << bit) == 0 {
                    &before
                } else {
                    &after
                };
                d.durable_bytes[offset..offset + BLOCK]
                    .copy_from_slice(&source[offset..offset + BLOCK]);
            }
            d.crash();
            d.reset_trace();
        }
        let mut recovered = bind(&device, UUID);
        assert_eq!(block_on(recovered.open()), Ok(()), "mask {mask:#05x}");
        assert_eq!(recovered.generation(), 3, "mask {mask:#05x}");
        assert!(!recovered.read_only());
        assert!(
            block_on(recovered.get("lab", KEY)).unwrap() == expected,
            "mask {mask:#05x}"
        );
        assert!(
            device
                .borrow()
                .trace
                .iter()
                .all(|t| t.operation == Operation::Read)
        );
    }

    // The final mask persisted every private block. First fit should reclaim
    // exactly those abandoned runs for a distinct, equally sized replacement.
    let mut store = bind(&device, UUID);
    block_on(store.open()).unwrap();
    device.borrow_mut().reset_trace();
    let next = vec![0x59; 8193];
    block_on(store.put_with_metadata("lab", KEY, &next, 5, [5; 16])).unwrap();
    let reused: Vec<_> = device
        .borrow()
        .trace
        .iter()
        .filter(|t| t.operation == Operation::Write && t.offset as usize >= RESERVE + 4 * BLOCK)
        .map(|t| t.offset as usize)
        .collect();
    assert_eq!(reused, offsets);
    let mut recovered = reopen(store, &device, true);
    assert_eq!(recovered.generation(), 4);
    assert_eq!(block_on(recovered.get("lab", KEY)).unwrap(), next);
}

#[test]
fn warm_reopen_stabilizes_cached_roots_before_reuse() {
    let trace = successful_update_trace();
    let final_flush = trace
        .iter()
        .rposition(|t| t.operation == Operation::Flush)
        .unwrap()
        + 1;
    for fail_stabilization in [false, true] {
        let (mut store, device) = seed();
        device
            .borrow_mut()
            .fault_at(final_flush, Fault::FlushPrefix(0));
        assert_eq!(
            block_on(store.put("lab", KEY, &replacement())),
            Err(E::Unknown)
        );
        {
            let d = device.borrow();
            assert_eq!(read_u64(&d.durable_bytes, RESERVE + BLOCK + 40), 2);
            assert_eq!(read_u64(&d.volatile_bytes, RESERVE + BLOCK + 40), 4);
        }
        let mut store = reopen(store, &device, false);
        device.borrow_mut().reset_trace();
        assert_eq!(block_on(store.get("lab", KEY)).unwrap(), replacement());
        assert!(
            device
                .borrow()
                .trace
                .iter()
                .all(|t| t.operation == Operation::Read)
        );
        device.borrow_mut().reset_trace();
        if fail_stabilization {
            device.borrow_mut().fault_at(5, Fault::FlushPrefix(0)); // four leaf reads, then stabilization
            assert_eq!(
                block_on(store.put("lab", KEY, &vec![0x55; 8193])),
                Err(E::Io)
            );
            assert_eq!(writes(&device), 0);
            assert_image(&device.borrow().durable_bytes, 3, false);
        } else {
            device.borrow_mut().auto_complete = false;
            let third = vec![0x55; 8193];
            let mut future = Box::pin(store.put("lab", KEY, &third));
            assert!(poll(future.as_mut()).is_pending());
            let mut flushes = 0;
            loop {
                let event = *device.borrow().trace.last().unwrap();
                if event.operation == Operation::Flush {
                    flushes += 1;
                }
                device.borrow_mut().pump();
                if event.operation == Operation::Write
                    && event.offset == (RESERVE + 8 * BLOCK) as u64
                {
                    assert_eq!(flushes, 1);
                    let mut image = device.borrow().durable_bytes.clone();
                    image[RESERVE + 8 * BLOCK..RESERVE + 9 * BLOCK].copy_from_slice(
                        &device.borrow().volatile_bytes[RESERVE + 8 * BLOCK..RESERVE + 9 * BLOCK],
                    );
                    assert_image(&image, 4, false);
                    break;
                }
                assert!(poll(future.as_mut()).is_pending());
            }
            drop(future);
            assert_eq!(block_on(store.get("lab", KEY)), Err(E::Closed));
        }
    }
}

#[test]
fn corrupt_payload_never_exposes_output_and_invalid_graphs_never_downgrade() {
    let (store, device) = seed();
    let image = device.borrow().durable_bytes.clone();
    let catalog = read_u64(&image, RESERVE + 48) as usize;
    let root = read_u64(&image, RESERVE + catalog * BLOCK + 136) as usize;
    let leaf = &image[RESERVE + root * BLOCK..RESERVE + (root + 4) * BLOCK];
    let cell = read_u16(leaf, 128 + KEY.len());
    let payload = read_u64(leaf, cell + 40) as usize;
    drop(store);
    device.borrow_mut().durable_bytes[RESERVE + payload * BLOCK + BLOCK] ^= 1;
    device.borrow_mut().crash();
    let mut store = bind(&device, UUID);
    block_on(store.open()).unwrap();
    let mut output = [0xd2; 4097];
    assert_eq!(
        block_on(store.get_into("lab", KEY, &mut output)),
        Err(E::Corrupt)
    );
    assert!(output.iter().all(|b| *b == 0xd2));
    drop(store);
    for corrupt_slots in [false, true] {
        {
            let mut d = device.borrow_mut();
            d.durable_bytes.copy_from_slice(&image);
            if corrupt_slots {
                d.durable_bytes[RESERVE + 68] ^= 1;
                d.durable_bytes[RESERVE + BLOCK + 68] ^= 1;
            } else {
                d.durable_bytes[RESERVE + catalog * BLOCK + 128] ^= 1;
            }
            d.crash();
            d.reset_trace();
        }
        let mut store = bind(&device, UUID);
        assert_eq!(block_on(store.open()), Err(E::Corrupt));
        assert_eq!(writes(&device), 0);
    }
}

#[test]
fn metadata_ownership_and_slot_generations_are_validated() {
    let (mut store, device) = seed();
    let image = device.borrow().durable_bytes.clone();
    let catalog = read_u64(&image, RESERVE + 48) as usize;
    let root = read_u64(&image, RESERVE + catalog * BLOCK + 136) as usize;
    device.borrow_mut().volatile_bytes[RESERVE + root * BLOCK + 128] ^= 1;
    assert_eq!(block_on(store.get("lab", KEY)), Err(E::Corrupt));
    assert_eq!(block_on(store.create_bucket("other")), Err(E::Closed));
    assert_eq!(writes(&device), 0);
    drop(store);
    for case in 0..3 {
        let mut corrupted = image.clone();
        if case == 0 {
            let old_catalog = read_u64(&corrupted, RESERVE + BLOCK + 48);
            let leaf = &mut corrupted[RESERVE + root * BLOCK..RESERVE + (root + 4) * BLOCK];
            let cell = read_u16(leaf, 128 + KEY.len());
            leaf[cell + 40..cell + 48].copy_from_slice(&old_catalog.to_le_bytes());
            reseal(leaf, 40);
        } else {
            let generation = if case == 1 { 2_u64 } else { 4 };
            corrupted[RESERVE + 40..RESERVE + 48].copy_from_slice(&generation.to_le_bytes());
            reseal(&mut corrupted[RESERVE..RESERVE + BLOCK], 68);
        }
        {
            let mut d = device.borrow_mut();
            d.durable_bytes.copy_from_slice(&corrupted);
            d.crash();
            d.reset_trace();
        }
        let mut store = bind(&device, UUID);
        assert_eq!(block_on(store.open()), Err(E::Corrupt));
        assert_eq!(writes(&device), 0);
    }
}

#[test]
fn canceled_operations_retain_owned_io_and_require_recovery() {
    // Probe every accepted request in a replacement, including both flushes and slot write.
    let trace = successful_update_trace();
    for cut in 1..=trace.len() {
        let (mut store, device) = seed();
        device.borrow_mut().auto_complete = false;
        let data = replacement();
        let mut future = Box::pin(store.put_with_metadata("lab", KEY, &data, 4, [4; 16]));
        assert!(poll(future.as_mut()).is_pending());
        while device.borrow().submissions < cut {
            device.borrow_mut().pump();
            assert!(poll(future.as_mut()).is_pending());
        }
        assert!(device.borrow().pending());
        drop(future);
        drop(data);
        // Accepted native work owns its data even after its client future disappears.
        assert!(device.borrow_mut().pump());
        assert_eq!(block_on(store.get("lab", KEY)), Err(E::Closed));
        assert_eq!(store.volume().state(), VolumeState::Fenced);
        block_on(store.volume_mut().close()).unwrap();
        assert!(!device.borrow().pending());
        drop(store);
        device.borrow_mut().auto_complete = true;
        device.borrow_mut().crash();
        let mut recovered = bind(&device, UUID);
        block_on(recovered.open()).unwrap();
        let bytes = block_on(recovered.get("lab", KEY)).unwrap();
        assert!(bytes == original() || bytes == replacement());
        if cut == trace.len() {
            assert_eq!(bytes, replacement());
        }
    }
    let (mut store, device) = seed();
    let before = device.borrow().submissions;
    let future = store.put("lab", KEY, b"not polled");
    drop(future);
    assert_eq!(device.borrow().submissions, before);
    assert_eq!(block_on(store.get("lab", KEY)).unwrap(), original());
}

#[test]
fn conservative_retirement_exhausts_then_reopen_reclaims_and_generation_never_wraps() {
    let (mut store, device) = initialized(64);
    let mut last = 0u8;
    loop {
        let candidate = last + 1;
        match block_on(store.put("lab", KEY, &[candidate; BLOCK])) {
            Ok(()) => last = candidate,
            Err(E::NoSpace) => break,
            result => panic!("unexpected {result:?}"),
        }
    }
    assert!(last > 0);
    let before = device.borrow().volatile_bytes.clone();
    assert_eq!(block_on(store.get("lab", KEY)).unwrap(), vec![last; BLOCK]);
    assert_eq!(device.borrow().volatile_bytes, before);
    let mut store = reopen(store, &device, true);
    block_on(store.put("lab", KEY, b"reclaimed")).unwrap();
    let image = device.borrow().durable_bytes.clone();
    drop(store);
    let active = if read_u64(&image, RESERVE + 40) > read_u64(&image, RESERVE + BLOCK + 40) {
        0
    } else {
        1
    };
    let capacity = ((image.len() - RESERVE) / BLOCK) as u64;
    let slot = format::slot_decode(
        &image[RESERVE + active * BLOCK..RESERVE + (active + 1) * BLOCK],
        &UUID,
        capacity,
    )
    .unwrap();
    // Both identical roots at MAX are legal, but no further mutation can wrap generation.
    let anchor = format::slot_encode(
        &UUID,
        capacity,
        &Slot {
            generation: u64::MAX,
            ..slot
        },
    )
    .unwrap();
    {
        let mut d = device.borrow_mut();
        for i in 0..2 {
            d.durable_bytes[RESERVE + i * BLOCK..RESERVE + (i + 1) * BLOCK]
                .copy_from_slice(&anchor);
        }
        d.crash();
        d.reset_trace();
    }
    let mut store = bind(&device, UUID);
    block_on(store.open()).unwrap();
    assert_eq!(block_on(store.get("lab", KEY)).unwrap(), b"reclaimed");
    assert_eq!(block_on(store.put("lab", KEY, b"wrap")), Err(E::Full));
    assert_eq!(writes(&device), 0);
}

#[test]
fn ownership_loss_observed_by_put_fences_the_binding() {
    let (mut store, device) = seed();
    device.borrow_mut().geometry.exclusively_owned = false;
    assert_eq!(block_on(store.put("lab", KEY, b"denied")), Err(E::Closed));
    assert_eq!(device.borrow().submissions, 0);
    assert_eq!(store.volume().state(), VolumeState::Fenced);

    // A valid-looking snapshot cannot restore a revoked handle's authority.
    device.borrow_mut().geometry.exclusively_owned = true;
    assert_eq!(block_on(store.put("lab", KEY, b"stale")), Err(E::Closed));
    assert_eq!(block_on(store.get("lab", KEY)), Err(E::Closed));
    assert_eq!(block_on(store.create_bucket("new")), Err(E::Closed));
    assert_eq!(device.borrow().submissions, 0);
    block_on(store.volume_mut().close()).unwrap();
    let mut fresh = reopen(store, &device, true);
    assert_eq!(block_on(fresh.get("lab", KEY)).unwrap(), original());
    block_on(fresh.put("lab", KEY, &replacement())).unwrap();
    assert_eq!(fresh.generation(), 4);
}

#[test]
fn ownership_loss_observed_by_get_protects_the_next_writers_commit() {
    let (mut old, device) = seed();
    assert_eq!(old.generation(), 3);
    device.borrow_mut().geometry.exclusively_owned = false;
    assert_eq!(block_on(old.get("lab", KEY)), Err(E::Closed));
    assert_eq!(device.borrow().submissions, 0);

    // Simulate a serial handoff. No pending request or overlapping writer I/O.
    device.borrow_mut().geometry.exclusively_owned = true;
    let mut next = bind(&device, UUID);
    block_on(next.open()).unwrap();
    block_on(next.put("lab", b"other", b"confirmed")).unwrap();
    assert_eq!(next.generation(), 4);
    block_on(next.volume_mut().close()).unwrap();
    let mut check = reopen(next, &device, false);
    assert_eq!(block_on(check.get("lab", b"other")).unwrap(), b"confirmed");
    block_on(check.volume_mut().close()).unwrap();
    drop(check);

    device.borrow_mut().reset_trace();
    let stale = block_on(old.put("lab", KEY, b"late"));
    let submitted = device.borrow().submissions;
    block_on(old.volume_mut().close()).unwrap();
    let mut recovered = reopen(old, &device, true);
    assert_eq!(recovered.generation(), 4);
    assert_eq!(
        block_on(recovered.get("lab", b"other")),
        Ok(b"confirmed".to_vec()),
        "acknowledged key disappeared after stale PUT {stale:?}, submissions={submitted}"
    );
    assert_eq!(block_on(recovered.get("lab", KEY)).unwrap(), original());
    assert_eq!(stale, Err(E::Closed));
    assert_eq!(submitted, 0);
}
