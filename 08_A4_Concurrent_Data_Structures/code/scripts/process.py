#!/usr/bin/env python3
"""process.py - raw htbench/fsbench rows -> processed CSVs read by the report (stdlib only).

    scripts/process.py [--data DIR] [--run TIMESTAMP] <experiment>... | all

For every experiment the newest data/raw/<experiment>/<timestamp>/raw.csv (or --run) is reduced
(the scaling_* experiments pool all of their runs)
to one row per configuration: median, 25th and 75th percentile (linear interpolation, the same
definition as 00_common/code/tools/summarize.c) of every metric over the repetitions.

Outputs (data/processed/):
  scaling.csv   all scaling_* runs: per workload/strategy/n/threads + speedup_self (vs. the same
                strategy at T=1, from medians; _q25/_q75 use that T's quartiles over the same
                T=1 median) and speedup_vs_coarse1 (vs. coarse at T=1, same workload and n)
  latency.csv   rows of scaling.csv at n=1e5, T in {1, 8, 16} (latency table)
  amdahl.csv    (also k(T) = cycles/op at T over T=1 and the implied S = T/k, e = (k-1)/(T-1))
                per workload/strategy/n: least-squares Amdahl serial fraction f over T = 2, 4, 8
                (physical cores; grid search f in [0,1], step 1e-4), its RMSE, the measured
                speedups, the Karp-Flatt serial fraction e(T) = (1/S - 1/T)/(1 - 1/T) at each T,
                and the Amdahl prediction for T = 16 vs. the measured SMT point
  stripes.csv, skew.csv, knobs.csv, falseshare.csv   per-configuration summaries
  provenance.csv  experiment -> raw run directory used
"""
import argparse
import csv
import glob
import math
import os
import sys

HB_KEYS = ["workload", "strategy", "stripes", "pad", "stride", "n", "threads", "zipf", "size_mode", "alloc",
           "lat_every"]
HB_METRICS = ["mops", "p50_ns", "p95_ns", "p99_ns", "p999_ns", "cyc_per_op", "instr_per_op", "ipc", "ghz",
              "hitm_per_kop", "llc_per_kop", "rfo_per_kop", "fairness", "find_hit_rate", "pc_running_frac"]
FS_KEYS = ["layout", "op", "threads", "cpus", "stride"]
FS_METRICS = ["ns_per_inc", "minc_per_s", "cyc_per_inc", "hitm_per_kinc", "rfo_per_kinc", "clears_per_kinc", "ghz"]


def quantile(v, p):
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


def fnum(x):
    try:
        return float(x)
    except (TypeError, ValueError):
        return None


def fmt(x):
    if x is None or (isinstance(x, float) and math.isnan(x)):
        return "nan"
    if isinstance(x, float):
        return f"{x:.6g}"
    return str(x)


def newest_run(data, exp, run=None):
    base = os.path.join(data, "raw", exp)
    if run:
        d = os.path.join(base, run)
        return d if os.path.isfile(os.path.join(d, "raw.csv")) else None
    runs = sorted(d for d in glob.glob(os.path.join(base, "*")) if os.path.isfile(os.path.join(d, "raw.csv")))
    return runs[-1] if runs else None


def read_rows(path):
    with open(path, newline="") as f:
        return list(csv.DictReader(f))


def summarize(rows, keys, metrics):
    groups = {}
    for r in rows:
        groups.setdefault(tuple(r[k] for k in keys), []).append(r)
    out = []
    for key, rs in groups.items():
        o = dict(zip(keys, key))
        o["reps"] = len(rs)
        if "check_ok" in rs[0]:
            o["check_ok_all"] = int(all(r["check_ok"] == "1" for r in rs))
        if "counts_ok" in rs[0]:
            o["counts_ok_all"] = int(all(r["counts_ok"] == "1" for r in rs))
        for m in metrics:
            vals = [fnum(r.get(m)) for r in rs]
            vals = [v for v in vals if v is not None and not math.isnan(v)]
            for suf, p in (("median", .5), ("q25", .25), ("q75", .75)):
                o[f"{m}_{suf}"] = quantile(vals, p) if vals else float("nan")
        out.append(o)
    return out


def write_csv(path, rows, cols):
    with open(path, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(cols)
        for r in rows:
            w.writerow([fmt(r.get(c)) for c in cols])
    print(f"  wrote {path} ({len(rows)} rows)")


def hb_cols(extra=()):
    cols = HB_KEYS + ["reps", "check_ok_all"]
    for m in HB_METRICS:
        cols += [f"{m}_median", f"{m}_q25", f"{m}_q75"]
    return cols + list(extra)


def sort_hb(rows):
    order = {"coarse": 0, "striped": 1, "rwlock": 2, "lookup": 0, "mixed": 1, "erase": 2, "insert": 3}
    return sorted(rows, key=lambda r: (order.get(r["workload"], 9), order.get(r["strategy"], 9), float(r["zipf"]),
                                       int(r["n"]), int(r["stripes"]), int(r["pad"]), r["size_mode"], r["alloc"],
                                       -int(r["lat_every"]), int(r["threads"])))


def amdahl(f, t):
    return 1.0 / (f + (1.0 - f) / t)


def fit_f(points):
    best = (float("inf"), 1.0)
    for i in range(10001):
        f = i / 10000.0
        sse = sum((s - amdahl(f, t)) ** 2 for t, s in points)
        if sse < best[0]:
            best = (sse, f)
    sse, f = best
    return f, math.sqrt(sse / len(points))


def karp_flatt(s, t):
    return (1.0 / s - 1.0 / t) / (1.0 - 1.0 / t)


# ------------------------------------------------------------------ experiments
def do_scaling(data, run, prov):
    allrows = []
    for w in ("lookup", "mixed", "erase", "insert"):
        # scaling experiments POOL every raw run of the experiment (scaling_mixed was measured twice,
        # see the report); --run restricts to one timestamp
        base = os.path.join(data, "raw", f"scaling_{w}")
        runs = ([newest_run(data, f"scaling_{w}", run)] if run else
                sorted(d for d in glob.glob(os.path.join(base, "*")) if os.path.isfile(os.path.join(d, "raw.csv"))))
        runs = [d for d in runs if d]
        if not runs:
            print(f"  scaling_{w}: no raw run, skipped")
            continue
        prov.append((f"scaling_{w}", " + ".join(os.path.relpath(d, os.path.join(data, "raw")) for d in runs)))
        for d in runs:
            allrows += read_rows(os.path.join(d, "raw.csv"))
    if not allrows:
        return
    s = sort_hb(summarize(allrows, HB_KEYS, HB_METRICS))
    idx = {(r["workload"], r["strategy"], r["n"], r["threads"]): r for r in s}
    for r in s:
        one = idx.get((r["workload"], r["strategy"], r["n"], "1"))
        c1 = idx.get((r["workload"], "coarse", r["n"], "1"))
        if one:
            b = one["mops_median"]
            r["speedup_self"] = r["mops_median"] / b
            r["speedup_self_q25"] = r["mops_q25"] / b
            r["speedup_self_q75"] = r["mops_q75"] / b
        if c1:
            r["speedup_vs_coarse1"] = r["mops_median"] / c1["mops_median"]
        r["n_label"] = {"10000": "1e4", "100000": "1e5", "1000000": "1e6"}.get(r["n"], r["n"])
    write_csv(os.path.join(data, "processed", "scaling.csv"), s,
              hb_cols(["speedup_self", "speedup_self_q25", "speedup_self_q75", "speedup_vs_coarse1", "n_label"]))

    # latency table: n = 1e5, T in {1, 8, 16}
    lat = [r for r in s if r["n"] == "100000" and r["threads"] in ("1", "8", "16")]
    write_csv(os.path.join(data, "processed", "latency.csv"), lat,
              ["workload", "strategy", "n", "threads"] +
              [f"{m}_{q}" for m in ("p50_ns", "p95_ns", "p99_ns", "p999_ns") for q in ("median", "q25", "q75")] +
              ["mops_median", "fairness_median"])

    # effective frequency / counter coverage / timer overhead over all scaling runs
    ghz_cfg = [r["ghz_median"] for r in s if not math.isnan(r["ghz_median"])]
    run_frac = [fnum(r["pc_running_frac"]) for r in allrows if fnum(r["pc_running_frac"]) is not None]
    fr = [{"what": "scaling", "ghz_min": min(ghz_cfg), "ghz_max": max(ghz_cfg),
           "pc_running_min": min(run_frac) if run_frac else float("nan"), "runs": len(allrows)}]
    for t in ("1", "2", "4", "8", "16"):
        g = [fnum(r["ghz"]) for r in allrows if r["threads"] == t and fnum(r["ghz"]) is not None]
        fr.append({"what": f"T{t}", "ghz_min": min(g), "ghz_max": max(g), "ghz_median": quantile(g, .5),
                   "runs": len(g)})
    write_csv(os.path.join(data, "processed", "freq_summary.csv"), fr,
              ["what", "ghz_min", "ghz_max", "ghz_median", "pc_running_min", "runs"])
    ovh = [fnum(r["rdtscp_ovh_cyc"]) for r in allrows]
    tsc = [fnum(r["tsc_ghz"]) for r in allrows]
    write_csv(os.path.join(data, "processed", "knobs_overhead.csv"),
              [{"what": "rdtscp", "value": quantile(ovh, .5)},
               {"what": "rdtscp_ns", "value": quantile(ovh, .5) / quantile(tsc, .5)},
               {"what": "tsc_ghz", "value": quantile(tsc, .5)},
               {"what": "check_ok_all", "value": float(all(r["check_ok"] == "1" for r in allrows))},
               {"what": "pin_ok_all", "value": float(all(r["pin_ok"] == "1" for r in allrows))}],
              ["what", "value"])

    # Amdahl / Karp-Flatt
    am = []
    for (w, st, n, t), r in sorted(idx.items()):
        if t != "1":
            continue
        sp = {int(tt): idx[(w, st, n, tt)]["speedup_self"] for tt in ("2", "4", "8", "16") if (w, st, n, tt) in idx}
        if not all(k in sp for k in (2, 4, 8)):
            continue
        f, rmse = fit_f([(t_, sp[t_]) for t_ in (2, 4, 8)])
        o = {"workload": w, "strategy": st, "n": n, "f_fit": f, "fit_rmse": rmse,
             "mops_1t": r["mops_median"],
             "mops_8t": idx[(w, st, n, "8")]["mops_median"],
             "best_threads": max(sp.items(), key=lambda kv: kv[1])[0] if max(sp.values()) > 1 else 1,
             "best_speedup": max([1.0] + list(sp.values()))}
        for t_ in (2, 4, 8, 16):
            if t_ in sp:
                o[f"s{t_}"] = sp[t_]
                o[f"kf{t_}"] = karp_flatt(sp[t_], t_)
        # cycle-inflation model: per-op core cycles at T relative to T=1 (k); if all threads stay busy,
        # S(T) = T/k and the implied Karp-Flatt value is (k-1)/(T-1)
        c1 = r["cyc_per_op_median"]
        for t_ in (2, 4, 8):
            k = idx[(w, st, n, str(t_))]["cyc_per_op_median"] / c1 if c1 else float("nan")
            o[f"k{t_}"] = k
            o[f"kfk{t_}"] = (k - 1) / (t_ - 1)
            o[f"spredk{t_}"] = t_ / k
        o["amdahl_pred16"] = amdahl(f, 16)
        o["amdahl_pred8"] = amdahl(f, 8)
        o["kf_growth"] = o["kf8"] / o["kf2"] if o.get("kf2", 0) > 0 else float("nan")
        am.append(o)
    order = {"coarse": 0, "striped": 1, "rwlock": 2, "lookup": 0, "mixed": 1, "erase": 2, "insert": 3}
    am.sort(key=lambda o: (order[o["workload"]], int(o["n"]), order[o["strategy"]]))
    write_csv(os.path.join(data, "processed", "amdahl.csv"), am,
              ["workload", "strategy", "n", "f_fit", "fit_rmse", "mops_1t", "mops_8t", "s2", "s4", "s8", "s16",
               "kf2", "kf4", "kf8", "kf16", "kf_growth", "amdahl_pred8", "amdahl_pred16", "best_threads",
               "best_speedup", "k2", "k4", "k8", "kfk2", "kfk4", "kfk8", "spredk2", "spredk4", "spredk8"])


def do_simple_hb(data, run, prov, exp, out):
    d = newest_run(data, exp, run)
    if not d:
        print(f"  {exp}: no raw run, skipped")
        return
    prov.append((exp, os.path.relpath(d, os.path.join(data, "raw"))))
    s = sort_hb(summarize(read_rows(os.path.join(d, "raw.csv")), HB_KEYS, HB_METRICS))
    extra = []
    if exp == "knobs":
        for r in s:
            if r["strategy"] == "coarse":
                r["variant"] = "coarse_lat" if r["lat_every"] != "0" else "coarse_nolat"
            elif r["lat_every"] == "0":
                r["variant"] = "nolat"
            elif r["size_mode"] == "global":
                r["variant"] = "global_size"
            elif r["alloc"] == "malloc":
                r["variant"] = "malloc"
            else:
                r["variant"] = "baseline"
        base = {(r["workload"], r["threads"], r["strategy"]): r for r in s
                if r.get("variant") in ("baseline", "coarse_lat")}
        for r in s:
            b = base.get((r["workload"], r["threads"], r["strategy"]))
            r["rel_baseline"] = r["mops_median"] / b["mops_median"] if b else float("nan")
        extra = ["variant", "rel_baseline"]
    if exp == "stripes":
        for r in s:
            r["pad_label"] = {"0": "packed", "64": "pad64", "128": "pad128"}[r["pad"]]
        extra = ["pad_label"]
    if exp == "skew":
        idx = {(r["workload"], r["strategy"], r["threads"], r["zipf"]): r for r in s}
        for r in s:
            u = idx.get((r["workload"], r["strategy"], r["threads"], "0"))
            r["rel_uniform"] = r["mops_median"] / u["mops_median"] if u else float("nan")
            r["zidx"] = {"0": 0, "0.99": 1, "1.2": 2}.get(r["zipf"], -1)
        extra = ["rel_uniform", "zidx"]
    write_csv(os.path.join(data, "processed", out), s, hb_cols(extra))


def do_falseshare(data, run, prov):
    d = newest_run(data, "falseshare", run)
    if not d:
        print("  falseshare: no raw run, skipped")
        return
    prov.append(("falseshare", os.path.relpath(d, os.path.join(data, "raw"))))
    s = summarize(read_rows(os.path.join(d, "raw.csv")), FS_KEYS, FS_METRICS)
    for r in s:
        r["placement"] = "smt2" if r["cpus"] == "1 11" else f"cores{r['threads']}"
        r["pidx"] = {"cores2": 0, "cores4": 1, "cores8": 2, "smt2": 3}[r["placement"]]
    idx = {(r["op"], r["placement"], r["layout"]): r for r in s}
    for r in s:
        p = idx.get((r["op"], r["placement"], "pad64"))
        r["slowdown_vs_pad64"] = r["ns_per_inc_median"] / p["ns_per_inc_median"] if p else float("nan")
    lo = {"packed": 0, "pad64": 1, "pad128": 2}
    po = {"cores2": 0, "cores4": 1, "cores8": 2, "smt2": 3}
    s.sort(key=lambda r: (r["op"], po[r["placement"]], lo[r["layout"]]))
    cols = FS_KEYS + ["placement", "pidx", "reps", "counts_ok_all"]
    for m in FS_METRICS:
        cols += [f"{m}_median", f"{m}_q25", f"{m}_q75"]
    write_csv(os.path.join(data, "processed", "falseshare.csv"), s, cols + ["slowdown_vs_pad64"])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--data", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "data"))
    ap.add_argument("--run", default=None)
    ap.add_argument("experiments", nargs="+")
    a = ap.parse_args()
    os.makedirs(os.path.join(a.data, "processed"), exist_ok=True)
    exps = set(a.experiments)
    if "all" in exps:
        exps = {"scaling", "stripes", "skew", "knobs", "falseshare"}
    exps = {"scaling" if e.startswith("scaling") else e for e in exps}
    prov_path = os.path.join(a.data, "processed", "provenance.csv")
    prov_old = {}
    if os.path.exists(prov_path):
        for r in read_rows(prov_path):
            prov_old[r["experiment"]] = r["raw_dir"]
    prov = []
    for e in sorted(exps):
        print(f"[process] {e}")
        if e == "scaling":
            do_scaling(a.data, a.run, prov)
        elif e in ("stripes", "skew", "knobs"):
            do_simple_hb(a.data, a.run, prov, e, f"{e}.csv")
        elif e == "falseshare":
            do_falseshare(a.data, a.run, prov)
        else:
            print(f"unknown experiment {e}", file=sys.stderr)
            return 2
    prov_old.update(dict(prov))
    with open(prov_path, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["experiment", "raw_dir"])
        for k in sorted(prov_old):
            w.writerow([k, prov_old[k]])
    return 0


if __name__ == "__main__":
    sys.exit(main())
