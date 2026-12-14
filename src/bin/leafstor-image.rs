// SPDX-License-Identifier: Apache-2.0
#[cfg(unix)]
fn main() {
    use leafstor::{
        executor::block_on,
        file::{FileBackend, Fixture},
        image::{Command, exit_code, run},
    };
    use std::{io::Write, rc::Rc};
    let args: Vec<_> = std::env::args().skip(1).collect();
    let setup = || -> Result<_, Box<dyn std::error::Error>> {
        if args.len() < 4 {
            return Err("Usage: leafstor-image IMAGE MANIFEST MEMBER_HEX OP [ARGS]".into());
        }
        let command = Command::parse(&args[3..])?;
        let fixture = Rc::new(Fixture::bind(
            &args[0],
            &args[1],
            &args[2],
            command.volume_hex(),
        )?);
        Ok((fixture, command))
    };
    let (fixture, command) = setup().unwrap_or_else(|error| {
        eprintln!("{error}");
        std::process::exit(2)
    });
    match block_on(run(
        FileBackend::new(fixture.clone()),
        fixture.identity,
        command,
    )) {
        Ok(output) => {
            if let Err(error) = std::io::stdout().lock().write_all(&output) {
                eprintln!("{error}");
                std::process::exit(1);
            }
        }
        Err(error) => {
            eprintln!("{error}");
            std::process::exit(exit_code(error.as_ref()));
        }
    }
}
#[cfg(not(unix))]
fn main() {
    eprintln!("The image harness requires Unix; the core and simulator are portable.");
    std::process::exit(2);
}
