// SPDX-License-Identifier: Apache-2.0
use leafstor::{
    block::{
        BLOCK_BYTES, Backend, BlockError, Geometry, MEMBER_RESERVE_BYTES, Volume, VolumeState,
    },
    executor::block_on,
    sim::{Fault, Operation, SimBackend, SimDevice},
};
use std::{
    cell::RefCell,
    future::Future,
    pin::Pin,
    rc::Rc,
    task::{Context, Poll, Waker},
};

const RESERVE: usize = MEMBER_RESERVE_BYTES as usize;
const BLOCK: usize = BLOCK_BYTES as usize;

fn fixture() -> (Volume<SimBackend>, Rc<RefCell<SimDevice>>) {
    let backend = SimBackend::new(RESERVE + 32 * BLOCK);
    backend.device.borrow_mut().geometry.max_transfer_bytes = 8192;
    let device = backend.device.clone();
    (Volume::open(backend, [1; 16]).unwrap(), device)
}

fn poll_once<F: Future>(future: Pin<&mut F>) -> Poll<F::Output> {
    future.poll(&mut Context::from_waker(Waker::noop()))
}

#[test]
fn first_last_block_mapping_preserves_member_reserve() {
    let (mut volume, device) = fixture();
    let pattern: Vec<u8> = (0..BLOCK).map(|i| (i % 251) as u8).collect();
    block_on(volume.write(0, 1, &pattern)).unwrap();
    block_on(volume.write(31, 1, &pattern)).unwrap();
    block_on(volume.flush()).unwrap();
    let device = device.borrow();
    assert_eq!(volume.capacity_blocks(), 32);
    assert_eq!(device.trace[0].offset, 4_194_304);
    assert_eq!(device.trace[1].offset, 4_321_280);
    assert_eq!(&device.durable_bytes[RESERVE..RESERVE + BLOCK], pattern);
    assert_eq!(&device.durable_bytes[RESERVE + 31 * BLOCK..], pattern);
    assert!(device.durable_bytes[..RESERVE].iter().all(|b| *b == 0xa5));
}

#[test]
fn invalid_ranges_and_lengths_do_not_submit() {
    let (mut volume, device) = fixture();
    let mut buffer = vec![0; BLOCK];
    assert_eq!(
        block_on(volume.read(0, 0, &mut buffer)),
        Err(BlockError::Argument)
    );
    assert_eq!(
        block_on(volume.read(32, 1, &mut buffer)),
        Err(BlockError::Range)
    );
    assert_eq!(
        block_on(volume.read(31, 2, &mut buffer)),
        Err(BlockError::Range)
    );
    assert_eq!(
        block_on(volume.read(u64::MAX, 1, &mut buffer)),
        Err(BlockError::Range)
    );
    assert_eq!(
        block_on(volume.read(0, u64::MAX, &mut buffer)),
        Err(BlockError::Range)
    );
    assert_eq!(
        block_on(volume.write(0, 2, &buffer)),
        Err(BlockError::Argument)
    );
    assert_eq!(device.borrow().submissions, 0);
    assert!(volume.is_open());
}

#[test]
fn binding_geometry_and_flush_are_validated_without_io() {
    let backend = SimBackend::new(RESERVE + 32 * BLOCK);
    let original = backend.geometry();
    assert!(matches!(
        Volume::open(backend.clone(), [2; 16]),
        Err(BlockError::Identity)
    ));
    let cases = [
        (
            Geometry {
                exclusively_owned: false,
                ..original
            },
            BlockError::Busy,
        ),
        (
            Geometry {
                supports_flush: false,
                ..original
            },
            BlockError::Unsupported,
        ),
        (
            Geometry {
                physical_sector_bytes: 8192,
                ..original
            },
            BlockError::Unsupported,
        ),
        (
            Geometry {
                logical_sector_bytes: 768,
                ..original
            },
            BlockError::Unsupported,
        ),
        (
            Geometry {
                buffer_alignment: 3,
                ..original
            },
            BlockError::Unsupported,
        ),
        (
            Geometry {
                max_transfer_bytes: 4095,
                ..original
            },
            BlockError::Unsupported,
        ),
        (
            Geometry {
                member_bytes: MEMBER_RESERVE_BYTES + 7 * BLOCK_BYTES,
                ..original
            },
            BlockError::Range,
        ),
    ];
    for (geometry, expected) in cases {
        backend.device.borrow_mut().geometry = geometry;
        assert!(matches!(Volume::open(backend.clone(), [1; 16]), Err(e) if e == expected));
    }
    assert_eq!(backend.device.borrow().submissions, 0);
}

#[test]
fn capacity_rounds_down_to_complete_pages() {
    let backend = SimBackend::new(RESERVE + 31 * BLOCK + 511);
    let mut volume = Volume::open(backend, [1; 16]).unwrap();
    assert_eq!(volume.capacity_blocks(), 28);
    assert_eq!(
        block_on(volume.write(28, 1, &vec![0; BLOCK])),
        Err(BlockError::Range)
    );
}

#[test]
fn member_arithmetic_near_u64_limit_does_not_wrap() {
    struct SparseBackend;
    impl Backend for SparseBackend {
        fn geometry(&self) -> Geometry {
            Geometry {
                member_bytes: u64::MAX,
                identity: [1; 16],
                supports_flush: true,
                exclusively_owned: true,
                ..Geometry::default()
            }
        }
        async fn read(&mut self, offset: u64, buf: &mut [u8]) -> Result<usize, BlockError> {
            assert!(offset.checked_add(buf.len() as u64).is_some());
            Ok(buf.len())
        }
        async fn write(&mut self, offset: u64, buf: &[u8]) -> Result<usize, BlockError> {
            assert!(offset.checked_add(buf.len() as u64).is_some());
            Ok(buf.len())
        }
        async fn flush(&mut self, _: u64, _: u64) -> Result<(), BlockError> {
            Ok(())
        }
    }
    let mut volume = Volume::open(SparseBackend, [1; 16]).unwrap();
    let last = volume.capacity_blocks() - 1;
    block_on(volume.write(last, 1, &vec![1; BLOCK])).unwrap();
    assert_eq!(
        block_on(volume.write(last, 2, &vec![1; 2 * BLOCK])),
        Err(BlockError::Range)
    );
}

#[test]
fn split_requests_are_sequential_and_deferred() {
    let (mut volume, device) = fixture();
    device.borrow_mut().auto_complete = false;
    let payload = vec![0x31; 5 * BLOCK];
    let mut write = Box::pin(volume.write(2, 5, &payload));
    assert!(poll_once(write.as_mut()).is_pending());
    assert_eq!(device.borrow().submissions, 1);
    assert_eq!(device.borrow().completions, 0);
    assert!(device.borrow_mut().pump());
    assert!(poll_once(write.as_mut()).is_pending());
    assert_eq!(device.borrow().submissions, 2);
    assert!(device.borrow_mut().pump());
    assert!(poll_once(write.as_mut()).is_pending());
    assert!(device.borrow_mut().pump());
    assert_eq!(poll_once(write.as_mut()), Poll::Ready(Ok(())));
    drop(write);
    let device = device.borrow();
    let observed: Vec<_> = device.trace.iter().map(|t| (t.offset, t.length)).collect();
    assert_eq!(
        observed,
        [(4_202_496, 8192), (4_210_688, 8192), (4_218_880, 4096)]
    );
    assert_eq!(device.completions, 3);
    assert_eq!(
        &device.volatile_bytes[RESERVE + 2 * BLOCK..RESERVE + 7 * BLOCK],
        payload
    );
}

#[test]
fn short_write_fences_and_does_not_submit_remaining_chunk() {
    let (mut volume, device) = fixture();
    device.borrow_mut().fault_at(2, Fault::Short(512));
    assert_eq!(
        block_on(volume.write(0, 5, &vec![0x62; 5 * BLOCK])),
        Err(BlockError::Io)
    );
    assert_eq!(volume.state(), VolumeState::Fenced);
    assert_eq!(block_on(volume.flush()), Err(BlockError::Fenced));
    let device = device.borrow();
    assert_eq!(device.submissions, 2);
    assert!(
        device.volatile_bytes[RESERVE..RESERVE + 8704]
            .iter()
            .all(|b| *b == 0x62)
    );
    assert!(
        device.volatile_bytes[RESERVE + 8704..]
            .iter()
            .all(|b| *b == 0)
    );
}

#[test]
fn short_read_reports_error_instead_of_success() {
    let (mut volume, device) = fixture();
    device.borrow_mut().volatile_bytes[RESERVE..RESERVE + BLOCK].fill(0x36);
    device.borrow_mut().fault_at(1, Fault::Short(513));
    let mut buffer = vec![0x7c; BLOCK];
    assert_eq!(
        block_on(volume.read(0, 1, &mut buffer)),
        Err(BlockError::Io)
    );
    assert!(buffer[..513].iter().all(|b| *b == 0x36));
    assert!(buffer[513..].iter().all(|b| *b == 0x7c));
    assert!(!volume.is_open());
}

#[test]
fn initial_rejection_issues_no_device_completion() {
    let (mut volume, device) = fixture();
    device
        .borrow_mut()
        .fault_at(1, Fault::Reject(BlockError::Io));
    assert_eq!(
        block_on(volume.write(0, 1, &vec![0x72; BLOCK])),
        Err(BlockError::Io)
    );
    assert_eq!(device.borrow().completions, 0);
    assert!(!device.borrow_mut().pump());
    assert!(
        device.borrow().volatile_bytes[RESERVE..]
            .iter()
            .all(|b| *b == 0)
    );
}

#[test]
fn no_memory_rejection_is_retryable_only_before_any_chunk() {
    let (mut volume, device) = fixture();
    device
        .borrow_mut()
        .fault_at(1, Fault::Reject(BlockError::NoMemory));
    assert_eq!(
        block_on(volume.write(0, 1, &vec![1; BLOCK])),
        Err(BlockError::NoMemory)
    );
    assert!(volume.is_open());
    device.borrow_mut().clear_fault();
    block_on(volume.write(0, 1, &vec![2; BLOCK])).unwrap();
    device
        .borrow_mut()
        .fault_at(4, Fault::Reject(BlockError::NoMemory));
    assert_eq!(
        block_on(volume.write(0, 5, &vec![3; 5 * BLOCK])),
        Err(BlockError::Io)
    );
    assert!(!volume.is_open());
    assert_eq!(device.borrow().completions, 2);
}

#[test]
fn successful_flush_survives_crash() {
    let (mut volume, device) = fixture();
    let expected = vec![0x99; 2 * BLOCK];
    block_on(volume.write(4, 2, &expected)).unwrap();
    assert!(
        device.borrow().durable_bytes[RESERVE + 4 * BLOCK..RESERVE + 6 * BLOCK]
            .iter()
            .all(|b| *b == 0)
    );
    block_on(volume.flush()).unwrap();
    block_on(volume.close()).unwrap();
    device.borrow_mut().crash();
    let mut reopened = Volume::open(SimBackend::from_device(device), [1; 16]).unwrap();
    let mut read = vec![0; 2 * BLOCK];
    block_on(reopened.read(4, 2, &mut read)).unwrap();
    assert_eq!(read, expected);
}

#[test]
fn completed_unflushed_write_is_not_durable() {
    let (mut volume, device) = fixture();
    block_on(volume.write(0, 1, &vec![0xf3; BLOCK])).unwrap();
    block_on(volume.close()).unwrap();
    assert_eq!(
        device
            .borrow()
            .trace
            .iter()
            .filter(|t| t.operation == Operation::Flush)
            .count(),
        0
    );
    device.borrow_mut().crash();
    assert!(
        device.borrow().volatile_bytes[RESERVE..]
            .iter()
            .all(|b| *b == 0)
    );
}

#[test]
fn failed_flush_can_persist_a_prefix_and_fences() {
    let (mut volume, device) = fixture();
    block_on(volume.write(0, 2, &vec![0x9b; 2 * BLOCK])).unwrap();
    device
        .borrow_mut()
        .fault_at(2, Fault::FlushPrefix(RESERVE + BLOCK + 17));
    assert_eq!(block_on(volume.flush()), Err(BlockError::Durability));
    assert_eq!(
        block_on(volume.write(2, 1, &vec![0; BLOCK])),
        Err(BlockError::Fenced)
    );
    device.borrow_mut().crash();
    assert!(
        device.borrow().volatile_bytes[RESERVE..RESERVE + 4113]
            .iter()
            .all(|b| *b == 0x9b)
    );
    assert!(
        device.borrow().volatile_bytes[RESERVE + 4113..]
            .iter()
            .all(|b| *b == 0)
    );
}

#[test]
fn removal_during_io_does_not_report_success_or_split_again() {
    let (mut volume, device) = fixture();
    device.borrow_mut().auto_complete = false;
    let payload = vec![5; 3 * BLOCK];
    let mut future = Box::pin(volume.write(0, 3, &payload));
    assert!(poll_once(future.as_mut()).is_pending());
    device.borrow_mut().healthy = false;
    assert!(device.borrow_mut().pump());
    assert_eq!(
        poll_once(future.as_mut()),
        Poll::Ready(Err(BlockError::Fenced))
    );
    drop(future);
    assert_eq!(device.borrow().submissions, 1);
    block_on(volume.close()).unwrap();
}

#[test]
fn cancel_after_submission_retains_owned_io_and_close_drains() {
    let (mut volume, device) = fixture();
    device.borrow_mut().auto_complete = false;
    let payload = vec![0xab; BLOCK];
    let mut future = Box::pin(volume.write(0, 1, &payload));
    assert!(poll_once(future.as_mut()).is_pending());
    drop(future);
    drop(payload);
    assert_eq!(volume.state(), VolumeState::Fenced);
    assert!(device.borrow().pending());
    assert_eq!(block_on(volume.flush()), Err(BlockError::Fenced));
    block_on(volume.close()).unwrap();
    assert!(!device.borrow().pending());
    assert_eq!(device.borrow().completions, 1);
    assert!(
        device.borrow().volatile_bytes[RESERVE..RESERVE + BLOCK]
            .iter()
            .all(|b| *b == 0xab)
    );
    assert_eq!(volume.state(), VolumeState::Closed);
}

#[test]
fn cancellation_before_poll_has_not_submitted() {
    let (mut volume, device) = fixture();
    let payload = vec![0x99; BLOCK];
    drop(volume.write(0, 1, &payload));
    assert_eq!(device.borrow().submissions, 0);
    assert!(volume.is_open());
}

#[test]
fn lost_exclusive_claim_fences_even_after_the_flag_recovers() {
    let (mut volume, device) = fixture();
    device.borrow_mut().geometry.exclusively_owned = false;
    assert_eq!(
        block_on(volume.write(0, 1, &[0x51; BLOCK])),
        Err(BlockError::Fenced)
    );
    device.borrow_mut().geometry.exclusively_owned = true;
    assert_eq!(block_on(volume.flush()), Err(BlockError::Fenced));
    assert_eq!(volume.state(), VolumeState::Fenced);
    assert_eq!(device.borrow().submissions, 0);
}

#[test]
fn changed_identity_and_closed_volume_reject_without_io() {
    let (mut volume, device) = fixture();
    device.borrow_mut().geometry.identity[0] ^= 1;
    assert_eq!(block_on(volume.flush()), Err(BlockError::Fenced));
    assert_eq!(device.borrow().submissions, 0);
    block_on(volume.close()).unwrap();
    assert_eq!(
        block_on(volume.write(0, 1, &vec![0; BLOCK])),
        Err(BlockError::Closed)
    );
    assert_eq!(
        block_on(volume.read(0, 1, &mut vec![0; BLOCK])),
        Err(BlockError::Closed)
    );
    assert_eq!(block_on(volume.flush()), Err(BlockError::Closed));
}

#[test]
fn consecutive_operations_wait_for_their_own_completion() {
    let (mut volume, device) = fixture();
    block_on(volume.write(0, 1, &vec![7; BLOCK])).unwrap();
    device.borrow_mut().auto_complete = false;
    let payload = vec![8; BLOCK];
    let mut future = Box::pin(volume.write(1, 1, &payload));
    assert!(poll_once(future.as_mut()).is_pending());
    assert!(poll_once(future.as_mut()).is_pending());
    assert_eq!(device.borrow().completions, 1);
    device.borrow_mut().pump();
    assert_eq!(poll_once(future.as_mut()), Poll::Ready(Ok(())));
    assert_eq!(device.borrow().completions, 2);
}

#[test]
fn unaligned_rust_slice_is_safe_through_backend_owned_buffers() {
    let (mut volume, _) = fixture();
    let source = vec![0x4f; BLOCK + 1];
    block_on(volume.write(0, 1, &source[1..])).unwrap();
    let mut output = vec![0; BLOCK + 1];
    block_on(volume.read(0, 1, &mut output[1..])).unwrap();
    assert_eq!(&output[1..], &source[1..]);
}
