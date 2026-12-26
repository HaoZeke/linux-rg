#![forbid(unsafe_code)]

use std::collections::BTreeMap;
use std::fs;
use std::path::Path;

pub const MAX_CPUS: usize = 256;
pub const MAX_LLCS: usize = 64;
pub const DEFAULT_CPU_CAPACITY: u32 = 1024;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CpuTopology {
    pub nr_cpus: u32,
    pub nr_llcs: u32,
    pub cpu_to_llc: [u32; MAX_CPUS],
    pub cpu_capacity: [u32; MAX_CPUS],
}

impl CpuTopology {
    pub fn discover_default() -> Self {
        Self::discover_from_sysfs(Path::new("/sys/devices/system/cpu"))
    }

    pub fn discover_from_sysfs(sysfs_cpu_root: &Path) -> Self {
        let cpus = parse_cpu_list(
            &read_trimmed(&sysfs_cpu_root.join("online"))
                .or_else(|| read_trimmed(&sysfs_cpu_root.join("possible")))
                .unwrap_or_else(|| "0".to_string()),
        );

        let max_cpu = cpus.iter().copied().max().unwrap_or(0);
        let nr_cpus = (max_cpu + 1).min(MAX_CPUS);

        let mut raw_domains: Vec<(usize, String)> = Vec::with_capacity(cpus.len());
        let mut capacities = [DEFAULT_CPU_CAPACITY; MAX_CPUS];

        for &cpu in &cpus {
            if cpu >= MAX_CPUS {
                continue;
            }
            let cpu_dir = sysfs_cpu_root.join(format!("cpu{cpu}"));
            let domain_key = detect_llc_key(&cpu_dir);
            raw_domains.push((cpu, domain_key));

            if let Some(cap) = read_u32(&cpu_dir.join("cpu_capacity")) {
                if cap > 0 {
                    capacities[cpu] = cap;
                }
            }
        }

        let mut domain_map: BTreeMap<String, u32> = BTreeMap::new();
        let mut cpu_to_llc = [0u32; MAX_CPUS];

        for (cpu, key) in raw_domains {
            let next_id = domain_map.len() as u32;
            let id = *domain_map
                .entry(key)
                .or_insert_with(|| next_id.min((MAX_LLCS - 1) as u32));
            cpu_to_llc[cpu] = id;
        }

        let nr_llcs = (domain_map.len() as u32).clamp(1, MAX_LLCS as u32);

        Self {
            nr_cpus: nr_cpus.max(1) as u32,
            nr_llcs,
            cpu_to_llc,
            cpu_capacity: capacities,
        }
    }

    pub fn summary(&self) -> String {
        let mut per_llc: BTreeMap<u32, Vec<usize>> = BTreeMap::new();
        for cpu in 0..(self.nr_cpus as usize) {
            per_llc.entry(self.cpu_to_llc[cpu]).or_default().push(cpu);
        }
        let mut parts = Vec::with_capacity(per_llc.len());
        for (llc, list) in per_llc {
            let cpus_str: Vec<String> = list.iter().map(|c| c.to_string()).collect();
            parts.push(format!("llc{llc}=[{}]", cpus_str.join(",")));
        }
        format!(
            "cpus={} llcs={} ({})",
            self.nr_cpus,
            self.nr_llcs,
            parts.join(" ")
        )
    }
}

fn detect_llc_key(cpu_dir: &Path) -> String {
    // Prefer L3 cache shared_cpu_list / id (distinguishes Zen 5 CCDs cleanly).
    let l3_dir = cpu_dir.join("cache/index3");
    if let Some(shared) = read_trimmed(&l3_dir.join("shared_cpu_list")) {
        if !shared.is_empty() {
            return format!("l3:{shared}");
        }
    }
    if let Some(id) = read_trimmed(&l3_dir.join("id")) {
        if !id.is_empty() {
            return format!("l3id:{id}");
        }
    }
    // Fall back to cluster_cpus_list / cluster_id / package_id.
    let topo = cpu_dir.join("topology");
    for file in [
        "cluster_cpus_list",
        "cluster_id",
        "die_cpus_list",
        "physical_package_id",
    ] {
        if let Some(val) = read_trimmed(&topo.join(file)) {
            if !val.is_empty() && val != "-1" {
                return format!("{file}:{val}");
            }
        }
    }
    "llc0".to_string()
}

fn read_trimmed(path: &Path) -> Option<String> {
    fs::read_to_string(path)
        .ok()
        .map(|s| s.trim().to_string())
        .filter(|s| !s.is_empty())
}

fn read_u32(path: &Path) -> Option<u32> {
    read_trimmed(path)?.parse::<u32>().ok()
}

pub fn parse_cpu_list(spec: &str) -> Vec<usize> {
    let mut out = Vec::new();
    for part in spec.trim().split(',') {
        let token = part.trim();
        if token.is_empty() {
            continue;
        }
        if let Some((start_s, end_s)) = token.split_once('-') {
            if let (Ok(start), Ok(end)) = (start_s.parse::<usize>(), end_s.parse::<usize>()) {
                if start <= end {
                    for cpu in start..=end.min(MAX_CPUS - 1) {
                        out.push(cpu);
                    }
                }
            }
        } else if let Ok(cpu) = token.parse::<usize>() {
            if cpu < MAX_CPUS {
                out.push(cpu);
            }
        }
    }
    out.sort_unstable();
    out.dedup();
    if out.is_empty() {
        out.push(0);
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::time::{SystemTime, UNIX_EPOCH};

    fn make_temp_dir(tag: &str) -> std::path::PathBuf {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let dir = std::env::temp_dir().join(format!(
            "scx_rg_seat_topo_{tag}_{}_{}",
            std::process::id(),
            nanos
        ));
        fs::create_dir_all(&dir).unwrap();
        dir
    }

    #[test]
    fn parses_cpu_ranges_and_lists() {
        assert_eq!(parse_cpu_list("0-3"), vec![0, 1, 2, 3]);
        assert_eq!(parse_cpu_list("0,2-4,7"), vec![0, 2, 3, 4, 7]);
        assert_eq!(parse_cpu_list(""), vec![0]);
    }

    #[test]
    fn discovers_two_ccd_zen5_llc_domains() {
        let root = make_temp_dir("zen5");
        fs::write(root.join("online"), "0-7\n").unwrap();
        for cpu in 0..8 {
            let l3 = root.join(format!("cpu{cpu}/cache/index3"));
            fs::create_dir_all(&l3).unwrap();
            let list = if cpu < 4 { "0-3\n" } else { "4-7\n" };
            fs::write(l3.join("shared_cpu_list"), list).unwrap();
        }
        let topo = CpuTopology::discover_from_sysfs(&root);
        assert_eq!(topo.nr_cpus, 8);
        assert_eq!(topo.nr_llcs, 2);
        assert_eq!(topo.cpu_to_llc[0], topo.cpu_to_llc[3]);
        assert_eq!(topo.cpu_to_llc[4], topo.cpu_to_llc[7]);
        assert_ne!(topo.cpu_to_llc[0], topo.cpu_to_llc[4]);
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn discovers_hybrid_capacity_and_fallback_package() {
        let root = make_temp_dir("hybrid");
        fs::write(root.join("online"), "0-3\n").unwrap();
        for cpu in 0..4 {
            let dir = root.join(format!("cpu{cpu}/topology"));
            fs::create_dir_all(&dir).unwrap();
            fs::write(dir.join("physical_package_id"), "0\n").unwrap();
            let cap = if cpu < 2 { "1024\n" } else { "600\n" };
            fs::write(root.join(format!("cpu{cpu}/cpu_capacity")), cap).unwrap();
        }
        let topo = CpuTopology::discover_from_sysfs(&root);
        assert_eq!(topo.nr_cpus, 4);
        assert_eq!(topo.nr_llcs, 1);
        assert_eq!(topo.cpu_capacity[0], 1024);
        assert_eq!(topo.cpu_capacity[2], 600);
        let _ = fs::remove_dir_all(&root);
    }
}
