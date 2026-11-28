//! Builds the C core (`csrc/aura.c`) into a static library with the `cc` crate, so `CC`, `CFLAGS`,
//! `AR`, `TARGET` and their per-target variants (`CC_<target>`, `CFLAGS_<target>`, ...) are honoured
//! and cross-compilation uses the target's compiler.
//!
//! On x86-64 the core is compiled with `-mavx2 -mbmi2 -mpopcnt -mpclmul` (AVX2, Haswell or newer). On
//! aarch64 (Apple Silicon, Linux arm64) it uses NEON, which every aarch64 CPU has, and the CRC32 and PMULL
//! instructions: always on Apple targets, on Linux when the CPU reports them at run time (or always, with
//! for example `CFLAGS=-march=armv8.2-a+crypto`). Set `AURA_NO_SIMD=1` to build the portable scalar code
//! paths instead, for example for older x86-64 CPUs. Files written by any of these builds are byte-identical.

use std::env;

fn main() {
    println!("cargo:rerun-if-changed=csrc/aura.h");
    println!("cargo:rerun-if-changed=csrc/aura.c");
    println!("cargo:rerun-if-env-changed=AURA_NO_SIMD");

    let arch = env::var("CARGO_CFG_TARGET_ARCH").unwrap_or_default();
    if arch != "x86_64" && arch != "aarch64" {
        panic!(
            "aura: unsupported target architecture '{arch}'; the C core is built and tested only on \
             x86_64 and aarch64"
        );
    }
    let no_simd = matches!(
        env::var("AURA_NO_SIMD").as_deref(),
        Ok(v) if !v.is_empty() && v != "0"
    );

    let mut build = cc::Build::new();
    build
        .file("csrc/aura.c")
        .include("csrc")
        .std("c11")
        .opt_level(3)
        .warnings(true)
        .extra_warnings(true);

    if no_simd {
        build.define("AURA_NO_SIMD", None);
    } else if arch == "x86_64" {
        if build.get_compiler().is_like_msvc() {
            build.flag("/arch:AVX2");
        } else {
            for flag in ["-mavx2", "-mbmi2", "-mpopcnt", "-mpclmul"] {
                build.flag(flag);
            }
        }
    }
    build.compile("aura_core");

    let family = env::var("CARGO_CFG_TARGET_FAMILY").unwrap_or_default();
    if family.split(',').any(|f| f == "unix") {
        println!("cargo:rustc-link-lib=pthread");
        println!("cargo:rustc-link-lib=m");
    }
}
