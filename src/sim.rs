// SPDX-License-Identifier: Apache-2.0
//! Deterministic volatile/durable member with independently owned requests.

use crate::block::{Backend, BlockError, Geometry, MEMBER_RESERVE_BYTES};
use std::{
    cell::RefCell,
    future::Future,
    pin::Pin,
    rc::Rc,
    task::{Context, Poll, Waker},
};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Operation {
    Read,
    Write,
    Flush,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Trace {
    pub operation: Operation,
    pub offset: u64,
    pub length: u64,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum Fault {
    #[default]
    None,
    Reject(BlockError),
    Io,
    Short(usize),
    FlushPrefix(usize),
}

#[derive(Default)]
struct Completion {
    result: Option<Result<Vec<u8>, BlockError>>,
    waker: Option<Waker>,
}

struct Request {
    trace: Trace,
    data: Vec<u8>,
    fault: Fault,
    completion: Rc<RefCell<Completion>>,
}

pub struct SimDevice {
    pub geometry: Geometry,
    pub volatile_bytes: Vec<u8>,
    pub durable_bytes: Vec<u8>,
    pub trace: Vec<Trace>,
    pub submissions: usize,
    pub completions: usize,
    pub healthy: bool,
    pub auto_complete: bool,
    fault_submission: usize,
    fault: Fault,
    pending: Option<Request>,
}

impl SimDevice {
    pub fn new(member_bytes: usize) -> Self {
        let mut bytes = vec![0; member_bytes];
        let reserve = member_bytes.min(MEMBER_RESERVE_BYTES as usize);
        bytes[..reserve].fill(0xa5);
        Self {
            geometry: Geometry {
                member_bytes: member_bytes as u64,
                identity: [1; 16],
                supports_flush: true,
                exclusively_owned: true,
                ..Geometry::default()
            },
            volatile_bytes: bytes.clone(),
            durable_bytes: bytes,
            trace: Vec::new(),
            submissions: 0,
            completions: 0,
            healthy: true,
            auto_complete: true,
            fault_submission: 0,
            fault: Fault::None,
            pending: None,
        }
    }

    pub fn fault_at(&mut self, submission: usize, fault: Fault) {
        self.fault_submission = submission;
        self.fault = fault;
    }
    pub fn clear_fault(&mut self) {
        self.fault_submission = 0;
        self.fault = Fault::None;
    }
    pub fn reset_trace(&mut self) {
        self.trace.clear();
        self.submissions = 0;
        self.completions = 0;
        self.clear_fault();
    }
    pub fn pending(&self) -> bool {
        self.pending.is_some()
    }

    fn submit(
        &mut self,
        trace: Trace,
        data: Vec<u8>,
    ) -> Result<Rc<RefCell<Completion>>, BlockError> {
        if self.pending.is_some() {
            return Err(BlockError::Busy);
        }
        if !self.healthy {
            return Err(BlockError::Io);
        }
        if trace.length == 0
            || trace.offset > self.volatile_bytes.len() as u64
            || trace.length > self.volatile_bytes.len() as u64 - trace.offset
        {
            return Err(BlockError::Argument);
        }
        self.submissions += 1;
        self.trace.push(trace);
        let fault = if self.submissions == self.fault_submission {
            self.fault
        } else {
            Fault::None
        };
        if let Fault::Reject(error) = fault {
            return Err(error);
        }
        let completion = Rc::new(RefCell::new(Completion::default()));
        self.pending = Some(Request {
            trace,
            data,
            fault,
            completion: completion.clone(),
        });
        Ok(completion)
    }

    /// Complete one device command. No caller memory is borrowed by a request.
    pub fn pump(&mut self) -> bool {
        let Some(request) = self.pending.take() else {
            return false;
        };
        let start = request.trace.offset as usize;
        let length = request.trace.length as usize;
        let result = if request.fault == Fault::Io {
            Err(BlockError::Io)
        } else if request.trace.operation == Operation::Flush {
            let (length, result) = match request.fault {
                Fault::FlushPrefix(bytes) => {
                    (bytes.min(self.durable_bytes.len()), Err(BlockError::Io))
                }
                _ => (self.durable_bytes.len(), Ok(Vec::new())),
            };
            self.durable_bytes[..length].copy_from_slice(&self.volatile_bytes[..length]);
            result
        } else {
            let transfer = if let Fault::Short(bytes) = request.fault {
                bytes.min(length - 1)
            } else {
                length
            };
            match request.trace.operation {
                Operation::Read => Ok(self.volatile_bytes[start..start + transfer].to_vec()),
                Operation::Write => {
                    self.volatile_bytes[start..start + transfer]
                        .copy_from_slice(&request.data[..transfer]);
                    // Returning the owned buffer also conveys a short transfer.
                    let mut data = request.data;
                    data.truncate(transfer);
                    Ok(data)
                }
                Operation::Flush => unreachable!(),
            }
        };
        self.completions += 1;
        let mut completion = request.completion.borrow_mut();
        completion.result = Some(result);
        if let Some(waker) = completion.waker.take() {
            waker.wake();
        }
        true
    }

    /// Discard process state while leaving the device's volatile cache intact.
    pub fn restart(&mut self) {
        if let Some(request) = self.pending.take() {
            let mut completion = request.completion.borrow_mut();
            completion.result = Some(Err(BlockError::Io));
            if let Some(waker) = completion.waker.take() {
                waker.wake();
            }
        }
    }

    /// Simulated power loss; discard the associated store/volume before rebinding.
    pub fn crash(&mut self) {
        self.restart();
        self.volatile_bytes.copy_from_slice(&self.durable_bytes);
    }
}

#[derive(Clone)]
pub struct SimBackend {
    pub device: Rc<RefCell<SimDevice>>,
}

impl SimBackend {
    pub fn new(member_bytes: usize) -> Self {
        Self {
            device: Rc::new(RefCell::new(SimDevice::new(member_bytes))),
        }
    }
    pub fn from_device(device: Rc<RefCell<SimDevice>>) -> Self {
        Self { device }
    }

    async fn request(
        &mut self,
        operation: Operation,
        offset: u64,
        length: u64,
        data: Vec<u8>,
    ) -> Result<Vec<u8>, BlockError> {
        let completion = self.device.borrow_mut().submit(
            Trace {
                operation,
                offset,
                length,
            },
            data,
        )?;
        SimWait {
            device: self.device.clone(),
            completion,
            yielded: false,
        }
        .await
    }
}

struct SimWait {
    device: Rc<RefCell<SimDevice>>,
    completion: Rc<RefCell<Completion>>,
    yielded: bool,
}

impl Future for SimWait {
    type Output = Result<Vec<u8>, BlockError>;
    fn poll(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<Self::Output> {
        if !self.yielded {
            self.yielded = true;
            self.completion.borrow_mut().waker = Some(cx.waker().clone());
            cx.waker().wake_by_ref();
            return Poll::Pending;
        }
        if self.device.borrow().auto_complete {
            self.device.borrow_mut().pump();
        }
        let mut completion = self.completion.borrow_mut();
        match completion.result.take() {
            Some(result) => Poll::Ready(result),
            None => {
                completion.waker = Some(cx.waker().clone());
                Poll::Pending
            }
        }
    }
}

impl Backend for SimBackend {
    fn geometry(&self) -> Geometry {
        self.device.borrow().geometry
    }
    fn is_healthy(&self) -> bool {
        self.device.borrow().healthy
    }
    async fn read(&mut self, member_offset: u64, buf: &mut [u8]) -> Result<usize, BlockError> {
        let bytes = self
            .request(Operation::Read, member_offset, buf.len() as u64, Vec::new())
            .await?;
        buf[..bytes.len()].copy_from_slice(&bytes);
        Ok(bytes.len())
    }
    async fn write(&mut self, member_offset: u64, buf: &[u8]) -> Result<usize, BlockError> {
        self.request(
            Operation::Write,
            member_offset,
            buf.len() as u64,
            buf.to_vec(),
        )
        .await
        .map(|data| data.len())
    }
    async fn flush(&mut self, member_offset: u64, length: u64) -> Result<(), BlockError> {
        self.request(Operation::Flush, member_offset, length, Vec::new())
            .await
            .map(|_| ())
    }
    async fn drain(&mut self) -> Result<(), BlockError> {
        self.device.borrow_mut().pump();
        Ok(())
    }
}
