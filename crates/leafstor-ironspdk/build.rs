// SPDX-License-Identifier: Apache-2.0
use std::{collections::HashSet, env, path::PathBuf, process::Command};

fn output(program: &str, arguments: &[&str]) -> String {
    let result = Command::new(program)
        .args(arguments)
        .output()
        .expect(program);
    assert!(
        result.status.success(),
        "{program}: {}",
        String::from_utf8_lossy(&result.stderr)
    );
    String::from_utf8(result.stdout).expect("UTF-8 build output")
}

fn main() {
    assert_eq!(
        env::var("CARGO_CFG_TARGET_OS").as_deref(),
        Ok("linux"),
        "SPDK backend requires Linux"
    );
    let spdk = PathBuf::from(env::var("SPDK").expect("Set SPDK to the pinned SPDK source build"));
    let pin_file = PathBuf::from(env::var("CARGO_MANIFEST_DIR").unwrap())
        .join("../../config/spdk-version.env");
    let pins = std::fs::read_to_string(&pin_file).unwrap();
    let expected = pins
        .lines()
        .find_map(|line| line.strip_prefix("SPDK_COMMIT="))
        .unwrap();
    let commit = output("git", &["-C", spdk.to_str().unwrap(), "rev-parse", "HEAD"]);
    assert_eq!(
        commit.trim(),
        expected,
        "SPDK checkout does not match config/spdk-version.env"
    );
    cc::Build::new()
        .file("c/bridge.c")
        .flag("-isystem")
        .flag(spdk.join("include").to_str().unwrap())
        .include(&spdk)
        .flag("-std=gnu11")
        .warnings(true)
        .compile("leafstor_spdk_bridge");

    // ironspdk-sys compiles its private shim but delegates linking to consumers.
    // Select only the AIO application dependencies, rather than every installed
    // SPDK module (which would also enable unrelated device probes).
    let shim = env::var("DEP_IRONSPDK_SYS_METADATA").expect("ironspdk-sys shim directory");
    println!("cargo:rustc-link-search=native={shim}");
    println!("cargo:rustc-link-lib=static:+whole-archive=ironspdkshim");
    let packages = [
        "--libs",
        "spdk_event",
        "spdk_event_bdev",
        "spdk_event_accel",
        "spdk_event_sock",
        "spdk_event_iobuf",
        "spdk_event_keyring",
        "spdk_sock_posix",
        "spdk_bdev_aio",
        "spdk_env_dpdk",
    ];
    let mut linked = HashSet::new();
    for token in output("pkg-config", &packages).split_whitespace() {
        if let Some(path) = token.strip_prefix("-L") {
            println!("cargo:rustc-link-search=native={path}");
        } else if let Some(lib) = token.strip_prefix("-l") {
            if linked.insert(lib.to_string()) {
                println!("cargo:rustc-link-lib=static:+whole-archive={lib}");
            }
        } else {
            println!("cargo:rustc-link-arg={token}");
        }
    }
    for token in output("pkg-config", &["--libs", "--static", "spdk_syslibs"]).split_whitespace() {
        if let Some(path) = token.strip_prefix("-L") {
            println!("cargo:rustc-link-search=native={path}");
        } else if let Some(lib) = token.strip_prefix("-l") {
            println!("cargo:rustc-link-lib={lib}");
        } else {
            println!("cargo:rustc-link-arg={token}");
        }
    }
    println!("cargo:rerun-if-changed=c/bridge.c");
    println!("cargo:rerun-if-changed={}", pin_file.display());
    println!("cargo:rerun-if-env-changed=SPDK");
    println!("cargo:rerun-if-env-changed=PKG_CONFIG_PATH");
}
