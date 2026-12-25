// SPDX-License-Identifier: GPL-2.0

//! The part of the `kernel` crate that `rg_edid_scrub.rs` takes, so that
//! `scripts/linux-rg-edid-scrub-selftest` can run it as a program.
#![no_std]

pub mod prelude {
    pub use core::ffi::c_int;

    pub struct Error(c_int);

    impl Error {
        pub fn to_errno(self) -> c_int {
            self.0
        }
    }

    pub const EINVAL: Error = Error(-22);

    pub type Result<T = ()> = core::result::Result<T, Error>;
}
