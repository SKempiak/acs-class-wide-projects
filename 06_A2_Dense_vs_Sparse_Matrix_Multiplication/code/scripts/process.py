#!/usr/bin/env python3
"""process.py — reduce data/raw/<experiment>/<run>/raw.csv into data/processed/*.csv (stdlib only).

For every experiment the NEWEST run directory is used (override with A2_RUN_<EXPERIMENT>=<dir>).
Statistics: median and interquartile range (q25, q75; linear interpolation, the same definition
as 00_common/code/tools/summarize) over the interleaved repetitions of a configuration.

Outputs (column names are the report's interface; keep them stable):
  probes.csv          kind,kernel,threads,value_{median,q25,q75},ghz_median,n
  roofs.csv           threads,peak_gflops,bw_read_gbs,bw_triad_gbs,ridge_read,ridge_triad
  baseline.csv        one row per (op,variant,layout,n,density,tile), speedup_vs_scalar
  baseline_tiles.csv  CSR tile sweep pivoted: density, t_<tile>_ms, gflops_<tile>
  schedule.csv        gen,density,threads,sched,chunk,time_ms_*,speedup_vs_1t,imb_static
  scaling.csv         kernel,density,threads,time_ms_*,gflops_*,speedup_vs_scalar1t,
                      speedup_vs_self1t,ghz_median
  scaling_decomp.csv  kernel family x density: simd-only, threads-only (8T), combined (8T)
  breakeven.csv       tag,gen,density_req,density,threads,t_dense_ms,t_csr_ms(best tile),
                      best_tile,ratio(dense/csr),gflops*,conv_ms,amortize_n,...
  crossover.csv       tag,gen,threads,crossover_density(%),crossover_with_conv(%)
  roofline.csv        threads,kind,density,gflops,ai_model_best,ai_model_worst,ai_measured
  working_set.csv     kernel,n,ws_bytes,time_ms_*,gflops_*,ipc,llc_miss_per_kflop,ai_measured
  pitfall.csv         variant,layout,density,threads,time_ms_*,gflops_*,llc_miss,slowdown_vs_row_simd
  perf_check.csv      kernel,n: perf stat whole-process counts per call vs in-process medians
  tests.csv           kind,name,passed,total (parsed from validate.txt)
  dense8t.csv         tag,threads: follow-up tiled-dense run (time, GFLOP/s, GHz, GFLOP/s per GHz)
  noise.csv           family,threads: median / p90 relative IQR of the break-even sweep (%)
  provenance.csv      experiment,run
"""
import csv
import glob
import math
import os
import sys
from collections import defaultdict

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DATA = os.environ.get("DATA", os.path.join(ROOT, "data"))
RAW = os.path.join(DATA, "raw")
PROC = os.path.join(DATA, "processed")


# ----------------------------------------------------------------- helpers
def pct(v, p):
    v = sorted(v)
    if not v:
        return float("nan")
    if len(v) == 1:
        return v[0]
    idx = p * (len(v) - 1)
    lo = int(idx)
    if lo + 1 >= len(v):
        return v[-1]
    return v[lo] + (idx - lo) * (v[lo + 1] - v[lo])


def stats(v):
    return pct(v, 0.5), pct(v, 0.25), pct(v, 0.75)


def fnum(x):
    try:
        return float(x)
    except (TypeError, ValueError):
        return float("nan")


def latest_run(exp):
    override = os.environ.get("A2_RUN_" + exp.upper())
    if override:
        return os.path.join(RAW, exp, override)
    runs = sorted(d for d in glob.glob(os.path.join(RAW, exp, "*")) if os.path.isdir(d))
    return runs[-1] if runs else None


def load(exp):
    d = latest_run(exp)
    if not d or not os.path.exists(os.path.join(d, "raw.csv")):
        return None, []
    with open(os.path.join(d, "raw.csv")) as f:
        rows = list(csv.DictReader(f))
    return os.path.basename(d), rows


def write(name, header, rows):
    os.makedirs(PROC, exist_ok=True)
    path = os.path.join(PROC, name + ".csv")
    with open(path, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(header)
        for r in rows:
            w.writerow([fmt(x) for x in r])
    print(f"  wrote {os.path.relpath(path, ROOT)} ({len(rows)} rows)")


def fmt(x):
    if isinstance(x, float):
        if math.isnan(x):
            return "nan"
        if math.isinf(x):
            return "inf"
        return f"{x:.6g}"
    return x


def group(rows, keys):
    g = defaultdict(list)
    for r in rows:
        g[tuple(r[k] for k in keys)].append(r)
    return g


def tstats(rs, col="time_s", scale=1e3):
    return stats([fnum(r[col]) * scale for r in rs])


def dkey(d):
    """density_req as written by the bench (%g) -> canonical float"""
    return float(d)


provenance = []


# ----------------------------------------------------------------- probes / roofs
def do_probes():
    run, rows = load("probes")
    if not rows:
        return {}
    provenance.append(("probes", run))
    out = []
    g = group(rows, ["kind", "kernel", "threads"])
    for (kind, kern, t), rs in sorted(g.items(), key=lambda kv: (kv[0][0], kv[0][1], int(kv[0][2]))):
        m, q1, q3 = stats([fnum(r["value"]) for r in rs])
        out.append([kind, kern, int(t), m, q1, q3, pct([fnum(r["ghz"]) for r in rs], 0.5), len(rs)])
    write("probes", ["kind", "kernel", "threads", "value_median", "value_q25", "value_q75", "ghz_median", "n"], out)
    roofs = {}
    for r in out:
        roofs.setdefault(r[2], {})[r[1]] = r[3]
    rr = []
    for t in sorted(roofs):
        p, br, bt = roofs[t].get("fma12"), roofs[t].get("read"), roofs[t].get("triad")
        bl = roofs[t].get("read_l3", float("nan"))
        rr.append([t, p, br, bt, p / br if p and br else float("nan"), p / bt if p and bt else float("nan"),
                   bl, p / bl if p and bl == bl else float("nan")])
    write("roofs", ["threads", "peak_gflops", "bw_read_gbs", "bw_triad_gbs", "ridge_read", "ridge_triad",
                    "bw_l3_read_gbs", "ridge_l3"], rr)
    return {r[0]: r for r in rr}


# ----------------------------------------------------------------- baseline
def do_baseline():
    run, rows = load("baseline")
    if not rows:
        return
    provenance.append(("baseline", run))
    g = group(rows, ["op", "variant", "layout", "M", "density_req", "tile"])
    med = {}
    out = []
    for k, rs in g.items():
        t = tstats(rs)
        gu = stats([fnum(r["gflops_useful"]) for r in rs])
        gd = stats([fnum(r["gflops_dense"]) for r in rs])
        med[k] = (t, gu, gd, pct([fnum(r["ghz"]) for r in rs], 0.5), rs[0]["density"], rs[0]["nnz"])
    for k in sorted(med, key=lambda k: (k[0], int(k[3]), dkey(k[4]), k[1], int(k[5]))):
        op, var, lay, n, d, tile = k
        t, gu, gd, ghz, dens, nnz = med[k]
        sk = (op, "scalar", lay, n, d, "0")
        sp = med[sk][0][0] / t[0] if sk in med else float("nan")
        label = var if op == "dense" else (var if var == "scalar" else f"simd-{'full' if tile == '0' else tile}")
        out.append([op, var, label, int(n), dkey(d), float(dens), int(nnz), int(tile), *t, *gu, gd[0], ghz, sp])
    write("baseline", ["op", "variant", "label", "n", "density_req", "density", "nnz", "tile",
                       "time_ms_median", "time_ms_q25", "time_ms_q75", "gflops_median", "gflops_q25", "gflops_q75",
                       "gflops_dense_median", "ghz_median", "speedup_vs_scalar"], out)
    hdr = ["op", "variant", "label", "n", "density_req", "density", "nnz", "tile",
           "time_ms_median", "time_ms_q25", "time_ms_q75", "gflops_median", "gflops_q25", "gflops_q75",
           "gflops_dense_median", "ghz_median", "speedup_vs_scalar"]
    write("baseline_csr", hdr, [r for r in out if r[0] == "csr"])
    # tile sweep pivot (CSR simd only)
    piv = []
    dens = sorted({r[4] for r in out if r[0] == "csr"})
    for d in dens:
        row = [d]
        for tile in (8, 16, 32, 64, 0):
            m = [r for r in out if r[0] == "csr" and r[1] == "simd" and r[4] == d and r[7] == tile]
            row += [m[0][8], m[0][11]] if m else [float("nan")] * 2
        sc = [r for r in out if r[0] == "csr" and r[1] == "scalar" and r[4] == d]
        row += [sc[0][8], sc[0][11]] if sc else [float("nan")] * 2
        piv.append(row)
    hdr = ["density_req"]
    for tile in ("8", "16", "32", "64", "full", "scalar"):
        hdr += [f"t_{tile}_ms", f"gflops_{tile}"]
    write("baseline_tiles", hdr, piv)


# ----------------------------------------------------------------- schedule
def do_schedule():
    run, rows = load("schedule")
    if not rows:
        return
    provenance.append(("schedule", run))
    g = group(rows, ["gen", "density_req", "threads", "sched", "chunk"])
    t1 = {}
    for (gen, d, t, s, c), rs in g.items():
        if t == "1":
            t1[(gen, d)] = tstats(rs)[0]
    out = []
    for k in sorted(g, key=lambda k: (k[0], dkey(k[1]), int(k[2]), k[3], int(k[4]))):
        gen, d, t, s, c = k
        rs = g[k]
        tm = tstats(rs)
        label = "static" if s == "static" else f"dynamic-{c}"
        out.append([gen, dkey(d), int(t), s, int(c), label, *tm, t1.get((gen, d), float("nan")) / tm[0],
                    fnum(rs[0]["imb_static"]), int(rs[0]["rowmax"]), int(rs[0]["nnz"]),
                    pct([fnum(r["gflops_useful"]) for r in rs], 0.5)])
    write("schedule", ["gen", "density_req", "threads", "sched", "chunk", "label", "time_ms_median", "time_ms_q25",
                       "time_ms_q75", "speedup_vs_1t", "imb_static", "rowmax", "nnz", "gflops_median"], out)


# ----------------------------------------------------------------- scaling
def kernel_name(r):
    if r["op"] == "dense":
        return "dense-" + r["variant"]
    return "csr-" + r["variant"]


def do_scaling():
    run, rows = load("scaling")
    if not rows:
        return
    provenance.append(("scaling", run))
    for r in rows:
        r["kernel"] = kernel_name(r)
        if r["op"] == "dense":
            r["density_req"] = "1"
    g = group(rows, ["kernel", "density_req", "threads"])
    med = {k: tstats(v) for k, v in g.items()}
    gfs = {k: stats([fnum(r["gflops_useful"]) for r in v]) for k, v in g.items()}
    ghz = {k: pct([fnum(r["ghz"]) for r in v], 0.5) for k, v in g.items()}
    src = {k: "scaling" for k in g}
    if DENSE_FOLLOWUP_STATS:
        # A2_02: the tiled-dense points come from the pooled follow-up runs (dense8t), which interleave
        # thread counts; the scaling run's tiled-dense rows are superseded (no 9T in the follow-up)
        for k in [k for k in g if k[0] == "dense-tiled"]:
            del med[k], gfs[k], ghz[k], src[k]
        for t, (tm, gf, gh) in DENSE_FOLLOWUP_STATS.items():
            k = ("dense-tiled", "1", t)
            med[k], gfs[k], ghz[k], src[k] = tm, gf, gh, "dense8t"
    out = []
    for k in sorted(med, key=lambda k: (k[0], dkey(k[1]), int(k[2]))):
        kern, d, t = k
        fam = kern.split("-")[0]
        base = (fam + "-scalar", d, "1")
        self1 = (kern, d, "1")
        tm = med[k]
        out.append([kern, fam, dkey(d), int(t), *tm, *gfs[k], med[base][0] / tm[0] if base in med else float("nan"),
                    med[self1][0] / tm[0] if self1 in med else float("nan"), ghz[k], src[k]])
    write("scaling", ["kernel", "family", "density_req", "threads", "time_ms_median", "time_ms_q25", "time_ms_q75",
                      "gflops_median", "gflops_q25", "gflops_q75", "speedup_vs_scalar1t", "speedup_vs_self1t",
                      "ghz_median", "source"], out)
    # the superseded scaling-run tiled-dense values, kept for the discrepancy table (A2_02)
    old = []
    for k in sorted([k for k in g if k[0] == "dense-tiled"], key=lambda k: int(k[2])):
        old.append([int(k[2]), *tstats(g[k]), *stats([fnum(r["gflops_useful"]) for r in g[k]]),
                    pct([fnum(r["ghz"]) for r in g[k]], 0.5)])
    write("scaling_tiled_old", ["threads", "time_ms_median", "time_ms_q25", "time_ms_q75", "gflops_median",
                                "gflops_q25", "gflops_q75", "ghz_median"], old)
    # decomposition at 8 threads: SIMD-only, threads-only, combined (vs scalar 1T of the family)
    dec = []
    simd_name = {"dense": ["dense-simd", "dense-tiled"], "csr": ["csr-simd"]}
    for fam in ("dense", "csr"):
        for d in sorted({k[1] for k in med if k[0].startswith(fam)}, key=dkey):
            s1 = med.get((fam + "-scalar", d, "1"))
            s8 = med.get((fam + "-scalar", d, "8"))
            for sk in simd_name[fam]:
                v1 = med.get((sk, d, "1"))
                v8 = med.get((sk, d, "8"))
                if not (s1 and s8 and v1 and v8):
                    continue
                simd_only, thr_only, comb = s1[0] / v1[0], s1[0] / s8[0], s1[0] / v8[0]
                dec.append([fam, sk, dkey(d), simd_only, thr_only, comb, simd_only * thr_only, v1[0] / v8[0]])
    write("scaling_decomp", ["family", "kernel", "density_req", "simd_only", "threads_only_8t", "combined_8t",
                             "product", "simd_thread_scaling_8t"], dec)


# ----------------------------------------------------------------- break-even, roofline
def ai_models(M, N, K, nnz):
    """bytes moved per multiply for CSR-SpMM (float32 values, int32 indices) and dense GEMM.
    C traffic counts the write-allocate read: 8 B per element of C."""
    idx = 8.0 * nnz + 4.0 * (M + 1)
    best = idx + 4.0 * K * N + 8.0 * M * N         # every B row loaded from DRAM once
    worst = idx + 4.0 * nnz * N + 8.0 * M * N      # every nonzero re-loads its B row
    fl = 2.0 * nnz * N
    dense_bytes = 4.0 * M * K + 4.0 * K * N + 8.0 * M * N
    return fl / best if best else float("nan"), fl / worst if worst else float("nan"), 2.0 * M * N * K / dense_bytes


def interp_cross(points):
    """points: [(density, ratio=t_csr/t_dense)] sorted by density. Linear interpolation of
    log(ratio) against log(density) at the first sign change of log(ratio)."""
    pts = [(d, r) for d, r in points if d > 0 and r > 0 and not math.isnan(r)]
    for (d0, r0), (d1, r1) in zip(pts, pts[1:]):
        l0, l1 = math.log(r0), math.log(r1)
        if l0 <= 0 < l1 or l0 < 0 <= l1:
            x0, x1 = math.log(d0), math.log(d1)
            return math.exp(x0 + (0 - l0) * (x1 - x0) / (l1 - l0))
    if pts and all(r < 1 for _, r in pts):
        return float("inf")     # sparse wins everywhere measured
    if pts and all(r > 1 for _, r in pts):
        return 0.0              # dense wins everywhere measured
    return float("nan")


def do_breakeven(roofs):
    run, rows = load("breakeven")
    if not rows:
        return
    provenance.append(("breakeven", run))
    g = group(rows, ["tag", "gen", "density_req", "threads", "op", "tile"])
    out = []
    keys = sorted({(k[0], k[1], k[2], k[3]) for k in g}, key=lambda k: (k[0], k[1], int(k[3]), dkey(k[2])))
    roof_rows = []
    for tag, gen, d, t in keys:
        dense = g.get((tag, gen, d, t, "dense", "0"))
        csrs = {k[5]: v for k, v in g.items() if k[:5] == (tag, gen, d, t, "csr")}
        if not dense or not csrs:
            continue
        td = tstats(dense)
        best_tile, best = min(((tl, tstats(v)) for tl, v in csrs.items()), key=lambda x: x[1][0])
        rs = csrs[best_tile]
        r0 = rs[0]
        M, N, K, nnz = int(r0["M"]), int(r0["N"]), int(r0["K"]), int(r0["nnz"])
        conv = tstats(rs, "conv_s")
        gu = stats([fnum(r["gflops_useful"]) for r in rs])
        gd_csr = pct([fnum(r["gflops_dense"]) for r in rs], 0.5)
        gd_dense = pct([fnum(r["gflops_dense"]) for r in dense], 0.5)
        gu_dense = pct([fnum(r["gflops_useful"]) for r in dense], 0.5)
        ratio = td[0] / best[0]
        gain = td[0] - best[0]
        amort = conv[0] / gain if gain > 0 else float("inf")
        ai_b, ai_w, ai_d = ai_models(M, N, K, nnz)
        T = int(t)
        lm = pct([fnum(r["llc_miss"]) for r in rs], 0.5)
        ai_meas = 2.0 * nnz * N / (64.0 * lm * T) if lm and lm > 0 else float("nan")
        lmd = pct([fnum(r["llc_miss"]) for r in dense], 0.5)
        ai_meas_d = 2.0 * M * N * K / (64.0 * lmd * T) if lmd and lmd > 0 else float("nan")
        other = [tl for tl in csrs if tl != best_tile]
        t_other = tstats(csrs[other[0]])[0] if other else float("nan")
        out.append([tag, gen, dkey(d), float(r0["density"]), T, M, N, K, nnz, *td, *best, int(best_tile), t_other,
                    ratio, gu_dense, gd_dense, *gu, gd_csr, *conv, conv[0] / best[0], amort,
                    fnum(r0["imb_static"]), int(r0["rowmax"]), ai_b, ai_w, ai_meas, ai_d, ai_meas_d,
                    pct([fnum(r["ghz"]) for r in rs], 0.5), pct([fnum(r["ghz"]) for r in dense], 0.5)])
        if tag == "sq" and gen == "uniform":
            roof_rows.append([T, "csr", dkey(d), gu[0], ai_b, ai_w, ai_meas])
            roof_rows.append([T, "dense", dkey(d), gd_dense, ai_d, ai_d, ai_meas_d])
    hdr = ["tag", "gen", "density_req", "density", "threads", "M", "N", "K", "nnz",
           "t_dense_ms", "t_dense_q25", "t_dense_q75", "t_csr_ms", "t_csr_q25", "t_csr_q75", "best_tile",
           "t_csr_other_tile_ms", "ratio_dense_over_csr", "gflops_useful_dense", "gflops_dense_dense",
           "gflops_useful_csr", "gflops_useful_csr_q25", "gflops_useful_csr_q75", "gflops_dense_csr",
           "conv_ms", "conv_q25", "conv_q75", "conv_over_spmm", "amortize_n", "imb_static", "rowmax",
           "ai_csr_best", "ai_csr_worst", "ai_csr_measured", "ai_dense_model", "ai_dense_measured",
           "ghz_csr", "ghz_dense"]
    write("breakeven", hdr, out)
    # crossovers
    cx = []
    by = defaultdict(list)
    for r in out:
        by[(r[0], r[1], r[4])].append(r)
    for (tag, gen, T), rs in sorted(by.items()):
        rs.sort(key=lambda r: r[3])
        pts = [(r[3], r[12] / r[9]) for r in rs]                       # t_csr / t_dense
        ptsc = [(r[3], (r[12] + r[24]) / r[9]) for r in rs]            # (conv + t_csr) / t_dense
        c1, c2 = interp_cross(pts), interp_cross(ptsc)
        # sensitivity (A2_02): same CSR times, dense time replaced by the pooled follow-up median
        # (square 2048^3 only; the follow-up did not cover the N=256 shape)
        c3 = float("nan")
        if tag == "sq" and T in DENSE_FOLLOWUP:
            c3 = interp_cross([(r[3], r[12] / DENSE_FOLLOWUP[T]) for r in rs])
        cx.append([tag, gen, T, 100 * c1 if not math.isinf(c1) else c1, 100 * c2 if not math.isinf(c2) else c2,
                   min(r[17] for r in rs), max(r[17] for r in rs), 100 * c3 if not math.isinf(c3) else c3,
                   DENSE_FOLLOWUP.get(T, float("nan")) if tag == "sq" else float("nan"),
                   pct([r[9] for r in rs], 0.5)])
    write("crossover", ["tag", "gen", "threads", "crossover_pct", "crossover_with_conv_pct", "min_ratio", "max_ratio",
                        "crossover_followup_dense_pct", "t_dense_followup_ms", "t_dense_breakeven_ms"], cx)
    # roofline points + the roofs used for them
    rl = []
    for r in roof_rows:
        T = r[0]
        roof = roofs.get(T) or roofs.get(8 if T > 1 else 1)
        bw = roof[2] if roof else float("nan")
        pk = roof[1] if roof else float("nan")
        bound_best = min(pk, bw * r[4]) if roof else float("nan")
        bound_worst = min(pk, bw * r[5]) if roof else float("nan")
        rl.append(r + [pk, bw, bound_best, bound_worst, r[3] / bound_best if bound_best else float("nan")])
    write("roofline", ["threads", "kind", "density_req", "gflops", "ai_model_best", "ai_model_worst", "ai_measured",
                       "peak_gflops", "bw_read_gbs", "attainable_best", "attainable_worst", "frac_of_attainable_best"], rl)


# ----------------------------------------------------------------- working set
def do_working_set():
    run, rows = load("working_set")
    if not rows:
        return
    provenance.append(("working_set", run))
    rows = [r for r in rows if r["tag"] == "ws"]
    for r in rows:
        r["kernel"] = kernel_name(r)
    g = group(rows, ["kernel", "M"])
    g_ws = g
    out = []
    for k in sorted(g, key=lambda k: (k[0], int(k[1]))):
        rs = g[k]
        n = int(k[1])
        r0 = rs[0]
        nnz, N, K = int(r0["nnz"]), int(r0["N"]), int(r0["K"])
        if k[0].startswith("dense"):
            ws = 4.0 * 3 * n * n
            flops = 2.0 * n ** 3
        else:
            ws = 8.0 * nnz + 4.0 * (n + 1) + 4.0 * K * N + 4.0 * n * N
            flops = 2.0 * nnz * N
        tm = tstats(rs)
        gf = stats([fnum(r["gflops_useful"]) for r in rs])
        cyc = pct([fnum(r["cycles"]) for r in rs], 0.5)
        ins = pct([fnum(r["instr"]) for r in rs], 0.5)
        lr = pct([fnum(r["llc_ref"]) for r in rs], 0.5)
        lm = pct([fnum(r["llc_miss"]) for r in rs], 0.5)
        out.append([k[0], n, ws, ws / 2 ** 20, *tm, *gf, pct([fnum(r["ghz"]) for r in rs], 0.5),
                    ins / cyc if cyc else float("nan"), lr * 1e3 / flops, lm * 1e3 / flops,
                    flops / (64 * lm) if lm > 0 else float("inf"), flops / cyc if cyc else float("nan")])
    # perf stat cross-check: whole-process counts / (timed calls + 1 warm-up call) vs in-process medians
    pc = []
    d = latest_run("working_set")
    for f in sorted(glob.glob(os.path.join(d, "perf_*.txt"))):
        v, n = os.path.basename(f)[5:-4].split("_")
        ev = {}
        for line in open(f):
            parts = line.strip().split(",")
            if len(parts) > 3 and parts[0] and not line.startswith("#"):
                ev[parts[2].split(":")[0]] = fnum(parts[0])
        rows_b = list(csv.DictReader(open(f[:-4] + ".csv")))
        calls = int(rows_b[0]["iters"]) + 1
        ref = [r for r in out if r[0] == "dense-" + v and r[1] == int(n)]
        if not ref:
            continue
        g = g_ws[("dense-" + v, n)]
        ins = pct([fnum(r["instr"]) for r in g], 0.5)
        lr = pct([fnum(r["llc_ref"]) for r in g], 0.5)
        lm = pct([fnum(r["llc_miss"]) for r in g], 0.5)
        pc.append(["dense-" + v, int(n), calls, ev.get("instructions", 0) / calls, ins,
                   ev.get("instructions", 0) / calls / ins, ev.get("LLC-loads", 0) / calls, lr,
                   ev.get("LLC-load-misses", 0) / calls, lm])
    write("perf_check", ["kernel", "n", "calls", "perf_instr_per_call", "inproc_instr", "instr_ratio",
                         "perf_llc_loads_per_call", "inproc_llc_ref", "perf_llc_load_misses_per_call",
                         "inproc_llc_miss"], pc)
    write("working_set", ["kernel", "n", "ws_bytes", "ws_mib", "time_ms_median", "time_ms_q25", "time_ms_q75",
                          "gflops_median", "gflops_q25", "gflops_q75", "ghz_median", "ipc", "llc_ref_per_kflop",
                          "llc_miss_per_kflop", "ai_measured", "flop_per_cycle"], out)


# ----------------------------------------------------------------- pitfall
def do_pitfall():
    run, rows = load("pitfall")
    if not rows:
        return
    provenance.append(("pitfall", run))
    g = group(rows, ["variant", "layout", "density_req", "threads"])
    med = {k: tstats(v) for k, v in g.items()}
    out = []
    for k in sorted(g, key=lambda k: (int(k[3]), dkey(k[2]), k[1] == "col", k[0])):
        v, lay, d, t = k
        rs = g[k]
        tm = med[k]
        ref = med.get(("simd", "row", d, t))
        nnz, N = int(rs[0]["nnz"]), int(rs[0]["N"])
        lm = pct([fnum(r["llc_miss"]) for r in rs], 0.5)
        lr = pct([fnum(r["llc_ref"]) for r in rs], 0.5)
        ins = pct([fnum(r["instr"]) for r in rs], 0.5)
        cyc = pct([fnum(r["cycles"]) for r in rs], 0.5)
        label = f"{'row' if lay == 'row' else 'col'}-{v}"
        out.append([label, v, lay, dkey(d), int(t), nnz, *tm, *stats([fnum(r["gflops_useful"]) for r in rs]),
                    tm[0] / ref[0] if ref else float("nan"), lr / nnz / N * 1e3, lm / nnz / N * 1e3,
                    ins / cyc if cyc else float("nan"), pct([fnum(r["ghz"]) for r in rs], 0.5)])
    write("pitfall", ["label", "variant", "layout", "density_req", "threads", "nnz", "time_ms_median", "time_ms_q25",
                      "time_ms_q75", "gflops_median", "gflops_q25", "gflops_q75", "slowdown_vs_row_simd",
                      "llc_ref_per_kfma", "llc_miss_per_kfma", "ipc_master", "ghz_median"], out)


# ----------------------------------------------------------------- make test
def do_tests():
    import re
    d = latest_run("tests")
    if not d or not os.path.exists(os.path.join(d, "validate.txt")):
        return
    provenance.append(("tests", os.path.basename(d)))
    txt = open(os.path.join(d, "validate.txt")).read()
    out = []
    for m in re.finditer(r"^  (\S.*?)\s+(\d+) / (\d+)\s+(ok|FAIL)$", txt, re.M):
        name = m.group(1).strip()
        key = ("generators" if name.startswith("generators") else "csr_struct" if name.startswith("CSR conv")
               else "dense" if name.startswith("dense") else "sparse" if name.startswith("CSR scalar") else "other")
        out.append(["suite", key, int(m.group(2)), int(m.group(3))])
    for name, key in (("total", r"^mmtest:\s+TOTAL: (\d+) / (\d+)"), ("asan", r"^asan\+ubsan:\s+TOTAL: (\d+) / (\d+)"),
                      ("tsan", r"^tsan:\s+(\d+) / (\d+)"), ("smoke", r"^smoke runs:\s+(\d+) / (\d+)")):
        m = re.search(key, txt, re.M)
        if m:
            out.append([name, name, int(m.group(1)), int(m.group(2))])
    m = re.search(r"(\d+) reports on the kernels, (\d+) on the race-free control", txt)
    if m:
        out.append(["tsan_reports", "kernels", int(m.group(1)), 0])
        out.append(["tsan_reports", "control", int(m.group(2)), 0])
    m = re.search(r"worst observed error / bound: (\S+)", txt)
    if m:
        out.append(["worst_ratio", "worst", m.group(1), 0])
    m = re.search(r"check-scalar: ok \(no packed FP arithmetic; (\d+) scalar", txt)
    if m:
        out.append(["check_scalar", "vfmaddss", int(m.group(1)), 0])
    out.append(["all_passed", "all", 1 if "ALL CHECKS PASSED" in txt else 0, 0])
    write("tests", ["kind", "name", "passed", "total"], out)


def sibling_busy(rawdir, rows):
    """Per row of raw.csv: mean busy fraction of the SMT siblings (cpu+10) of the CPUs the row's OpenMP
    threads ran on, from the /proc/stat snapshots bs() takes around each call (NaN if absent)."""
    path = os.path.join(rawdir, "procstat.csv")
    res = [float("nan")] * len(rows)
    if not os.path.exists(path):
        return res
    snap = defaultdict(dict)
    for r in csv.DictReader(open(path)):
        # bs() labels a snapshot with the line count of raw.csv before the call, which includes the
        # header once the first row is written: 0 -> data row 0, n >= 2 -> data row n - 1.
        n = int(r["row"])
        snap[(0 if n == 0 else n - 1, r["phase"])][r["cpu"]] = (int(r["busy_ticks"]), int(r["idle_ticks"]))
    for i, row in enumerate(rows):
        pre, post = snap.get((i, "pre")), snap.get((i, "post"))
        if not pre or not post:
            continue
        fr = []
        for c in {int(x) for x in row["cpus"].split("+")}:
            k = "cpu%d" % (c + 10)
            if k in pre and k in post:
                db = post[k][0] - pre[k][0]
                di = post[k][1] - pre[k][1]
                if db + di > 0:
                    fr.append(db / (db + di))
        if fr:
            res[i] = sum(fr) / len(fr)
    return res


DENSE_FOLLOWUP = {}   # threads -> pooled median time (ms) of tiled dense 2048^3 over all dense8t runs
DENSE_FOLLOWUP_STATS = {}   # threads -> (time stats, gflops stats, ghz median)


def load_all(exp):
    """All runs of an experiment, each row tagged with its run directory name (for pooled follow-ups)."""
    rows, runs = [], []
    for d in sorted(x for x in glob.glob(os.path.join(RAW, exp, "*")) if os.path.isdir(x)):
        f = os.path.join(d, "raw.csv")
        if not os.path.exists(f):
            continue
        rs = list(csv.DictReader(open(f)))
        sb = sibling_busy(d, rs)
        for r, b in zip(rs, sb):
            r["run"] = os.path.basename(d)
            r["sib"] = b
        rows += rs
        runs.append(os.path.basename(d))
    return runs, rows


def do_dense8t():
    """Follow-up runs (prompt A2_02): tiled dense, scaling-path vs break-even-path settings, interleaved
    (dense8t), and 8T back to back for ~60 s (sustained). Newer bench rows carry ghz_task (cycles:u over
    master-thread CPU time), oncpu (process CPU time / (threads x wall)) and nivcsw."""
    runs, rows = load_all("dense8t")
    if not rows:
        return
    provenance.append(("dense8t", " ".join(runs)))
    has_task = True

    def f(r, c):
        v = r.get(c)
        return fnum(v) if v not in (None, "") else float("nan")

    def fin(v):      # finite values only (runs 1-2 predate the on-CPU and /proc/stat columns)
        return [x for x in v if not math.isnan(x)] or [float("nan")]
    for r in rows:
        r["gpg"] = fnum(r["gflops_dense"]) / fnum(r["ghz"])
    # per run: all configurations pooled by thread count (A's density and the counter set do not matter,
    # see the x_* configurations), and the pooled value over all runs that the report uses
    pr = []
    for t in ("1", "2", "4", "8"):
        for run in runs + ["all"]:
            rs = [r for r in rows if r["threads"] == t and (run == "all" or r["run"] == run)]
            if not rs:
                continue
            tm = tstats(rs)
            if run == "all":
                DENSE_FOLLOWUP[int(t)] = tm[0]
                DENSE_FOLLOWUP_STATS[t] = (tm, stats([fnum(r["gflops_dense"]) for r in rs]),
                                           pct([fnum(r["ghz"]) for r in rs], 0.5))
            pr.append([run, int(t), len(rs), *tm, *stats([fnum(r["gflops_dense"]) for r in rs]),
                       *stats([fnum(r["ghz"]) for r in rs]), *stats([r["gpg"] for r in rs]),
                       pct(fin([f(r, "oncpu") for r in rs]), 0.5)])
    write("dense8t_runs", ["run", "threads", "samples", "time_ms_median", "time_ms_q25", "time_ms_q75",
                           "gflops_median", "gflops_q25", "gflops_q75", "ghz_median", "ghz_q25", "ghz_q75",
                           "gflops_per_ghz_median", "gflops_per_ghz_q25", "gflops_per_ghz_q75", "oncpu_median"], pr)
    g = group(rows, ["tag", "threads"])
    med = {k: tstats(v) for k, v in g.items()}
    out = []
    for k in sorted(g, key=lambda k: (k[0], int(k[1]))):
        tag, t = k
        rs = g[k]
        clean = [r for r in rs if f(r, "oncpu") >= 0.99]
        self1 = (tag, "1")
        out.append([tag, rs[0]["density_req"], int(t), len(rs), *med[k],
                    *stats([fnum(r["gflops_dense"]) for r in rs]),
                    *stats([fnum(r["ghz"]) for r in rs]),
                    pct(fin([f(r, "ghz_task") for r in rs]), 0.5),
                    *stats([r["gpg"] for r in rs]),
                    pct(fin([f(r, "oncpu") for r in rs]), 0.5), min(fin([f(r, "oncpu") for r in rs])),
                    pct(fin([f(r, "nivcsw") for r in rs]), 0.5), pct(fin([r["sib"] for r in rs]), 0.5), len(clean),
                    pct([fnum(r["gflops_dense"]) for r in clean], 0.5) if clean else float("nan"),
                    med[self1][0] / med[k][0] if self1 in med else float("nan"),
                    (med[k][2] - med[k][1]) / med[k][0] * 100,
                    "/".join(sorted({r["cpus"] for r in rs}))])
    write("dense8t", ["tag", "density_req", "threads", "reps", "time_ms_median", "time_ms_q25", "time_ms_q75",
                      "gflops_median", "gflops_q25", "gflops_q75", "ghz_median", "ghz_q25", "ghz_q75",
                      "ghz_task_median", "gflops_per_ghz_median", "gflops_per_ghz_q25", "gflops_per_ghz_q75",
                      "oncpu_median", "oncpu_min", "nivcsw_median", "sibling_busy_median", "clean_reps", "gflops_clean_median",
                      "speedup_vs_self1t", "rel_iqr_pct", "cpus"], out)
    # per-sample table (for the scatter plot): GFLOP/s vs on-CPU fraction, 8T only
    samp = [[r["run"], r["tag"], int(r["threads"]), fnum(r["gflops_dense"]), fnum(r["ghz"]), f(r, "ghz_task"),
             f(r, "oncpu"), f(r, "nivcsw"), r["gpg"], r["sib"],
             "unknown" if math.isnan(r["sib"]) else ("idle" if r["sib"] == 0 else "busy")]
            for r in rows if r["threads"] == "8"]
    write("dense8t_samples", ["run", "tag", "threads", "gflops", "ghz", "ghz_task", "oncpu", "nivcsw", "gflops_per_ghz",
                              "sibling_busy", "sib_class"], samp)
    # 8T samples split by whether any SMT sibling of the measured cores was busy (runs with procstat only)
    sp = []
    s8 = [r for r in rows if r["threads"] == "8" and not math.isnan(r["sib"])]
    for name, sel in (("siblings_idle", [r for r in s8 if r["sib"] == 0]),
                      ("siblings_busy", [r for r in s8 if r["sib"] > 0])):
        if sel:
            sp.append([name, len(sel), *stats([fnum(r["gflops_dense"]) for r in sel]),
                       pct([fnum(r["ghz"]) for r in sel], 0.5), pct([r["gpg"] for r in sel], 0.5),
                       pct([r["sib"] for r in sel], 0.5)])
    write("dense8t_sib", ["group", "samples", "gflops_median", "gflops_q25", "gflops_q75", "ghz_median",
                          "gflops_per_ghz_median", "sibling_busy_median"], sp)
    # controlled SMT-sibling test
    run3, rows3 = load("smt")
    if rows3:
        provenance.append(("smt", run3))
        sb3 = sibling_busy(latest_run("smt"), rows3)
        for r, b in zip(rows3, sb3):
            r["sib"] = b
        g3 = group(rows3, ["tag"])
        out3 = []
        for k in sorted(g3):
            rs = g3[k]
            out3.append([k[0], len(rs), *tstats(rs), *stats([fnum(r["gflops_dense"]) for r in rs]),
                         pct([fnum(r["ghz"]) for r in rs], 0.5),
                         *stats([fnum(r["gflops_dense"]) / fnum(r["ghz"]) for r in rs]),
                         pct([fnum(r["oncpu"]) for r in rs], 0.5), pct([r["sib"] for r in rs], 0.5)])
        write("smt", ["tag", "reps", "time_ms_median", "time_ms_q25", "time_ms_q75", "gflops_median", "gflops_q25",
                      "gflops_q75", "ghz_median", "gflops_per_ghz_median", "gflops_per_ghz_q25",
                      "gflops_per_ghz_q75", "oncpu_median", "sibling_busy_median"], out3)
    # sustained run
    run2, rows2 = load("sustained")
    if rows2:
        provenance.append(("sustained", run2))
        d = latest_run("sustained")
        temps = list(csv.DictReader(open(os.path.join(d, "temps.csv"))))
        cur = {}
        cf = os.path.join(d, "curfreq.csv")
        if os.path.exists(cf):
            for line in open(cf):
                i, v = line.strip().split(",", 1)
                ks = [float(x) for x in v.split()]
                cur[int(i)] = sum(ks) / len(ks) / 1e6
        out2 = []
        for i, r in enumerate(rows2):
            tm = temps[i] if i < len(temps) else {}
            out2.append([i + 1, fnum(tm.get("t_s", "nan")), fnum(tm.get("pkg_temp_mC", "nan")) / 1000,
                         fnum(r["gflops_dense"]), fnum(r["ghz"]), fnum(r.get("ghz_task", "nan")),
                         fnum(r.get("oncpu", "nan")), fnum(r.get("nivcsw", "nan")), cur.get(i + 1, float("nan")),
                         fnum(r.get("sys_frac", "nan"))])
        write("sustained", ["i", "t_s", "pkg_temp_c", "gflops", "ghz", "ghz_task", "oncpu", "nivcsw", "cur_ghz_mean",
                            "sys_frac"], out2)


def do_noise():
    """Median relative IQR (IQR / median time) of the break-even sweep, per kernel family and thread count."""
    path = os.path.join(PROC, "breakeven.csv")
    if not os.path.exists(path):
        return
    rows = list(csv.DictReader(open(path)))
    out = []
    for fam, m in (("dense", "t_dense"), ("csr", "t_csr")):
        for t in sorted({r["threads"] for r in rows}, key=int):
            v = [(fnum(r[m + "_q75"]) - fnum(r[m + "_q25"])) / fnum(r[m + "_ms"]) * 100
                 for r in rows if r["threads"] == t]
            out.append([fam, int(t), len(v), pct(v, 0.5), pct(v, 0.9)])
    write("noise", ["family", "threads", "points", "rel_iqr_median_pct", "rel_iqr_p90_pct"], out)


def main():
    print(f"process.py: raw data in {os.path.relpath(RAW, ROOT)}")
    roofs = do_probes()
    do_baseline()
    do_schedule()
    do_dense8t()          # first: its pooled tiled-dense times replace the scaling run's (A2_02) and feed
    do_scaling()          # the 8T cross-over sensitivity in do_breakeven
    do_breakeven(roofs)
    do_working_set()
    do_pitfall()
    do_tests()
    do_noise()
    write("provenance", ["experiment", "run"], provenance)


if __name__ == "__main__":
    sys.exit(main())
