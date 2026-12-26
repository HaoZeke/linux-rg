#![forbid(unsafe_code)]

use std::env;
use std::io::{self, Write};
use std::process::ExitCode;
use std::thread;
use std::time::{Duration, Instant};

use scx_rg_seat::ffi::{exit_requested, install_signal_handlers, RgSeatGuard};
use scx_rg_seat::policy::{help_text, parse_args};
use scx_rg_seat::topology::CpuTopology;

fn main() -> ExitCode {
    let opts = match parse_args(env::args()) {
        Ok(opts) => opts,
        Err(err) => {
            eprintln!("scx_rg_seat: {err}");
            eprintln!("{}", help_text());
            return ExitCode::from(2);
        }
    };

    if opts.show_help {
        print!("{}", help_text());
        return ExitCode::SUCCESS;
    }

    if opts.show_version {
        println!("scx_rg_seat {}", env!("CARGO_PKG_VERSION"));
        return ExitCode::SUCCESS;
    }

    let topo = CpuTopology::discover_default();
    if opts.show_topology {
        println!("{}", topo.summary());
        return ExitCode::SUCCESS;
    }

    if let Err(err) = install_signal_handlers() {
        eprintln!("scx_rg_seat: {err}");
        return ExitCode::FAILURE;
    }

    let guard = match RgSeatGuard::attach(&topo, opts.slice_us, opts.verbose) {
        Ok(g) => g,
        Err(err) => {
            eprintln!("scx_rg_seat: attach failed: {err}");
            return ExitCode::FAILURE;
        }
    };

    println!(
        "scx_rg_seat: attached ({}, slice_us={})",
        topo.summary(),
        opts.slice_us
    );
    let _ = io::stdout().flush();

    let start = Instant::now();
    let mut last_stats = Instant::now();
    let stats_interval = if opts.stats_interval_ms > 0 {
        Some(Duration::from_millis(opts.stats_interval_ms))
    } else {
        None
    };

    let mut kernel_exited = None;
    while !exit_requested() {
        if let Some(status) = guard.poll_exited() {
            kernel_exited = Some(status);
            break;
        }
        if let Some(limit_ms) = opts.exit_after_ms {
            if start.elapsed() >= Duration::from_millis(limit_ms) {
                break;
            }
        }
        if let Some(interval) = stats_interval {
            if last_stats.elapsed() >= interval {
                if let Ok(st) = guard.read_stats() {
                    println!(
                        "scx_rg_seat: local={} llc={} weighted={} throttled={} wake={} steal={} kthread={}",
                        st.counters[0],
                        st.counters[1],
                        st.counters[2],
                        st.counters[3],
                        st.counters[4],
                        st.counters[5],
                        st.counters[6],
                    );
                    let _ = io::stdout().flush();
                }
                last_stats = Instant::now();
            }
        }
        thread::sleep(Duration::from_millis(50));
    }

    let final_stats = guard.read_stats().ok();
    let detach_status = guard.detach();

    if let Some(st) = final_stats {
        println!(
            "scx_rg_seat: final local={} llc={} weighted={} throttled={} wake={} steal={} kthread={}",
            st.counters[0],
            st.counters[1],
            st.counters[2],
            st.counters[3],
            st.counters[4],
            st.counters[5],
            st.counters[6],
        );
    }

    let status = kernel_exited.unwrap_or(detach_status);
    if status.exited {
        println!(
            "scx_rg_seat: detached (kind={} exit_code={} reason={} msg={})",
            status.kind, status.exit_code, status.reason, status.msg
        );
    } else {
        println!("scx_rg_seat: detached cleanly");
    }
    let _ = io::stdout().flush();

    if status.is_error() {
        ExitCode::FAILURE
    } else {
        ExitCode::SUCCESS
    }
}
