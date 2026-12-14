// SPDX-License-Identifier: Apache-2.0
#![allow(async_fn_in_trait)]
pub mod allocator;
pub mod block;
pub mod executor;
#[cfg(unix)]
pub mod file;
pub mod format;
#[cfg(unix)]
pub mod image;
pub mod object;
pub mod sim;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ObjectError {
    Invalid,
    Busy,
    Closed,
    NotEmpty,
    NotFound,
    Exists,
    TooLarge,
    Length,
    Full,
    NoSpace,
    NoMemory,
    Corrupt,
    Identity,
    Unsupported,
    Io,
    Unknown,
    ReadOnly,
}
impl std::fmt::Display for ObjectError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "{self:?}")
    }
}
impl std::error::Error for ObjectError {}
