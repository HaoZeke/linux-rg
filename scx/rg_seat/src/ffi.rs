use std::ffi::CStr;
use std::fmt;
use std::os::raw::{c_char, c_int};
use std::ptr::NonNull;

use crate::topology::{CpuTopology, MAX_CPUS};

pub const NR_STATS: usize = 6;

#[repr(C)]
struct RawConfig {
    nr_cpus: u32,
    verbose: u32,
    slice_ns: u64,
    cpu_to_llc: [u32; MAX_CPUS],
}

#[repr(C)]
#[derive(Default, Debug, Clone, Copy)]
pub struct RawStats {
    pub counters: [u64; NR_STATS],
}

impl fmt::Display for RawStats {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let [enqueue, keep, balance, steal, throttled, unthrottled] = self.counters;
        write!(
            f,
            "enqueue={enqueue} keep={keep} balance={balance} steal={steal} \
             throttled={throttled} unthrottled={unthrottled}"
        )
    }
}

#[repr(C)]
struct RawExitStatus {
    exited: c_int,
    kind: c_int,
    exit_code: i64,
    reason: [c_char; 128],
    msg: [c_char; 256],
}

impl Default for RawExitStatus {
    fn default() -> Self {
        Self {
            exited: 0,
            kind: 0,
            exit_code: 0,
            reason: [0; 128],
            msg: [0; 256],
        }
    }
}

#[repr(C)]
struct RawHandle {
    _opaque: [u8; 0],
}

extern "C" {
    fn rg_seat_attach(
        cfg: *const RawConfig,
        err_buf: *mut c_char,
        err_buf_len: usize,
    ) -> *mut RawHandle;
    fn rg_seat_poll_exited(h: *mut RawHandle, out: *mut RawExitStatus) -> c_int;
    fn rg_seat_read_stats(h: *mut RawHandle, out: *mut RawStats) -> c_int;
    fn rg_seat_detach(h: *mut RawHandle, out: *mut RawExitStatus);
    fn rg_seat_install_signals() -> c_int;
    fn rg_seat_exit_requested() -> c_int;
}

pub const SCX_EXIT_ERROR_KIND: i32 = 1024;

#[derive(Debug, Clone)]
pub struct ExitStatus {
    pub exited: bool,
    pub kind: i32,
    pub exit_code: i64,
    pub reason: String,
    pub msg: String,
}

impl ExitStatus {
    fn from_raw(raw: &RawExitStatus) -> Self {
        let reason = c_buf_to_string(&raw.reason);
        let msg = c_buf_to_string(&raw.msg);
        Self {
            exited: raw.exited != 0,
            kind: raw.kind as i32,
            exit_code: raw.exit_code,
            reason,
            msg,
        }
    }

    pub fn is_error(&self) -> bool {
        self.exited && self.kind >= SCX_EXIT_ERROR_KIND
    }
}

fn c_buf_to_string(buf: &[c_char]) -> String {
    let bytes: Vec<u8> = buf
        .iter()
        .take_while(|&&b| b != 0)
        .map(|&b| b as u8)
        .collect();
    String::from_utf8_lossy(&bytes).into_owned()
}

pub fn install_signal_handlers() -> Result<(), String> {
    let rc = unsafe { rg_seat_install_signals() };
    if rc != 0 {
        return Err(format!("failed to install signal handlers (rc={rc})"));
    }
    Ok(())
}

pub fn exit_requested() -> bool {
    unsafe { rg_seat_exit_requested() != 0 }
}

pub struct RgSeatGuard {
    handle: Option<NonNull<RawHandle>>,
}

impl RgSeatGuard {
    pub fn attach(topo: &CpuTopology, slice_us: u64, verbose: bool) -> Result<Self, String> {
        let cfg = RawConfig {
            nr_cpus: topo.nr_cpus,
            verbose: u32::from(verbose),
            slice_ns: slice_us.saturating_mul(1000),
            cpu_to_llc: topo.cpu_to_llc,
        };
        let mut err_buf = [0 as c_char; 256];
        let ptr = unsafe { rg_seat_attach(&cfg, err_buf.as_mut_ptr(), err_buf.len()) };
        match NonNull::new(ptr) {
            Some(handle) => Ok(Self {
                handle: Some(handle),
            }),
            None => {
                let err = unsafe { CStr::from_ptr(err_buf.as_ptr()) }
                    .to_string_lossy()
                    .into_owned();
                Err(err)
            }
        }
    }

    pub fn poll_exited(&self) -> Option<ExitStatus> {
        let ptr = self.handle?.as_ptr();
        let mut raw = RawExitStatus::default();
        let rc = unsafe { rg_seat_poll_exited(ptr, &mut raw) };
        if rc > 0 {
            Some(ExitStatus::from_raw(&raw))
        } else {
            None
        }
    }

    pub fn read_stats(&self) -> Result<RawStats, String> {
        let ptr = self
            .handle
            .ok_or_else(|| "scheduler already detached".to_string())?
            .as_ptr();
        let mut raw = RawStats::default();
        let rc = unsafe { rg_seat_read_stats(ptr, &mut raw) };
        if rc != 0 {
            return Err(format!("rg_seat_read_stats failed (rc={rc})"));
        }
        Ok(raw)
    }

    pub fn detach(mut self) -> ExitStatus {
        let mut raw = RawExitStatus::default();
        if let Some(handle) = self.handle.take() {
            unsafe { rg_seat_detach(handle.as_ptr(), &mut raw) };
        }
        ExitStatus::from_raw(&raw)
    }
}

impl Drop for RgSeatGuard {
    fn drop(&mut self) {
        if let Some(handle) = self.handle.take() {
            let mut raw = RawExitStatus::default();
            unsafe { rg_seat_detach(handle.as_ptr(), &mut raw) };
        }
    }
}
