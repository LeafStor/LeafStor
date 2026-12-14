// SPDX-License-Identifier: Apache-2.0
use leafstor::{file::Fixture, image::Command};
use std::{
    io::Write,
    os::fd::{FromRawFd, OwnedFd},
};

unsafe extern "C" {
    fn dup(fd: i32) -> i32;
    fn dup2(old: i32, new: i32) -> i32;
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.len() < 4 {
        eprintln!("Usage: leafstor-spdk-image IMAGE MANIFEST MEMBER_HEX COMMAND [ARGS]");
        std::process::exit(2);
    }
    let command = Command::parse(&args[3..]).unwrap_or_else(|error| {
        eprintln!("{error}");
        std::process::exit(2)
    });
    let fixture =
        Fixture::bind(&args[0], &args[1], &args[2], command.volume_hex()).unwrap_or_else(|error| {
            eprintln!("{error}");
            std::process::exit(2)
        });
    // Framework messages must not contaminate the verified GET payload. Keep
    // stdout private until the reactor has exited; writes cannot block its loop.
    let saved = unsafe { dup(1) };
    if saved < 0 {
        eprintln!("Cannot retain stdout");
        std::process::exit(1);
    }
    let saved = unsafe { OwnedFd::from_raw_fd(saved) };
    if unsafe { dup2(2, 1) } < 0 {
        eprintln!("Cannot isolate stdout");
        std::process::exit(1);
    }
    let result = leafstor_ironspdk::run(fixture, command);
    // Keep descriptor 1 redirected: C stdio may still contain buffered
    // framework output. Only verified bytes go to the saved output descriptor.
    let mut output = std::fs::File::from(saved);
    match result {
        Ok(bytes) => {
            if let Err(error) = output.write_all(&bytes) {
                eprintln!("{error}");
                std::process::exit(1);
            }
        }
        Err(error) => {
            eprintln!("{error}");
            std::process::exit(leafstor::image::exit_code(error.as_ref()));
        }
    }
}
