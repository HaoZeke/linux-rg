#!/usr/bin/env python3
"""Scientific Python workloads from EESSI SciPy-bundle for THP measurements.

Usage: workloads.py <warm|sparse|fft|pandas>

Prints one JSON line with compute_s (the timed numerical loop) and a checksum
so the compiler or runtime cannot elide the calculation.
"""

import json
import os
import sys
import time


def run_sparse(warm=False):
    import numpy as np
    import scipy.sparse

    rows = 20000 if warm else 4000000
    cols = 100000 if warm else 32000000
    k = 4
    iters = 2 if warm else 10
    nnz = rows * k

    rng = np.random.default_rng(7)
    indptr = np.arange(0, nnz + 1, k, dtype=np.int32)
    indices = rng.integers(0, cols, size=nnz, dtype=np.int32)
    data = rng.standard_normal(nnz, dtype=np.float64)
    vec = rng.standard_normal(cols, dtype=np.float64)
    mat = scipy.sparse.csr_matrix(
        (data, indices, indptr), shape=(rows, cols), copy=False
    )

    start = time.monotonic()
    for _ in range(iters):
        out = mat @ vec
        out *= 1e-6
        vec[:rows] += out
    elapsed = time.monotonic() - start
    return {"compute_s": elapsed, "checksum": float(vec[:rows].sum())}


def run_fft(warm=False):
    import numpy as np
    import scipy.fft

    shape = (32, 32, 32) if warm else (256, 256, 256)
    iters = 1 if warm else 4
    workers = os.cpu_count() or 4

    rng = np.random.default_rng(11)
    arr = rng.standard_normal(shape, dtype=np.float64)

    start = time.monotonic()
    for _ in range(iters):
        freq = scipy.fft.rfftn(arr, workers=workers)
        arr = scipy.fft.irfftn(freq, s=shape, workers=workers)
    elapsed = time.monotonic() - start
    return {"compute_s": elapsed, "checksum": float(arr.ravel()[::4096].sum())}


def run_pandas(warm=False):
    import numpy as np
    import pandas as pd

    rows = 50000 if warm else 4000000
    groups = 10000 if warm else 1000000
    iters = 1 if warm else 2

    rng = np.random.default_rng(13)
    df = pd.DataFrame(
        {
            "key": rng.integers(0, groups, size=rows, dtype=np.int64),
            "val": rng.standard_normal(rows, dtype=np.float64),
        }
    )
    lookup = pd.DataFrame(
        {
            "key": np.arange(groups, dtype=np.int64),
            "weight": rng.standard_normal(groups, dtype=np.float64),
        }
    )

    total = 0.0
    start = time.monotonic()
    for _ in range(iters):
        agg = df.groupby("key", sort=False)["val"].agg(["mean", "sum", "count"])
        joined = df.merge(lookup, on="key", how="left")
        total += float(agg["sum"].sum() + joined["weight"].sum())
    elapsed = time.monotonic() - start
    return {"compute_s": elapsed, "checksum": total}


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: workloads.py <warm|sparse|fft|pandas>")
    kind = sys.argv[1]
    if kind == "warm":
        import scipy.stats  # noqa: F401

        run_sparse(warm=True)
        run_fft(warm=True)
        run_pandas(warm=True)
        print(json.dumps({"warm": True}))
        return
    runners = {
        "sparse": run_sparse,
        "fft": run_fft,
        "pandas": run_pandas,
    }
    if kind not in runners:
        sys.exit(f"unknown workload: {kind}")
    print(json.dumps(runners[kind]()))


if __name__ == "__main__":
    main()
