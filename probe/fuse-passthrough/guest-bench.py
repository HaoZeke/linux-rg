#!/usr/bin/env python3
"""Guest workload runner for the unprivileged CernVM-FS FUSE passthrough probe.

Modes:
  fill     Online boot: populate /mnt/cvmfs-cache with EESSI SciPy/pandas and
           GROMACS files, prepare the water-box TPR, and record the real
           mapped EESSI shared-library list.
  verify   Offline boot: prove that unprivileged cvmfs2 (CapEff == 0) is
           refused when fs.fuse.passthrough_unpriv_ro=0 and engages FUSE
           passthrough with fdinfo visibility when set to 1, while preserving
           read-only semantics and leak-free close even after toggling back to 0.
  measure  Offline boot: run EESSI workloads for side "off" or "on" and append
           JSONL records to OUT/records.jsonl.
"""

import json
import mmap
import os
import pwd
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from statistics import median

EESSI_ROOT = "/cvmfs/software.eessi.io/versions/2025.06"
CACHE_MOUNT = Path("/mnt/cvmfs-cache")
WORK_DIR = CACHE_MOUNT / "probe-work"
WATER_DIR = WORK_DIR / "water"
LIBS_LIST = WORK_DIR / "eessi-libs.txt"
LIBS_META = WORK_DIR / "eessi-libs-meta.json"
SYSCTL_RO = Path("/proc/sys/fs/fuse/passthrough_unpriv_ro")
SYSCTL_MAX = Path("/proc/sys/fs/fuse/passthrough_unpriv_max_backing")

SCIPY_MOD = "SciPy-bundle/2025.07-gfbf-2025b"
GROMACS_MOD = "GROMACS/2026.2-foss-2025b"
ARCH_OVERRIDE = "x86_64/intel/haswell:x86_64/generic"


def read_text(path):
    try:
        return Path(path).read_text().strip()
    except OSError:
        return ""


def run_cmd(cmd, *, as_bench=False, env_extra=None, check=True, capture=False):
    env = os.environ.copy()
    env["EESSI_ARCHDETECT_OPTIONS_OVERRIDE"] = ARCH_OVERRIDE
    if env_extra:
        env.update(env_extra)
    kwargs = {
        "env": env,
        "check": check,
        "text": True,
        "stdout": subprocess.PIPE if capture else sys.stderr,
        "stderr": subprocess.PIPE if capture else sys.stderr,
    }
    if as_bench:
        pw = pwd.getpwnam("bench")
        env["HOME"] = pw.pw_dir
        env["USER"] = "bench"
        env["LOGNAME"] = "bench"
        env["XDG_CACHE_HOME"] = str(Path(pw.pw_dir) / ".cache")
        kwargs["user"] = pw.pw_uid
        kwargs["group"] = pw.pw_gid
        kwargs["extra_groups"] = []
    return subprocess.run(["/bin/bash", "-eo", "pipefail", "-c", cmd], **kwargs)


def eessi_script(module_name, command):
    return (
        f"set -eo pipefail; "
        f"export EESSI_ARCHDETECT_OPTIONS_OVERRIDE={ARCH_OVERRIDE}; "
        f"source {EESSI_ROOT}/init/lmod/bash || true; "
        f"module load {module_name}; "
        f"{command}"
    )


def processor_time():
    """Return (total_ticks, steal_ticks) across all CPUs from /proc/stat."""
    ticks = [int(n) for n in read_text("/proc/stat").splitlines()[0].split()[1:9]]
    return sum(ticks), ticks[7]


def meminfo_kb():
    info = {}
    for line in read_text("/proc/meminfo").splitlines():
        parts = line.split()
        if len(parts) >= 2:
            info[parts[0].rstrip(":")] = int(parts[1])
    return info


def find_cvmfs_fuse_fd(pid):
    """Return (fd_num, fdinfo_text) for the /dev/fuse descriptor of pid, or None."""
    fd_dir = Path(f"/proc/{pid}/fd")
    try:
        entries = sorted(fd_dir.iterdir(), key=lambda p: int(p.name))
    except OSError:
        return None
    for entry in entries:
        try:
            target = os.readlink(entry)
        except OSError:
            continue
        if target == "/dev/fuse" or target.startswith("/dev/fuse"):
            text = read_text(f"/proc/{pid}/fdinfo/{entry.name}")
            if "fuse_connection:" in text:
                return int(entry.name), text
    return None


def find_cvmfs_pid():
    """Return the PID of the cvmfs2 FUSE daemon (not its __cachemgr__ helper)."""
    candidates = []
    for entry in os.listdir("/proc"):
        if not entry.isdigit():
            continue
        if read_text(f"/proc/{entry}/comm") == "cvmfs2":
            pid = int(entry)
            candidates.append(pid)
            if find_cvmfs_fuse_fd(pid) is not None:
                return pid
    raise RuntimeError(f"cvmfs2 FUSE daemon not found (cvmfs2 pids={candidates})")


def any_cvmfs_running():
    for entry in os.listdir("/proc"):
        if entry.isdigit() and read_text(f"/proc/{entry}/comm") == "cvmfs2":
            return True
    return False


def cvmfs_status(pid):
    status = {}
    for line in read_text(f"/proc/{pid}/status").splitlines():
        if ":" in line:
            k, v = line.split(":", 1)
            status[k.strip()] = v.strip()
    return {
        "pid": pid,
        "uid": status.get("Uid", ""),
        "cap_eff": status.get("CapEff", ""),
        "cap_prm": status.get("CapPrm", ""),
        "cap_inh": status.get("CapInh", ""),
    }


def cvmfs_cpu_seconds(pid):
    """Return total utime+stime of the cvmfs2 process in seconds."""
    raw = read_text(f"/proc/{pid}/stat")
    # Field 2 (comm) is enclosed in parentheses and may contain spaces.
    after = raw[raw.rindex(")") + 2 :].split()
    utime = int(after[11])
    stime = int(after[12])
    hz = os.sysconf(os.sysconf_names["SC_CLK_TCK"])
    return (utime + stime) / hz


def cvmfs_fuse_fdinfo(pid):
    """Read fdinfo from the /dev/fuse descriptor held by the cvmfs2 FUSE daemon."""
    found = find_cvmfs_fuse_fd(pid)
    if found is None:
        raise RuntimeError(f"no /dev/fuse fd found for cvmfs2 pid {pid}")
    fd_num, text = found
    parsed = {
        "fd": fd_num,
        "raw": text,
        "fuse_backing_files": 0,
        "fuse_backing_opens": 0,
        "backing_lines": [],
    }
    for line in text.splitlines():
        if line.startswith("fuse_backing_files:"):
            parsed["fuse_backing_files"] = int(line.split(":", 1)[1].strip())
        elif line.startswith("fuse_backing_opens:"):
            parsed["fuse_backing_opens"] = int(line.split(":", 1)[1].strip())
        elif line.startswith("fuse_backing:"):
            parsed["backing_lines"].append(line)
    return parsed


def drop_caches():
    subprocess.run(["sync"], check=True)
    Path("/proc/sys/vm/drop_caches").write_text("3\n")


def write_cvmfs_config(*, online, passthrough, debuglog=None):
    lines = [
        "CVMFS_CLIENT_PROFILE=single",
        f"CVMFS_CACHE_BASE={CACHE_MOUNT}",
        "CVMFS_QUOTA_LIMIT=7000",
        f"CVMFS_FUSE_PASSTHROUGH={'on' if passthrough else 'off'}",
    ]
    if online:
        lines.append("CVMFS_HTTP_PROXY=DIRECT")
    else:
        lines.extend(
            [
                "CVMFS_HTTP_PROXY=http://127.0.0.1:9",
                "CVMFS_TIMEOUT=2",
                "CVMFS_TIMEOUT_DIRECT=2",
                "CVMFS_MAX_RETRIES=0",
            ]
        )
    if debuglog:
        lines.append(f"CVMFS_DEBUGLOG={debuglog}")
    Path("/etc/cvmfs/default.local").write_text("\n".join(lines) + "\n")


def mount_cache_disk():
    CACHE_MOUNT.mkdir(parents=True, exist_ok=True)
    run_cmd(f"mount -t ext4 /dev/vdb {CACHE_MOUNT}")
    pw = pwd.getpwnam("cvmfs")
    os.chown(CACHE_MOUNT, pw.pw_uid, pw.pw_gid)


def mount_eessi():
    Path("/cvmfs/software.eessi.io").mkdir(parents=True, exist_ok=True)
    run_cmd("mount -t cvmfs software.eessi.io /cvmfs/software.eessi.io")


def umount_eessi():
    run_cmd("umount /cvmfs/software.eessi.io")
    for _ in range(40):
        if not any_cvmfs_running():
            return
        time.sleep(0.25)
    raise RuntimeError("cvmfs2 did not exit after umount")


def umount_cache_disk():
    subprocess.run(["sync"], check=True)
    for _ in range(20):
        res = subprocess.run(["umount", str(CACHE_MOUNT)], check=False)
        if res.returncode == 0:
            return
        time.sleep(0.5)
    raise RuntimeError("failed to unmount /mnt/cvmfs-cache")


def collect_eessi_libs():
    """Find real EESSI shared libraries mapped by SciPy/pandas and GROMACS."""
    helper = Path("/tmp/list-eessi-maps.py")
    helper.write_text(
        "import scipy.stats, pandas\n"
        "paths = set()\n"
        "with open('/proc/self/maps') as f:\n"
        "    for line in f:\n"
        "        parts = line.strip().split(None, 5)\n"
        "        if len(parts) == 6 and parts[5].startswith('/cvmfs/software.eessi.io/'):\n"
        "            paths.add(parts[5])\n"
        "for p in sorted(paths):\n"
        "    print(p)\n"
    )
    os.chmod(helper, 0o644)
    res_py = run_cmd(
        eessi_script(SCIPY_MOD, f"python {helper}"),
        as_bench=True,
        capture=True,
    )
    res_gmx = run_cmd(
        eessi_script(
            GROMACS_MOD,
            "ldd $(command -v gmx) | awk '/=> \\/cvmfs\\//{print $3}'",
        ),
        as_bench=True,
        capture=True,
    )
    candidates = set()
    for text in (res_py.stdout, res_gmx.stdout):
        for raw in text.splitlines():
            p = raw.strip()
            if not p or not p.startswith("/cvmfs/software.eessi.io/"):
                continue
            try:
                real = os.path.realpath(p)
                if real.startswith("/cvmfs/software.eessi.io/") and os.path.isfile(real):
                    candidates.add(real)
            except OSError:
                continue

    non_chunked = []
    chunked = []
    total_non_chunked_bytes = 0
    total_chunked_bytes = 0

    for path in sorted(candidates):
        size = os.path.getsize(path)
        if size < 4096:
            continue
        # Read every byte during fill so the file is guaranteed in local cache.
        with open(path, "rb") as f:
            while f.read(131072):
                pass
        chunks = 1
        gf = subprocess.run(
            ["getfattr", "--only-values", "-n", "user.chunks", path],
            text=True,
            capture_output=True,
            check=False,
        )
        if gf.returncode == 0 and gf.stdout.strip().isdigit():
            chunks = int(gf.stdout.strip())
        if chunks > 1:
            chunked.append({"path": path, "size": size, "chunks": chunks})
            total_chunked_bytes += size
        else:
            non_chunked.append({"path": path, "size": size, "chunks": chunks})
            total_non_chunked_bytes += size

    assert non_chunked, "expected at least one non-chunked EESSI shared library"
    WORK_DIR.mkdir(parents=True, exist_ok=True)
    # Write ALL mapped libraries so the measurement reflects the real EESSI set.
    all_paths = [entry["path"] for entry in non_chunked + chunked]
    LIBS_LIST.write_text("\n".join(all_paths) + "\n")
    meta = {
        "total_files": len(all_paths),
        "non_chunked_files": len(non_chunked),
        "chunked_files": len(chunked),
        "non_chunked_bytes": total_non_chunked_bytes,
        "chunked_bytes": total_chunked_bytes,
        "chunked_entries": chunked,
    }
    LIBS_META.write_text(json.dumps(meta, indent=2) + "\n")
    print(f"Collected EESSI libs metadata: {json.dumps(meta)}", file=sys.stderr)
    return meta


def mode_fill(out_dir):
    mount_cache_disk()
    write_cvmfs_config(online=True, passthrough=False)
    mount_eessi()

    # Warm SciPy/pandas and GROMACS into the local CVMFS cache.
    run_cmd(
        eessi_script(SCIPY_MOD, "python -c 'import scipy.stats, pandas'"),
        as_bench=True,
    )
    run_cmd(eessi_script(GROMACS_MOD, "gmx --version"), as_bench=True)

    # Prepare the 11,664-atom water box TPR and run a short warmup.
    WATER_DIR.mkdir(parents=True, exist_ok=True)
    pw_bench = pwd.getpwnam("bench")
    os.chown(WORK_DIR, pw_bench.pw_uid, pw_bench.pw_gid)
    os.chown(WATER_DIR, pw_bench.pw_uid, pw_bench.pw_gid)

    prep_cmd = f"""
cd {WATER_DIR}
gmx genconf -f "$EBROOTGROMACS/share/gromacs/top/spc216.gro" -nbox 3 3 2 -o conf.gro
cat >topol.top <<TOP
#include "oplsaa.ff/forcefield.itp"
#include "oplsaa.ff/spc.itp"
[ system ]
water
[ molecules ]
SOL $(($(sed -n 2p conf.gro) / 3))
TOP
cat >grompp.mdp <<MDP
dt         = 0.002
nstlist    = 20
coulombtype = PME
tcoupl     = V-rescale
tc-grps    = System
tau-t      = 0.1
ref-t      = 300
gen-vel    = yes
gen-temp   = 300
gen-seed   = 1
MDP
gmx grompp -f grompp.mdp -c conf.gro -p topol.top -o topol.tpr
tmpd=$(mktemp -d)
trap 'rm -rf -- "$tmpd"' EXIT
cd "$tmpd"
gmx mdrun -s {WATER_DIR}/topol.tpr -nsteps 500 -ntmpi 1 -ntomp "$(nproc)" -pin off -noconfout
"""
    run_cmd(eessi_script(GROMACS_MOD, prep_cmd), as_bench=True)

    meta = collect_eessi_libs()
    (out_dir / "libs-meta.json").write_text(json.dumps(meta, indent=2) + "\n")

    umount_eessi()
    umount_cache_disk()


def mode_verify(out_dir):
    report = {}
    mount_cache_disk()
    sample_file = LIBS_LIST.read_text().splitlines()[0].strip()
    report["sample_file"] = sample_file

    # Check 1: sysctl=0 refuses unprivileged cvmfs2 with EPERM.
    SYSCTL_RO.write_text("0\n")
    refused_log = Path("/tmp/cvmfs-refused.log")
    write_cvmfs_config(online=False, passthrough=True, debuglog=str(refused_log))
    mount_eessi()
    pid = find_cvmfs_pid()
    st_refused = cvmfs_status(pid)
    with open(sample_file, "rb") as f:
        data_refused = f.read(65536)
    fd_refused = cvmfs_fuse_fdinfo(pid)
    umount_eessi()

    refused_log_text = read_text(refused_log)
    saw_eperm = "passthrough refused (EPERM" in refused_log_text
    report["sysctl_0"] = {
        "cvmfs_status": st_refused,
        "bytes_read": len(data_refused),
        "fuse_backing_opens": fd_refused["fuse_backing_opens"],
        "fuse_backing_files": fd_refused["fuse_backing_files"],
        "saw_eperm_log": saw_eperm,
    }
    assert st_refused["cap_eff"] == "0000000000000000", f"cvmfs2 kept CapEff: {st_refused}"
    assert st_refused["cap_prm"] == "0000000000000000", f"cvmfs2 kept CapPrm: {st_refused}"
    assert not st_refused["uid"].startswith("0\t"), f"cvmfs2 ran as root: {st_refused}"
    assert fd_refused["fuse_backing_opens"] == 0, f"unexpected backing opens with sysctl=0: {fd_refused}"
    assert saw_eperm, "expected EPERM refusal log when sysctl=0"

    # Check 2: sysctl=1 engages FUSE passthrough for unprivileged cvmfs2.
    SYSCTL_RO.write_text("1\n")
    active_log = Path("/tmp/cvmfs-active.log")
    write_cvmfs_config(online=False, passthrough=True, debuglog=str(active_log))
    mount_eessi()
    pid = find_cvmfs_pid()
    st_active = cvmfs_status(pid)

    with open(sample_file, "rb") as f:
        data_active = f.read(65536)
        fd_while_open = cvmfs_fuse_fdinfo(pid)
        # Disable sysctl while the backing file is still open to verify close
        # does not leak backing IDs.
        SYSCTL_RO.write_text("0\n")

    # Wait briefly for asynchronous FUSE_RELEASE to reach cvmfs2.
    fd_after_close = None
    for _ in range(40):
        fd_after_close = cvmfs_fuse_fdinfo(pid)
        if fd_after_close["fuse_backing_files"] == 0:
            break
        time.sleep(0.05)

    # Confirm writable open on the read-only mount is rejected.
    write_err = None
    try:
        with open(sample_file, "r+b"):
            pass
    except OSError as exc:
        write_err = exc.errno

    umount_eessi()

    active_log_text = read_text(active_log)
    report["sysctl_1"] = {
        "cvmfs_status": st_active,
        "bytes_match": data_active == data_refused,
        "fdinfo_while_open": fd_while_open,
        "fdinfo_after_close": fd_after_close,
        "saw_enabled_log": "FUSE: Passthrough enabled." in active_log_text,
        "saw_eperm_log": "EPERM" in active_log_text,
        "write_open_errno": write_err,
    }
    (out_dir / "verify.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"VERIFY REPORT: {json.dumps(report)}", file=sys.stderr)

    assert st_active["cap_eff"] == "0000000000000000", f"cvmfs2 kept CapEff: {st_active}"
    assert data_active == data_refused, "data mismatch between passthrough off and on"
    assert fd_while_open["fuse_backing_opens"] >= 1, f"passthrough did not open backing file: {fd_while_open}"
    assert fd_while_open["fuse_backing_files"] >= 1, f"no active backing file while open: {fd_while_open}"
    assert any(line.split()[-1] == "ro" for line in fd_while_open["backing_lines"]), (
        f"fdinfo missing ro backing entry: {fd_while_open}"
    )
    assert fd_after_close["fuse_backing_files"] == 0, f"backing file leaked on close: {fd_after_close}"
    assert "FUSE: Passthrough enabled." in active_log_text, "missing passthrough enabled log"
    assert "EPERM" not in active_log_text, "unexpected EPERM log when sysctl=1"
    assert write_err is not None, "writable open unexpectedly succeeded"

    umount_cache_disk()


def read_libs_sequential(paths, block_size):
    total = 0
    for p in paths:
        with open(p, "rb") as f:
            while True:
                buf = f.read(block_size)
                if not buf:
                    break
                total += len(buf)
    return total


def fault_libs_mmap(paths):
    """Map each library read-only and touch one byte per 4 KiB page."""
    pages = 0
    checksum = 0
    for p in paths:
        size = os.path.getsize(p)
        if size == 0:
            continue
        with open(p, "rb") as f:
            with mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as mm:
                for off in range(0, size, 4096):
                    checksum ^= mm[off]
                    pages += 1
    return pages, checksum


def measure_one(pid, fn, *, drop=False):
    if drop:
        drop_caches()
    mem_before = meminfo_kb()
    fd_before = cvmfs_fuse_fdinfo(pid)
    cpu_before = cvmfs_cpu_seconds(pid)
    all_before, steal_before = processor_time()
    t0 = time.monotonic()

    extra = fn() or {}

    wall_s = time.monotonic() - t0
    all_after, steal_after = processor_time()
    cpu_after = cvmfs_cpu_seconds(pid)
    fd_after = cvmfs_fuse_fdinfo(pid)
    mem_after = meminfo_kb()

    steal = (steal_after - steal_before) / max(1, all_after - all_before)
    values = {
        "wall_s": round(wall_s, 6),
        "cvmfs_cpu_s": round(cpu_after - cpu_before, 6),
        "cached_mb": round((mem_after.get("Cached", 0) - mem_before.get("Cached", 0)) / 1024.0, 2),
        "backing_opens": fd_after["fuse_backing_opens"] - fd_before["fuse_backing_opens"],
        "backing_files_after": fd_after["fuse_backing_files"],
    }
    values.update(extra)
    return values, steal


def append_record(out_dir, side, pair, kind, values, steal=0.0):
    rec = {
        "side": side,
        "pair": int(pair),
        "kind": kind,
        "steal": round(steal, 6),
        "values": values,
    }
    with open(out_dir / "records.jsonl", "a") as f:
        print(json.dumps(rec), file=f)
    print(f"RECORD {json.dumps(rec)}", file=sys.stderr)


def mode_measure(side, pair, out_dir):
    if side not in ("off", "on"):
        raise ValueError(f"unknown side: {side}")
    use_pt = side == "on"

    SYSCTL_RO.write_text("1\n" if use_pt else "0\n")
    mount_cache_disk()
    write_cvmfs_config(online=False, passthrough=use_pt)
    mount_eessi()

    pid = find_cvmfs_pid()
    st = cvmfs_status(pid)
    assert st["cap_eff"] == "0000000000000000", f"cvmfs2 kept CapEff: {st}"

    libs = [p.strip() for p in LIBS_LIST.read_text().splitlines() if p.strip()]
    libs_mb = round(sum(os.path.getsize(p) for p in libs) / (1024.0 * 1024.0), 2)

    cpu_model = next(
        (
            line.split(": ", 1)[1]
            for line in read_text("/proc/cpuinfo").splitlines()
            if line.startswith("model name")
        ),
        "unknown",
    )
    append_record(
        out_dir,
        side,
        pair,
        "boot",
        {
            "kernel": os.uname().release,
            "cpu": cpu_model,
            "sysctl_ro": read_text(SYSCTL_RO),
            "sysctl_max": read_text(SYSCTL_MAX),
            "cvmfs_uid": st["uid"],
            "cvmfs_cap_eff": st["cap_eff"],
            "libs_count": len(libs),
            "libs_mb": libs_mb,
        },
    )

    # 1. Cold Python + SciPy + pandas import (page cache dropped).
    vals, steal = measure_one(
        pid,
        lambda: run_cmd(
            eessi_script(SCIPY_MOD, "python -c 'import scipy.stats, pandas'"),
            as_bench=True,
        )
        and {},
        drop=True,
    )
    if use_pt:
        assert vals["backing_opens"] > 0, "expected backing opens during python_import_cold"
    else:
        assert vals["backing_opens"] == 0, "unexpected backing opens with passthrough off"
    append_record(out_dir, side, pair, "python_import_cold", vals, steal)

    # 2. Hot Python + SciPy + pandas import (3 runs, median wall_s).
    hot_walls = []
    hot_cpus = []
    hot_opens = []
    hot_steals = []
    for _ in range(3):
        v, s = measure_one(
            pid,
            lambda: run_cmd(
                eessi_script(SCIPY_MOD, "python -c 'import scipy.stats, pandas'"),
                as_bench=True,
            )
            and {},
            drop=False,
        )
        hot_walls.append(v["wall_s"])
        hot_cpus.append(v["cvmfs_cpu_s"])
        hot_opens.append(v["backing_opens"])
        hot_steals.append(s)
    append_record(
        out_dir,
        side,
        pair,
        "python_import_hot",
        {
            "wall_s": round(median(hot_walls), 6),
            "cvmfs_cpu_s": round(median(hot_cpus), 6),
            "backing_opens": int(median(hot_opens)),
        },
        max(hot_steals),
    )

    # 3. Cold GROMACS module load + gmx --version.
    vals, steal = measure_one(
        pid,
        lambda: run_cmd(eessi_script(GROMACS_MOD, "gmx --version"), as_bench=True) and {},
        drop=True,
    )
    append_record(out_dir, side, pair, "gromacs_start_cold", vals, steal)

    # 4. GROMACS mdrun (5,000 steps water box, 4 OpenMP threads).
    def run_mdrun():
        with tempfile.TemporaryDirectory(prefix="gmx-") as tmpd:
            pw_bench = pwd.getpwnam("bench")
            os.chown(tmpd, pw_bench.pw_uid, pw_bench.pw_gid)
            cmd = (
                f"cd {tmpd} && "
                f"gmx mdrun -s {WATER_DIR}/topol.tpr -nsteps 5000 "
                f'-ntmpi 1 -ntomp "$(nproc)" -pin off -noconfout'
            )
            run_cmd(eessi_script(GROMACS_MOD, cmd), as_bench=True)
        return {}

    vals, steal = measure_one(pid, run_mdrun, drop=False)
    append_record(out_dir, side, pair, "gromacs_mdrun", vals, steal)

    # 5. Cold 128 KiB sequential read of all mapped EESSI shared libraries.
    vals, steal = measure_one(
        pid,
        lambda: {"bytes": read_libs_sequential(libs, 131072)},
        drop=True,
    )
    append_record(out_dir, side, pair, "libs_read_128k_cold", vals, steal)

    # 6. Hot 128 KiB sequential read of all mapped EESSI shared libraries.
    vals, steal = measure_one(
        pid,
        lambda: {"bytes": read_libs_sequential(libs, 131072)},
        drop=False,
    )
    append_record(out_dir, side, pair, "libs_read_128k_hot", vals, steal)

    # 7. Cold 4 KiB read of all mapped EESSI shared libraries.
    vals, steal = measure_one(
        pid,
        lambda: {"bytes": read_libs_sequential(libs, 4096)},
        drop=True,
    )
    append_record(out_dir, side, pair, "libs_read_4k_cold", vals, steal)

    # 8. Cold mmap page-fault sweep (1 byte per 4 KiB page) of all mapped EESSI libs.
    def do_mmap():
        pages, _ = fault_libs_mmap(libs)
        return {"pages": pages}

    vals, steal = measure_one(pid, do_mmap, drop=True)
    append_record(out_dir, side, pair, "libs_mmap_cold", vals, steal)

    # 9. Hot mmap page-fault sweep of all mapped EESSI libs.
    vals, steal = measure_one(pid, do_mmap, drop=False)
    append_record(out_dir, side, pair, "libs_mmap_hot", vals, steal)

    umount_eessi()
    umount_cache_disk()


def main():
    if len(sys.argv) != 5:
        print("usage: probe-bench MODE SIDE PAIR OUT_DIR", file=sys.stderr)
        sys.exit(2)
    mode, side, pair, out_dir = sys.argv[1], sys.argv[2], sys.argv[3], Path(sys.argv[4])
    if mode == "fill":
        mode_fill(out_dir)
    elif mode == "verify":
        mode_verify(out_dir)
    elif mode == "measure":
        mode_measure(side, pair, out_dir)
    else:
        print(f"unknown mode: {mode}", file=sys.stderr)
        sys.exit(2)


if __name__ == "__main__":
    main()
