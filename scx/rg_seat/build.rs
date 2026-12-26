use std::env;

fn main() {
    println!("cargo:rerun-if-env-changed=RG_SEAT_OUT");

    if env::var("CARGO_FEATURE_BPF").is_ok() {
        let out = env::var("RG_SEAT_OUT")
            .expect("RG_SEAT_OUT must point to the scx/rg_seat/build output directory");
        println!("cargo:rerun-if-changed={out}/skel/librg_seat_ffi.a");
        println!("cargo:rerun-if-changed={out}/libbpf/libbpf.a");
        println!("cargo:rustc-link-search=native={out}/skel");
        println!("cargo:rustc-link-search=native={out}/libbpf");
        println!("cargo:rustc-link-lib=static=rg_seat_ffi");
        println!("cargo:rustc-link-lib=static=bpf");
        println!("cargo:rustc-link-lib=elf");
        println!("cargo:rustc-link-lib=z");
    }
}
