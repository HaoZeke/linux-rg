#![forbid(unsafe_code)]

pub const DEFAULT_SLICE_US: u64 = 2000;
pub const MIN_SLICE_US: u64 = 200;
pub const MAX_SLICE_US: u64 = 50_000;
pub const DEFAULT_STATS_INTERVAL_MS: u64 = 1000;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CliOptions {
    pub slice_us: u64,
    pub stats_interval_ms: u64,
    pub exit_after_ms: Option<u64>,
    pub verbose: bool,
    pub show_topology: bool,
    pub show_help: bool,
    pub show_version: bool,
}

impl Default for CliOptions {
    fn default() -> Self {
        Self {
            slice_us: DEFAULT_SLICE_US,
            stats_interval_ms: DEFAULT_STATS_INTERVAL_MS,
            exit_after_ms: None,
            verbose: false,
            show_topology: false,
            show_help: false,
            show_version: false,
        }
    }
}

pub fn parse_args<I, S>(args: I) -> Result<CliOptions, String>
where
    I: IntoIterator<Item = S>,
    S: AsRef<str>,
{
    let mut opts = CliOptions::default();
    let mut iter = args.into_iter().skip(1);

    while let Some(arg) = iter.next() {
        let s = arg.as_ref();
        match s {
            "-h" | "--help" => opts.show_help = true,
            "-V" | "--version" => opts.show_version = true,
            "-v" | "--verbose" => opts.verbose = true,
            "--topology" => opts.show_topology = true,
            "--slice-us" => {
                let val = iter
                    .next()
                    .ok_or_else(|| "--slice-us requires a value".to_string())?;
                let parsed = val
                    .as_ref()
                    .parse::<u64>()
                    .map_err(|_| format!("invalid --slice-us value: {}", val.as_ref()))?;
                if !(MIN_SLICE_US..=MAX_SLICE_US).contains(&parsed) {
                    return Err(format!(
                        "--slice-us must be in [{MIN_SLICE_US}, {MAX_SLICE_US}], got {parsed}"
                    ));
                }
                opts.slice_us = parsed;
            }
            "--stats-interval-ms" => {
                let val = iter
                    .next()
                    .ok_or_else(|| "--stats-interval-ms requires a value".to_string())?;
                let parsed = val
                    .as_ref()
                    .parse::<u64>()
                    .map_err(|_| format!("invalid --stats-interval-ms value: {}", val.as_ref()))?;
                opts.stats_interval_ms = parsed;
            }
            "--exit-after-ms" => {
                let val = iter
                    .next()
                    .ok_or_else(|| "--exit-after-ms requires a value".to_string())?;
                let parsed = val
                    .as_ref()
                    .parse::<u64>()
                    .map_err(|_| format!("invalid --exit-after-ms value: {}", val.as_ref()))?;
                if parsed == 0 {
                    return Err("--exit-after-ms must be > 0".to_string());
                }
                opts.exit_after_ms = Some(parsed);
            }
            other => return Err(format!("unknown argument: {other}")),
        }
    }

    Ok(opts)
}

pub fn help_text() -> &'static str {
    "scx_rg_seat - cgroup-aware, topology-aware sched_ext workstation scheduler\n\
\n\
Usage: scx_rg_seat [OPTIONS]\n\
\n\
Options:\n\
  --slice-us <US>           Base task time slice in microseconds (default: 2000, range: 200..50000)\n\
  --stats-interval-ms <MS>  Stats reporting interval in ms, 0 disables (default: 1000)\n\
  --exit-after-ms <MS>      Detach cleanly after MS milliseconds\n\
  --topology                Print discovered CPU/LLC topology and exit\n\
  -v, --verbose             Enable verbose libbpf diagnostics\n\
  -V, --version             Print version and exit\n\
  -h, --help                Print this help and exit\n"
}

/// Computes effective hierarchical weight (scaled to 65536) matching the BPF
/// scheduler's compounded sibling-share arithmetic.
pub fn compute_hierarchical_weight(chain: &[(u32, u32)]) -> u32 {
    const ONE: u64 = 65536;
    let mut hw = ONE;
    for &(weight, sibling_sum) in chain {
        let w = weight.max(1) as u64;
        let sum = sibling_sum.max(weight.max(1)) as u64;
        hw = (hw * w).div_ceil(sum).max(1);
    }
    hw as u32
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_valid_cli_options() {
        let opts = parse_args([
            "scx_rg_seat",
            "--slice-us",
            "1500",
            "--stats-interval-ms",
            "0",
            "--exit-after-ms",
            "5000",
            "-v",
        ])
        .unwrap();
        assert_eq!(opts.slice_us, 1500);
        assert_eq!(opts.stats_interval_ms, 0);
        assert_eq!(opts.exit_after_ms, Some(5000));
        assert!(opts.verbose);
    }

    #[test]
    fn rejects_out_of_range_slice() {
        assert!(parse_args(["scx_rg_seat", "--slice-us", "50"]).is_err());
        assert!(parse_args(["scx_rg_seat", "--slice-us", "100000"]).is_err());
        assert!(parse_args(["scx_rg_seat", "--exit-after-ms", "0"]).is_err());
        assert!(parse_args(["scx_rg_seat", "--bogus"]).is_err());
    }

    #[test]
    fn hierarchical_weight_matches_expected_ratio() {
        // Direct siblings: hi=100, lo=5 -> sum=105 -> ratio 20:1.
        let hi = compute_hierarchical_weight(&[(100, 105)]);
        let lo = compute_hierarchical_weight(&[(5, 105)]);
        let ratio = (hi as f64) / (lo as f64);
        assert!(
            (ratio - 20.0).abs() < 0.05,
            "expected ~20.0 ratio, got {ratio} (hi={hi}, lo={lo})"
        );

        // Nested: parent A (100/200) -> child X (100/100) vs parent B (100/200) -> children Y1,Y2 (50/100 each).
        let x = compute_hierarchical_weight(&[(100, 200), (100, 100)]);
        let y1 = compute_hierarchical_weight(&[(100, 200), (50, 100)]);
        assert_eq!(x, 32768);
        assert_eq!(y1, 16384);
    }
}
