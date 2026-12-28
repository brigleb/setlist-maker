//! Compiles the vendored FLAME sources for the target, as its own build does: every file, with
//! the vector routines for other architectures compiling to nothing.

use std::path::Path;
use std::process::Command;

fn main() {
    let intel = std::env::var("CARGO_CFG_TARGET_ARCH").is_ok_and(|a| a == "x86_64");
    // Left alone, cc asks for this Mac's own macOS, newer than the ones Rust links for.
    if std::env::var_os("MACOSX_DEPLOYMENT_TARGET").is_none() {
        // Safe: nothing else in this program runs yet.
        unsafe {
            std::env::set_var(
                "MACOSX_DEPLOYMENT_TARGET",
                if intel { "10.12" } else { "11.0" },
            )
        };
    }
    println!("cargo:rerun-if-env-changed=MACOSX_DEPLOYMENT_TARGET");
    let vendor = Path::new("vendor");
    let mut build = cc::Build::new();
    for dir in ["vendor/libmp3lame", "vendor/libmp3lame/vector"] {
        for entry in std::fs::read_dir(dir).expect("the vendored sources") {
            let path = entry.expect("a directory entry").path();
            if path.extension().is_some_and(|e| e == "c") {
                build.file(path);
            }
        }
    }
    build
        .include(vendor)
        .include(vendor.join("include"))
        .include(vendor.join("libmp3lame"))
        .define("HAVE_CONFIG_H", None)
        // FLAME's own flags, in debug builds too: unoptimized, its search is far too slow.
        .opt_level(3)
        .flag("-ffast-math")
        .flag("-fomit-frame-pointer")
        .warnings(false)
        .compile("flame");
    if intel {
        // On Intel it asks the CPU for AVX2 and AVX-512 through clang's __builtin_cpu_supports,
        // whose answer lives in clang's runtime library, which Rust doesn't link.
        let out = Command::new("clang").arg("-print-resource-dir").output();
        let dir = out.expect("run clang").stdout;
        let dir = String::from_utf8(dir).expect("clang's folder is UTF-8");
        println!("cargo:rustc-link-search=native={}/lib/darwin", dir.trim());
        println!("cargo:rustc-link-lib=static:-bundle=clang_rt.osx");
    }
    println!("cargo:rerun-if-changed=vendor");
}
