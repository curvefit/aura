//! Builds the C core (the unity file `csrc/aura.c`, which includes the modules under `csrc/core/`)
//! into a static library with the `cc` crate, so `CC`, `CFLAGS`, `AR`, `TARGET` and their per-target
//! variants (`CC_<target>`, `CFLAGS_<target>`, ...) are honoured and cross-compilation uses the
//! target's compiler.
//!
//! No instruction-set flags: one build holds every variant of its CPU family (x86-64: scalar, AVX2,
//! AVX-512; aarch64: scalar, NEON with CRC32 and PMULL where the CPU has them) and picks the best one at
//! run time, or the one the `AURA_ISA` environment variable names. Every variant writes and reads the
//! same bytes.

use std::env;

fn main() {
    println!("cargo:rerun-if-changed=csrc/aura.h");
    println!("cargo:rerun-if-changed=csrc/aura.c");
    println!("cargo:rerun-if-changed=csrc/core"); // the modules the unity file csrc/aura.c includes

    let arch = env::var("CARGO_CFG_TARGET_ARCH").unwrap_or_default();
    if arch != "x86_64" && arch != "aarch64" {
        panic!(
            "aura: unsupported target architecture '{arch}'; the C core is built and tested only on \
             x86_64 and aarch64"
        );
    }

    cc::Build::new()
        .file("csrc/aura.c")
        .include("csrc")
        .std("c11")
        .opt_level(3)
        .warnings(true)
        .extra_warnings(true)
        .compile("aura_core");

    let family = env::var("CARGO_CFG_TARGET_FAMILY").unwrap_or_default();
    if family.split(',').any(|f| f == "unix") {
        println!("cargo:rustc-link-lib=pthread");
        println!("cargo:rustc-link-lib=m");
    }
}
