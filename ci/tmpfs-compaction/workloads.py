#!/usr/bin/env python3
"""Build-scratch work for the tmpfs and compaction study.

Usage: workloads.py PHASE DIR

PHASE is compile, sequential, or random. DIR is a directory on the tmpfs
under test. Prints one JSON line. compile writes 24 translation units and
links them. sequential writes, reads, and unlinks 32 files of 64 MiB.
random does the same for 8192 files of 4 KiB.
"""

import json
import os
import random
import resource
import subprocess
import sys
import time
from pathlib import Path

COMPILE_UNITS = 24
FUNCS_PER_UNIT = 4
LOOP_ITERS = 400
JOBS = 4
SEQ_FILES = 32
SEQ_BYTES = 64 * 1024 * 1024
SEQ_CHUNK = 1024 * 1024
RANDOM_FILES = 8192
RANDOM_BYTES = 4096


def percentile(samples, numer, denom):
    """Same rank the frame probe uses: index n * numer / denom."""
    if not samples:
        return 0.0
    ordered = sorted(samples)
    return float(ordered[(len(ordered) * numer) // denom])


def p99_max(samples):
    if not samples:
        return 0.0, 0.0
    return percentile(samples, 99, 100), float(max(samples))


def us_since(start):
    return (time.monotonic() - start) * 1e6


def write_full(fd, data):
    view = memoryview(data)
    while view:
        wrote = os.write(fd, view)
        if wrote <= 0:
            raise OSError("write returned nothing")
        view = view[wrote:]


def rusage_now():
    return (
        resource.getrusage(resource.RUSAGE_SELF),
        resource.getrusage(resource.RUSAGE_CHILDREN),
    )


def rusage_delta(before, after):
    own0, kids0 = before
    own1, kids1 = after
    return {
        "user_s": (own1.ru_utime - own0.ru_utime) + (kids1.ru_utime - kids0.ru_utime),
        "sys_s": (own1.ru_stime - own0.ru_stime) + (kids1.ru_stime - kids0.ru_stime),
        "minflt": (own1.ru_minflt - own0.ru_minflt) + (kids1.ru_minflt - kids0.ru_minflt),
        "majflt": (own1.ru_majflt - own0.ru_majflt) + (kids1.ru_majflt - kids0.ru_majflt),
        "max_rss_kb": float(max(own1.ru_maxrss, kids1.ru_maxrss)),
    }


def emit(payload):
    print(json.dumps(payload), flush=True)


def run_gcc(args, env, directory):
    start = time.monotonic()
    proc = subprocess.run(
        args,
        cwd=directory,
        env=env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        text=True,
        check=False,
    )
    elapsed = us_since(start)
    if proc.returncode != 0:
        tail = (proc.stderr or "").strip().splitlines()[-8:]
        raise SystemExit("gcc failed: " + " | ".join(tail))
    return elapsed


def write_units(directory):
    """Return the seconds spent creating the sources."""
    start = time.monotonic()
    calls = []
    for unit in range(COMPILE_UNITS):
        lines = ["#include <stdio.h>", ""]
        names = []
        for func in range(FUNCS_PER_UNIT):
            name = "u%d_f%d" % (unit, func)
            names.append(name)
            lines.append("unsigned %s(unsigned x) {" % name)
            lines.append("    unsigned y = x + %du;" % (unit + func + 1))
            lines.append("    unsigned i;")
            lines.append("    for (i = 0; i < %du; i++)" % LOOP_ITERS)
            lines.append("        y = y * 1103515245u + 12345u + i;")
            lines.append("    return y;")
            lines.append("}")
            lines.append("")
        (directory / ("unit_%d.c" % unit)).write_text("\n".join(lines) + "\n")
        calls.append((unit, names))
    main = ["#include <stdio.h>", ""]
    for unit, names in calls:
        for name in names:
            main.append("unsigned %s(unsigned);" % name)
    main.append("int main(void) {")
    main.append("    unsigned long acc = 0;")
    for _unit, names in calls:
        for name in names:
            main.append("    acc += %s(1u);" % name)
    main.append('    printf("%lu\\n", acc);')
    main.append("    return acc ? 0 : 1;")
    main.append("}")
    (directory / "main.c").write_text("\n".join(main) + "\n")
    return time.monotonic() - start


def run_compile(directory):
    generate_s = write_units(directory)
    env = os.environ.copy()
    env["TMPDIR"] = str(directory)
    before = rusage_now()
    cc_us = []
    jobs = []
    # A small pool keeps the guest's four CPUs busy without a dependency.
    pending = list(range(COMPILE_UNITS))
    pool_start = time.monotonic()
    while pending or jobs:
        while pending and len(jobs) < JOBS:
            unit = pending.pop()
            cmd = [
                "gcc",
                "-O2",
                "-c",
                "-o",
                "unit_%d.o" % unit,
                "unit_%d.c" % unit,
            ]
            start = time.monotonic()
            proc = subprocess.Popen(
                cmd,
                cwd=directory,
                env=env,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
                text=True,
            )
            jobs.append((unit, proc, start))
        unit, proc, start = jobs.pop(0)
        _, err = proc.communicate()
        cc_us.append(us_since(start))
        if proc.returncode != 0:
            tail = (err or "").strip().splitlines()[-8:]
            raise SystemExit("gcc -c unit_%d failed: %s" % (unit, " | ".join(tail)))
    cc_wall_s = time.monotonic() - pool_start
    objects = ["unit_%d.o" % unit for unit in range(COMPILE_UNITS)]
    link_us = run_gcc(
        ["gcc", "-O2", "-o", "scratch-bin"] + objects + ["main.c"], directory=directory, env=env
    )
    binary = directory / "scratch-bin"
    ran = subprocess.run(
        [str(binary)],
        cwd=directory,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        check=False,
    )
    if ran.returncode != 0:
        raise SystemExit("scratch-bin exited %s" % ran.returncode)
    text = ran.stdout.strip()
    if not text.isdigit():
        raise SystemExit("scratch-bin printed no checksum")
    after = rusage_now()
    p99, slowest = p99_max(cc_us)
    payload = rusage_delta(before, after)
    payload.update(
        {
            "generate_s": generate_s,
            "cc_wall_s": cc_wall_s,
            "link_s": link_us / 1e6,
            "op_p99_us": p99,
            "op_max_us": slowest,
            "files": COMPILE_UNITS,
            "checksum": int(text),
        }
    )
    return payload


def run_sequential(directory):
    chunk = b"\x5a" * SEQ_CHUNK
    before = rusage_now()
    write_us = []
    read_us = []
    unlink_us = []
    write_s = 0.0
    read_s = 0.0
    unlink_s = 0.0
    checksum = 0
    paths = []
    phase = time.monotonic()
    for number in range(SEQ_FILES):
        path = directory / ("seq-%02d.bin" % number)
        paths.append(path)
        fd = os.open(path, os.O_CREAT | os.O_WRONLY | os.O_TRUNC, 0o644)
        try:
            left = SEQ_BYTES
            while left:
                piece = chunk if left >= len(chunk) else chunk[:left]
                start = time.monotonic()
                write_full(fd, piece)
                write_us.append(us_since(start))
                left -= len(piece)
        finally:
            os.close(fd)
    write_s = time.monotonic() - phase
    phase = time.monotonic()
    for path in paths:
        fd = os.open(path, os.O_RDONLY)
        try:
            while True:
                start = time.monotonic()
                data = os.read(fd, SEQ_CHUNK)
                if not data:
                    break
                read_us.append(us_since(start))
                checksum += data[0] + data[-1] + len(data)
        finally:
            os.close(fd)
    read_s = time.monotonic() - phase
    phase = time.monotonic()
    for path in paths:
        start = time.monotonic()
        os.unlink(path)
        unlink_us.append(us_since(start))
    unlink_s = time.monotonic() - phase
    after = rusage_now()
    payload = rusage_delta(before, after)
    write_p99, write_max = p99_max(write_us)
    read_p99, read_max = p99_max(read_us)
    unlink_p99, unlink_max = p99_max(unlink_us)
    total_bytes = SEQ_FILES * SEQ_BYTES
    payload.update(
        {
            "write_s": write_s,
            "read_s": read_s,
            "unlink_s": unlink_s,
            "write_p99_us": write_p99,
            "write_max_us": write_max,
            "read_p99_us": read_p99,
            "read_max_us": read_max,
            "unlink_p99_us": unlink_p99,
            "unlink_max_us": unlink_max,
            "write_mib_s": (total_bytes / (1024 * 1024)) / write_s if write_s else 0.0,
            "bytes": total_bytes,
            "checksum": checksum,
        }
    )
    return payload


def run_random(directory):
    blob = b"\xa5" * RANDOM_BYTES
    names = ["r%04d.bin" % number for number in range(RANDOM_FILES)]
    order = names[:]
    random.Random(17).shuffle(order)
    read_order = names[:]
    random.Random(19).shuffle(read_order)
    unlink_order = names[:]
    random.Random(23).shuffle(unlink_order)
    before = rusage_now()
    create_us = []
    read_us = []
    unlink_us = []
    checksum = 0
    phase = time.monotonic()
    for name in order:
        start = time.monotonic()
        fd = os.open(directory / name, os.O_CREAT | os.O_WRONLY | os.O_TRUNC, 0o644)
        try:
            write_full(fd, blob)
        finally:
            os.close(fd)
        create_us.append(us_since(start))
    create_s = time.monotonic() - phase
    phase = time.monotonic()
    for name in read_order:
        start = time.monotonic()
        fd = os.open(directory / name, os.O_RDONLY)
        try:
            data = os.read(fd, RANDOM_BYTES + 1)
        finally:
            os.close(fd)
        read_us.append(us_since(start))
        if len(data) != RANDOM_BYTES:
            raise SystemExit("short read of %s" % name)
        checksum += data[0] + data[-1]
    read_s = time.monotonic() - phase
    phase = time.monotonic()
    for name in unlink_order:
        start = time.monotonic()
        os.unlink(directory / name)
        unlink_us.append(us_since(start))
    unlink_s = time.monotonic() - phase
    after = rusage_now()
    payload = rusage_delta(before, after)
    create_p99, create_max = p99_max(create_us)
    read_p99, read_max = p99_max(read_us)
    unlink_p99, unlink_max = p99_max(unlink_us)
    payload.update(
        {
            "create_s": create_s,
            "read_s": read_s,
            "unlink_s": unlink_s,
            "create_p99_us": create_p99,
            "create_max_us": create_max,
            "read_p99_us": read_p99,
            "read_max_us": read_max,
            "unlink_p99_us": unlink_p99,
            "unlink_max_us": unlink_max,
            "files": RANDOM_FILES,
            "checksum": checksum,
        }
    )
    return payload


def main():
    if len(sys.argv) != 3 or sys.argv[1] not in ("compile", "sequential", "random"):
        raise SystemExit("usage: workloads.py compile|sequential|random DIR")
    phase, directory = sys.argv[1], Path(sys.argv[2])
    directory.mkdir(parents=True, exist_ok=True)
    runners = {
        "compile": run_compile,
        "sequential": run_sequential,
        "random": run_random,
    }
    emit(runners[phase](directory))


if __name__ == "__main__":
    main()
