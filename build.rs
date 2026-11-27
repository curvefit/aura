use std::env;
use std::path::PathBuf;
use std::process::Command;

fn main() {
    println!("cargo:rerun-if-changed=csrc/aura.h");
    println!("cargo:rerun-if-changed=csrc/aura.c");

    let out_dir = PathBuf::from(env::var("OUT_DIR").expect("OUT_DIR"));
    let obj_path = out_dir.join("aura.o");
    let lib_path = out_dir.join("libaura_core.a");

    let cc = env::var("CC").unwrap_or_else(|_| "cc".to_string());
    let target_arch = env::var("CARGO_CFG_TARGET_ARCH").unwrap_or_default();

    let mut cmd = Command::new(&cc);
    cmd.arg("-O3")
        .arg("-std=c11")
        .arg("-fPIC")
        .arg("-Wall")
        .arg("-Wextra")
        .arg("-Icsrc");

    if target_arch == "x86_64" {
        cmd.arg("-mavx2")
            .arg("-mbmi2")
            .arg("-mpopcnt")
            .arg("-mpclmul");
    }

    let status = cmd
        .arg("-c")
        .arg("csrc/aura.c")
        .arg("-o")
        .arg(&obj_path)
        .status()
        .expect("failed to invoke C compiler");
    assert!(status.success(), "csrc/aura.c compilation failed");

    let ar = env::var("AR").unwrap_or_else(|_| "ar".to_string());
    let ar_status = Command::new(&ar)
        .arg("rcs")
        .arg(&lib_path)
        .arg(&obj_path)
        .status()
        .expect("failed to invoke ar");
    assert!(ar_status.success(), "archiving libaura_core.a failed");

    println!("cargo:rustc-link-search=native={}", out_dir.display());
    println!("cargo:rustc-link-lib=static=aura_core");
    println!("cargo:rustc-link-lib=pthread");
    println!("cargo:rustc-link-lib=m");
}
