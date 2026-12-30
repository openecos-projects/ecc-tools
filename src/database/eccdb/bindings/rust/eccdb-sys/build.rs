// SPDX-License-Identifier: MulanPSL-2.0
#![deny(unsafe_op_in_unsafe_fn)]

use std::{env, path::PathBuf};

fn pkg_config() -> pkg_config::Config {
    let mut config = pkg_config::Config::new();
    config.cargo_metadata(false).statik(false);
    config
}

fn sdk_paths() -> (Vec<PathBuf>, Vec<PathBuf>) {
    let Some(prefix) = env::var_os("ECCDB_C_PREFIX") else {
        let library = pkg_config()
            .probe("eccdb_c")
            .expect("find eccdb_c via pkg-config or set ECCDB_C_PREFIX to an installed SDK");
        return (library.include_paths, library.link_paths);
    };

    let prefix = PathBuf::from(prefix)
        .canonicalize()
        .expect("ECCDB_C_PREFIX must point to an installed SDK");
    let lib = prefix.join("lib");
    let pc_file = lib.join("pkgconfig/eccdb_c.pc");
    if pc_file.is_file() {
        println!("cargo:rerun-if-changed={}", pc_file.display());
        // Probe this file directly so system packages cannot override the prefix.
        if let Some(library) = pc_file
            .to_str()
            .and_then(|path| pkg_config().probe(path).ok())
        {
            return (library.include_paths, library.link_paths);
        }
    }

    let include = prefix.join("include/eccdb_c");
    assert!(
        include.join("eccdb_types.h").is_file() && lib.is_dir(),
        "ECCDB_C_PREFIX must contain include/eccdb_c and lib"
    );
    (vec![include], vec![lib])
}

fn main() {
    println!("cargo:rerun-if-env-changed=ECCDB_C_PREFIX");
    println!("cargo:rerun-if-env-changed=PKG_CONFIG_PATH");
    println!("cargo:rerun-if-env-changed=LIBCLANG_PATH");

    let (include_paths, link_paths) = sdk_paths();
    for path in link_paths {
        println!("cargo:rustc-link-search=native={}", path.display());
    }
    println!("cargo:rustc-link-lib=eccdb_c");

    let mut builder = bindgen::Builder::default()
        .header("wrapper.h")
        .clang_arg("-std=c11")
        .allowlist_function("eccdb_.*")
        .allowlist_type("eccdb_.*")
        .allowlist_var("ECCDB_.*")
        .prepend_enum_name(false)
        .derive_default(true)
        .derive_eq(true)
        .derive_hash(true)
        .no_partialeq("Arrow.*")
        .no_hash("Arrow.*")
        .layout_tests(true)
        .parse_callbacks(Box::new(bindgen::CargoCallbacks::new()));
    for path in include_paths {
        builder = builder.clang_arg(format!("-I{}", path.display()));
    }
    builder
        .generate()
        .expect("generate eccdb C ABI bindings")
        .write_to_file(PathBuf::from(env::var_os("OUT_DIR").unwrap()).join("bindings.rs"))
        .expect("write generated bindings");
}
