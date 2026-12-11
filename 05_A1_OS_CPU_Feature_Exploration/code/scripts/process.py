#!/usr/bin/env python3
"""process.py — reduce Project A1 raw runs to the processed CSVs the report reads.

    scripts/process.py              newest raw run of every experiment
    scripts/process.py --run TS     use run directory TS (YYYYmmdd-HHMMSS) where it exists

Python 3 standard library only. Statistics: median and quartiles (linear interpolation,
the same definition as 00_common/code/tools/summarize). Slowdowns and speedups are computed
PER REPETITION from configurations measured in the same repetition of the same process
(a1bench interleaves configurations), then summarised, so they carry their own IQR.

Outputs (data/processed/):
  smt_pairs.csv        primary x co-runner x placement: time/op, cycles/op, slowdowns, counters
  smt_matrix_sib.csv   slowdown matrix (rows: primary, columns: co-runner) on the SMT sibling
  smt_matrix_other.csv the same with the co-runner on another physical core
  smt_sweep.csv        chase working-set sweep, alone / sibling / other core
  thp_sweep.csv        chase + gather, 4k vs 2m, footprint sweep, with walk counters
  thp_speedup.csv      per footprint: 4k/2m time ratio for chase and gather
  fault.csv            first-touch cost, fault latency tail, sparse-touch bloat
  fault_table.csv      compact dense/sparse fault table for the report
  interaction.csv      chase with co-runners, 4k vs 2m, sibling vs other core
  interaction_benefit.csv  huge-page benefit (t_4k / t_2m) per footprint and co-run condition
  pitfall_pages.csv    page policies 4k / 2m / default / late
  pitfall_unpinned.csv pinned vs unpinned "SMT" pairs, with where the threads actually ran
  runs.csv             which raw run directory each processed file came from
"""
import csv
import glob
import math
import os
import sys
from collections import defaultdict

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RAW = os.path.join(ROOT, "data", "raw")
OUT = os.path.join(ROOT, "data", "processed")


def pct(v, p):
    v = sorted(v)
    if not v:
        return math.nan
    if len(v) == 1:
        return v[0]
    i = p * (len(v) - 1)
    lo = int(i)
    if lo + 1 >= len(v):
        return v[-1]
    return v[lo] + (i - lo) * (v[lo + 1] - v[lo])


def fnum(x):
    try:
        return float(x)
    except (TypeError, ValueError):
        return math.nan


def stats(vals):
    v = [x for x in vals if not math.isnan(x)]
    return pct(v, 0.5), pct(v, 0.25), pct(v, 0.75)


def size_label(b):
    b = int(b)
    if b == 0:
        return ""
    for unit, s in (("g", 1 << 30), ("m", 1 << 20), ("k", 1 << 10)):
        if b >= s and b % s == 0:
            return f"{b // s}{unit}"
    for unit, s in (("g", 1 << 30), ("m", 1 << 20)):
        if b >= s:
            return f"{b / s:g}{unit}"
    return str(b)


def texlabel(name):
    """kernel@size -> TeX-safe label, e.g. chase@192k -> chase 192K, fma_dep -> fma\\_dep"""
    k, _, sz = name.partition("@")
    return k.replace("_", "\\_") + (" " + sz.upper() if sz else "")


def spec(kernel, nbytes):
    return kernel if int(nbytes) == 0 else f"{kernel}@{size_label(nbytes)}"


def newest(exp, run=None):
    dirs = sorted(glob.glob(os.path.join(RAW, exp, "2*")))
    dirs = [d for d in dirs if os.path.exists(os.path.join(d, "raw.csv")) and os.path.getsize(os.path.join(d, "raw.csv")) > 0]
    if run:
        dirs = [d for d in dirs if os.path.basename(d) == run] or dirs
    return dirs[-1] if dirs else None


def load(d):
    """Raw rows plus the derived `nsr`: ns per op of time the thread actually ran user code
    (ns_per_op x run_frac). Wall time that firmware steals from all cores (Section 2.2) is
    removed; descheduling would be too, but ctxsw ~ 0 in every reported window."""
    rows = []
    for dd in (d if isinstance(d, (list, tuple)) else [d]):
        with open(os.path.join(dd, "raw.csv")) as f:
            rows += list(csv.DictReader(f))
    for r in rows:
        rf = fnum(r.get("run_frac"))
        r["nsr"] = fnum(r["ns_per_op"]) * rf if not math.isnan(rf) else math.nan
    return rows


PREFIX = ""   # set while processing the superseded GPE-synchronised runs ("sync_")


def write(name, rows, cols):
    name = PREFIX + name
    os.makedirs(OUT, exist_ok=True)
    with open(os.path.join(OUT, name), "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(cols)
        for r in rows:
            out = []
            for c in cols:
                x = r.get(c, "")
                if isinstance(x, float):
                    x = "nan" if math.isnan(x) else f"{x:.6g}"
                out.append(x)
            w.writerow(out)
    print(f"  wrote {name} ({len(rows)} rows)")


def add_stats(row, prefix, vals):
    row[prefix + "_median"], row[prefix + "_q25"], row[prefix + "_q75"] = stats(vals)


def bkey(r):
    return (r["tag"], r["rep"], r["evset"], r["kernel"], r["bytes"], r["pages"])


def ratio_per_rep(rows, key_alone, metric):
    """Map bkey(row) = (process tag, rep, evset, primary kernel, bytes, pages) -> metric of the
    alone/baseline row of the same primary configuration."""
    base = {}
    for r in rows:
        if key_alone(r):
            base[bkey(r)] = fnum(r[metric]) if metric != "nsr" else r["nsr"]
    return base


# ------------------------------------------------------------------ SMT
def smt_pairs(d, prefix=""):
    rows = load(d)
    base_ns = ratio_per_rep(rows, lambda r: r["place"] == "alone", "ns_per_op")
    base_nsr = ratio_per_rep(rows, lambda r: r["place"] == "alone", "nsr")
    base_cyc = ratio_per_rep(rows, lambda r: r["place"] == "alone", "cycles_per_op")
    groups = defaultdict(list)
    for r in rows:
        prim = r["tag"]
        co = "none" if r["co_kernel"] == "none" else spec(r["co_kernel"], r["co_bytes"])
        groups[(prim, co, r["place"])].append(r)
    out = []
    order = []
    for (prim, co, place), g in groups.items():
        if prim not in order:
            order.append(prim)
        row = {"primary": prim, "co": co, "place": place, "n": len(g)}
        add_stats(row, "ns", [fnum(r["ns_per_op"]) for r in g])
        add_stats(row, "nsr", [r["nsr"] for r in g])
        add_stats(row, "cyc", [fnum(r["cycles_per_op"]) for r in g])
        add_stats(row, "ghz", [fnum(r["ghz"]) for r in g])
        add_stats(row, "runfrac", [fnum(r.get("run_frac")) for r in g])
        add_stats(row, "coreghz", [fnum(r.get("core_ghz")) for r in g])
        add_stats(row, "ipc", [fnum(r["ipc"]) for r in g])
        add_stats(row, "l1miss", [fnum(r["l1_miss_per_op"]) for r in g])
        add_stats(row, "l2miss", [fnum(r["l2_miss_per_op"]) for r in g])
        add_stats(row, "slow", [fnum(r["ns_per_op"]) / base_ns.get(bkey(r), math.nan) for r in g])
        add_stats(row, "rslow", [r["nsr"] / base_nsr.get(bkey(r), math.nan) for r in g])
        add_stats(row, "cslow", [fnum(r["cycles_per_op"]) / base_cyc.get(bkey(r), math.nan) for r in g])
        add_stats(row, "co_ns", [fnum(r["co_ns_per_op"]) for r in g])
        row["overlap_min"] = min(fnum(r["overlap"]) for r in g) if co != "none" else math.nan
        row["gpe_max"] = max(int(r.get("gpe") or -1) for r in g)
        row["ctxsw_max"] = max(int(r["ctxsw"]) for r in g)
        row["pin_ok_all"] = int(all(r["pin_ok"] == "1" for r in g))
        out.append(row)
    cols = ["primary", "co", "place", "n"] + [f"{m}_{s}" for m in
            ("ns", "nsr", "cyc", "slow", "rslow", "cslow", "ghz", "runfrac", "coreghz", "ipc", "l1miss", "l2miss", "co_ns") for s in ("median", "q25", "q75")] + \
           ["overlap_min", "gpe_max", "ctxsw_max", "pin_ok_all"]
    write(prefix + "smt_pairs.csv", out, cols)
    # homogeneous pairs (co-runner = same kernel): sibling vs other core
    diag = []
    for i, prim in enumerate(order):
        d2 = {"idx": i, "primary": prim, "plabel": texlabel(prim)}
        for place in ("sib", "other"):
            hit = [r for r in out if r["primary"] == prim and r["co"] == prim and r["place"] == place]
            for m in ("rslow", "cslow"):
                for q in ("median", "q25", "q75"):
                    d2[f"{place}_{m}_{q}"] = hit[0][f"{m}_{q}"] if hit else math.nan
            d2[f"{place}_l2miss"] = hit[0]["l2miss_median"] if hit else math.nan
            d2[f"{place}_coreghz"] = hit[0]["coreghz_median"] if hit else math.nan
        alone = [r for r in out if r["primary"] == prim and r["place"] == "alone"]
        d2["alone_l2miss"] = alone[0]["l2miss_median"] if alone else math.nan
        d2["alone_nsr"] = alone[0]["nsr_median"] if alone else math.nan
        d2["alone_cyc"] = alone[0]["cyc_median"] if alone else math.nan
        d2["alone_coreghz"] = alone[0]["coreghz_median"] if alone else math.nan
        diag.append(d2)
    dcols = ["idx", "primary", "plabel"] + [f"{p}_{m}_{q}" for p in ("sib", "other") for m in ("rslow", "cslow") for q in ("median", "q25", "q75")] + \
            ["sib_l2miss", "other_l2miss", "sib_coreghz", "other_coreghz", "alone_l2miss", "alone_nsr", "alone_cyc", "alone_coreghz"]
    write(prefix + "smt_diag.csv", diag, dcols)
    # matrices: slowdown (time) of the primary, by co-runner
    cos = [p for p in order]
    for place in ("sib", "other"):
        mat = []
        for i, prim in enumerate(order):
            m = {"primary": prim, "idx": i, "plabel": texlabel(prim)}
            alone = next(r for r in out if r["primary"] == prim and r["place"] == "alone")
            m["alone_ns"] = alone["nsr_median"]
            m["alone_cyc"] = alone["cyc_median"]
            for j, co in enumerate(cos):
                hit = [r for r in out if r["primary"] == prim and r["co"] == co and r["place"] == place]
                m[f"c{j}"] = hit[0]["rslow_median"] if hit else math.nan
                m[f"y{j}"] = hit[0]["cslow_median"] if hit else math.nan
            oth = [r["rslow_median"] for r in out if r["primary"] == prim and r["place"] == "other"]
            m["other_max"] = max(oth) if oth else math.nan
            mat.append(m)
        write(f"{prefix}smt_matrix_{place}.csv", mat, ["idx", "primary", "plabel", "alone_ns", "alone_cyc"] +
              [f"c{j}" for j in range(len(cos))] + [f"y{j}" for j in range(len(cos))] + ["other_max"])
    return d


def smt_ports(d):
    rows = load(d)
    groups = defaultdict(list)
    for r in rows:
        co = "none" if r["co_kernel"] == "none" else spec(r["co_kernel"], r["co_bytes"])
        groups[(r["kernel"], co)].append(r)
    out = []
    for (k, co), g in sorted(groups.items()):
        row = {"kernel": k, "co": co, "n": len(g)}
        add_stats(row, "nsr", [r["nsr"] for r in g])
        add_stats(row, "cyc", [fnum(r["cycles_per_op"]) for r in g])
        add_stats(row, "co_ns", [fnum(r["co_ns_per_op"]) for r in g])
        add_stats(row, "co_cyc", [fnum(r["co_cycles_per_op"]) if "co_cycles_per_op" in r else math.nan for r in g])
        for e in ("port0", "port1", "port5", "rs_stall", "instr", "co_port0", "co_port1", "co_port5", "co_rs_stall"):
            add_stats(row, e, [fnum(r[e + "_per_op"]) for r in g])
        # port-busy share of cycles: (port cycles per op) / (cycles per op)
        row["p0_share"] = row["port0_median"] / row["cyc_median"]
        row["p1_share"] = row["port1_median"] / row["cyc_median"]
        row["stall_share"] = row["rs_stall_median"] / row["cyc_median"]
        row["ipc"] = row["instr_median"] / row["cyc_median"]
        # core-wide port-0/1 busy fraction: uops per cycle of the primary plus those of the co-runner
        cc = row["co_cyc_median"]
        co0 = row["co_port0_median"] / cc if cc == cc and cc > 0 else 0.0
        co1 = row["co_port1_median"] / cc if cc == cc and cc > 0 else 0.0
        row["p0_core"] = row["p0_share"] + (co0 if co0 == co0 else 0.0)
        row["p1_core"] = row["p1_share"] + (co1 if co1 == co1 else 0.0)
        row["co_stall_share"] = row["co_rs_stall_median"] / cc if cc == cc and cc > 0 else ""  # "" -> "--" in the table
        out.append(row)
    cols = ["kernel", "co", "n"] + [f"{m}_{q}" for m in ("nsr", "cyc", "co_ns", "co_cyc", "port0", "port1", "port5", "rs_stall", "instr", "co_port0", "co_port1", "co_port5", "co_rs_stall")
                                    for q in ("median", "q25", "q75")] + ["p0_share", "p1_share", "stall_share", "ipc", "p0_core", "p1_core", "co_stall_share"]
    write("smt_ports.csv", out, cols)
    return d


def smt_sweep(d):
    rows = load(d)
    base_ns = ratio_per_rep(rows, lambda r: r["place"] == "alone", "ns_per_op")
    base_nsr = ratio_per_rep(rows, lambda r: r["place"] == "alone", "nsr")
    groups = defaultdict(list)
    for r in rows:
        groups[(int(r["bytes"]), r["place"])].append(r)
    out = []
    for (b, place), g in sorted(groups.items()):
        row = {"bytes": b, "kib": b / 1024, "label": size_label(b), "place": place, "n": len(g)}
        add_stats(row, "ns", [fnum(r["ns_per_op"]) for r in g])
        add_stats(row, "nsr", [r["nsr"] for r in g])
        add_stats(row, "cyc", [fnum(r["cycles_per_op"]) for r in g])
        add_stats(row, "slow", [fnum(r["ns_per_op"]) / base_ns.get(bkey(r), math.nan) for r in g])
        add_stats(row, "rslow", [r["nsr"] / base_nsr.get(bkey(r), math.nan) for r in g])
        add_stats(row, "l1miss", [fnum(r["l1_miss_per_op"]) for r in g])
        add_stats(row, "l2miss", [fnum(r["l2_miss_per_op"]) for r in g])
        add_stats(row, "ghz", [fnum(r["ghz"]) for r in g])
        add_stats(row, "runfrac", [fnum(r.get("run_frac")) for r in g])
        add_stats(row, "coreghz", [fnum(r.get("core_ghz")) for r in g])
        out.append(row)
    write("smt_sweep.csv", out, ["bytes", "kib", "label", "place", "n"] + [f"{m}_{s}" for m in
          ("ns", "nsr", "cyc", "slow", "rslow", "l1miss", "l2miss", "ghz", "runfrac", "coreghz") for s in ("median", "q25", "q75")])
    return d


# ------------------------------------------------------------------ THP / TLB
def thp_sweep(d):
    rows = load(d)
    groups = defaultdict(list)
    for r in rows:
        groups[(r["kernel"], int(r["bytes"]), r["pages"])].append(r)
    out = []
    for (k, b, p), g in sorted(groups.items()):
        tlb = [r for r in g if r["evset"] == "tlb"]
        st = [r for r in g if r["evset"] == "stlb"]
        row = {"kernel": k, "bytes": b, "mib": b / 2**20, "label": size_label(b), "pages": p, "n": len(g)}
        add_stats(row, "ns", [fnum(r["ns_per_op"]) for r in g])
        add_stats(row, "nsr", [r["nsr"] for r in g])
        add_stats(row, "cyc", [fnum(r["cycles_per_op"]) for r in g])
        add_stats(row, "ghz", [fnum(r["ghz"]) for r in g])
        add_stats(row, "runfrac", [fnum(r.get("run_frac")) for r in g])
        add_stats(row, "coreghz", [fnum(r.get("core_ghz")) for r in g])
        add_stats(row, "walkcyc", [fnum(r["walk_active_per_op"]) for r in tlb])
        add_stats(row, "walks", [fnum(r["walk_done_per_op"]) for r in tlb])
        add_stats(row, "stlbhit", [fnum(r["stlb_hit_per_op"]) for r in st])
        add_stats(row, "loads", [fnum(r["loads_per_op"]) for r in st])
        row["gpe_max"] = max(int(r.get("gpe", -1)) for r in g)
        row["walkcyc_frac"] = row["walkcyc_median"] / row["cyc_median"] if row["cyc_median"] else math.nan
        row["thp_frac"] = min(fnum(r["thp_kib"]) for r in g) / fnum(g[0]["buf_kib"])
        row["touch_s"] = fnum(g[0]["touch_s"])
        row["ctxsw_max"] = max(int(r["ctxsw"]) for r in g)
        out.append(row)
    write("thp_sweep.csv", out, ["kernel", "bytes", "mib", "label", "pages", "n"] + [f"{m}_{s}" for m in
          ("ns", "nsr", "cyc", "ghz", "runfrac", "coreghz", "walkcyc", "walks", "stlbhit", "loads") for s in ("median", "q25", "q75")] +
          ["walkcyc_frac", "thp_frac", "touch_s", "gpe_max", "ctxsw_max"])
    # paired speedup t_4k / t_2m in the same rep and event set
    idx = {(r["kernel"], int(r["bytes"]), r["pages"], r["rep"], r["evset"]): r["nsr"] for r in rows}
    sp = defaultdict(list)
    for (k, b, p, rep, ev), v in idx.items():
        if p == "4k" and (k, b, "2m", rep, ev) in idx:
            sp[(k, b)].append(v / idx[(k, b, "2m", rep, ev)])
    out2 = []
    for (k, b), v in sorted(sp.items()):
        row = {"kernel": k, "bytes": b, "mib": b / 2**20, "label": size_label(b), "n": len(v)}
        add_stats(row, "speedup", v)
        out2.append(row)
    wide = {}
    for r in out2:
        w = wide.setdefault(r["bytes"], {"bytes": r["bytes"], "mib": r["mib"], "label": r["label"]})
        for q in ("median", "q25", "q75"):
            w[f"{r['kernel']}_{q}"] = r[f"speedup_{q}"]
    for r in out:
        w = wide.get(r["bytes"])
        if w is not None:
            w[f"{r['kernel']}_{r['pages']}_nsr"] = r["nsr_median"]
            w[f"{r['kernel']}_{r['pages']}_walks"] = r["walks_median"]
            w[f"{r['kernel']}_{r['pages']}_walkcyc"] = r["walkcyc_median"]
            w[f"{r['kernel']}_{r['pages']}_cyc"] = r["cyc_median"]
            w[f"{r['kernel']}_{r['pages']}_stlbhit"] = r["stlbhit_median"]
    for w in wide.values():
        for k in ("chase", "gather"):
            try:
                w[f"{k}_dcyc"] = w[f"{k}_4k_cyc"] - w[f"{k}_2m_cyc"]
                w[f"{k}_dwalk"] = w[f"{k}_4k_walkcyc"] - w[f"{k}_2m_walkcyc"]
                w[f"{k}_explained"] = w[f"{k}_dwalk"] / w[f"{k}_dcyc"] if w[f"{k}_dcyc"] > 0 else math.nan
            except KeyError:
                pass
    wcols = ["bytes", "mib", "label"] + [f"{k}_{q}" for k in ("chase", "gather") for q in ("median", "q25", "q75")] + \
            [f"{k}_{p}_{m}" for k in ("chase", "gather") for p in ("4k", "2m") for m in ("nsr", "walks", "walkcyc", "cyc", "stlbhit")] + \
            [f"{k}_{m}" for k in ("chase", "gather") for m in ("dcyc", "dwalk", "explained")]
    write("thp_wide.csv", [wide[b] for b in sorted(wide)], wcols)
    write("thp_speedup.csv", out2, ["kernel", "bytes", "mib", "label", "n", "speedup_median", "speedup_q25", "speedup_q75"])
    return d


def fault(d):
    rows = load(d)
    groups = defaultdict(list)
    for r in rows:
        groups[(r["mode"], int(r["bytes"]), r["pages"])].append(r)
    out = []
    for (m, b, p), g in sorted(groups.items()):
        row = {"mode": m, "bytes": b, "mib": b / 2**20, "label": size_label(b), "pages": p, "n": len(g)}
        for c in ("touch_s", "ms_per_gib", "minflt", "faults_per_mib", "lat_p50_us", "lat_p99_us",
                  "lat_p999_us", "lat_max_us", "thp_kib", "rss_kib", "bloat", "munmap_ms"):
            add_stats(row, c, [fnum(r[c]) for r in g])
        out.append(row)
    cols = ["mode", "bytes", "mib", "label", "pages", "n"]
    for c in ("touch_s", "ms_per_gib", "minflt", "faults_per_mib", "lat_p50_us", "lat_p99_us",
              "lat_p999_us", "lat_max_us", "thp_kib", "rss_kib", "bloat", "munmap_ms"):
        cols += [f"{c}_median", f"{c}_q25", f"{c}_q75"]
    write("fault.csv", out, cols)
    # compact table for the report: dense first-touch cost next to the sparse-touch footprint
    idx = {(r["mode"], r["bytes"], r["pages"]): r for r in out}
    tab = []
    for (m, b, p), r in sorted(idx.items(), key=lambda kv: (kv[0][1], ["4k", "2m", "default"].index(kv[0][2])
                                                            if kv[0][2] in ("4k", "2m", "default") else 9)):
        if m != "dense":
            continue
        sp = idx.get(("sparse", b, p), {})
        tab.append({"label": r["label"], "pages": p, "ms_per_gib": r["ms_per_gib_median"],
                    "faults_per_mib": r["faults_per_mib_median"], "p50_us": r["lat_p50_us_median"],
                    "p99_us": r["lat_p99_us_median"], "p999_us": r["lat_p999_us_median"],
                    "max_us": r["lat_max_us_median"], "munmap_ms": r["munmap_ms_median"],
                    "sparse_rss_mib": sp.get("rss_kib_median", float("nan")) / 1024,
                    "sparse_bloat": sp.get("bloat_median", float("nan")),
                    "sparse_ms": sp.get("touch_s_median", float("nan")) * 1e3})
    write("fault_table.csv", tab, ["label", "pages", "ms_per_gib", "faults_per_mib", "p50_us", "p99_us", "p999_us",
                                   "max_us", "munmap_ms", "sparse_rss_mib", "sparse_bloat", "sparse_ms"])
    return d


# ------------------------------------------------------------------ interaction
def co_label(r):
    if r["co_kernel"] == "none":
        return "none"
    if r["co_kernel"] == "chase":
        return "chase_same" if r["co_pages"] == r["pages"] else "chase_other"
    return r["co_kernel"]


def interaction(d):
    rows = load(d)
    base_ns = ratio_per_rep(rows, lambda r: r["place"] == "alone", "ns_per_op")
    base_nsr = ratio_per_rep(rows, lambda r: r["place"] == "alone", "nsr")
    groups = defaultdict(list)
    for r in rows:
        groups[(int(r["bytes"]), r["pages"], co_label(r), r["place"])].append(r)
    out = []
    for (b, p, co, place), g in sorted(groups.items()):
        tlb = [r for r in g if r["evset"] == "tlb"]
        st = [r for r in g if r["evset"] == "stlb"]
        row = {"bytes": b, "mib": b / 2**20, "label": size_label(b), "pages": p, "co": co, "place": place,
               "cond": f"{co}-{place}" if co != "none" else "alone", "n": len(g)}
        add_stats(row, "ns", [fnum(r["ns_per_op"]) for r in g])
        add_stats(row, "nsr", [r["nsr"] for r in g])
        add_stats(row, "cyc", [fnum(r["cycles_per_op"]) for r in g])
        add_stats(row, "slow", [fnum(r["ns_per_op"]) / base_ns.get(bkey(r), math.nan) for r in g])
        add_stats(row, "rslow", [r["nsr"] / base_nsr.get(bkey(r), math.nan) for r in g])
        add_stats(row, "walkcyc", [fnum(r["walk_active_per_op"]) for r in tlb])
        add_stats(row, "walks", [fnum(r["walk_done_per_op"]) for r in tlb])
        add_stats(row, "stlbhit", [fnum(r["stlb_hit_per_op"]) for r in st])
        add_stats(row, "ghz", [fnum(r["ghz"]) for r in g])
        add_stats(row, "runfrac", [fnum(r.get("run_frac")) for r in g])
        add_stats(row, "coreghz", [fnum(r.get("core_ghz")) for r in g])
        add_stats(row, "co_ns", [fnum(r["co_ns_per_op"]) for r in g])
        add_stats(row, "co_walks", [fnum(r["co_walk_done_per_op"]) for r in tlb])
        row["overlap_min"] = min(fnum(r["overlap"]) for r in g) if co != "none" else math.nan
        row["thp_frac"] = min(fnum(r["thp_kib"]) for r in g) / fnum(g[0]["buf_kib"])
        row["gpe_max"] = max(int(r.get("gpe", -1)) for r in g)
        row["co_thp_frac"] = (min(fnum(r["co_thp_kib"]) for r in g) / fnum(g[0]["co_buf_kib"])
                              if fnum(g[0]["co_buf_kib"]) > 0 else math.nan)
        row["pin_ok_all"] = int(all(r["pin_ok"] == "1" for r in g))
        out.append(row)
    cols = ["bytes", "mib", "label", "pages", "co", "place", "cond", "n"] + [f"{m}_{s}" for m in
            ("ns", "nsr", "cyc", "slow", "rslow", "walkcyc", "walks", "stlbhit", "ghz", "runfrac", "coreghz", "co_ns", "co_walks") for s in ("median", "q25", "q75")] + \
           ["overlap_min", "thp_frac", "co_thp_frac", "gpe_max", "pin_ok_all"]
    write("interaction.csv", out, cols)
    # huge-page benefit per condition (ratio of medians; 4k and 2m come from different processes)
    ben = []
    key = {(r["bytes"], r["pages"], r["cond"]): r for r in out}
    corder = {"alone": 0, "chase_same-sib": 1, "chase_same-other": 2, "fma_indep-sib": 3, "fma_indep-other": 4}
    for (b, p, cond), r in sorted(key.items(), key=lambda kv: (kv[0][0], corder.get(kv[0][2], 9))):
        if p != "4k" or (b, "2m", cond) not in key or cond not in corder:
            continue
        h = key[(b, "2m", cond)]
        ben.append({"bytes": b, "mib": b / 2**20, "label": size_label(b), "cond": cond,
                    "ns_4k": r["nsr_median"], "ns_2m": h["nsr_median"], "benefit": r["nsr_median"] / h["nsr_median"],
                    "walkcyc_4k": r["walkcyc_median"], "walkcyc_2m": h["walkcyc_median"],
                    "saved_ns": r["nsr_median"] - h["nsr_median"]})
    write("interaction_benefit.csv", ben, ["bytes", "mib", "label", "cond", "ns_4k", "ns_2m", "benefit",
                                           "walkcyc_4k", "walkcyc_2m", "saved_ns"])
    # the report's table: the footprints where the conditions differ (1, 2, 3 GiB)
    write("interaction_benefit_table.csv", [r for r in ben if r["label"] in ("1g", "2g", "3g")], ["bytes", "mib", "label", "cond", "ns_4k", "ns_2m", "benefit",
          "walkcyc_4k", "walkcyc_2m", "saved_ns"])
    return d


# ------------------------------------------------------------------ pitfall
def pitfall(d):
    rows = load(d)
    pages = [r for r in rows if r["tag"].startswith("pages@")]
    groups = defaultdict(list)
    for r in pages:
        groups[(int(r["bytes"]), r["pages"])].append(r)
    out = []
    for (b, p), g in sorted(groups.items()):
        row = {"bytes": b, "label": size_label(b), "pages": p, "n": len(g)}
        add_stats(row, "ns", [fnum(r["ns_per_op"]) for r in g])
        add_stats(row, "nsr", [r["nsr"] for r in g])
        add_stats(row, "walks", [fnum(r["walk_done_per_op"]) for r in g])
        add_stats(row, "walkcyc", [fnum(r["walk_active_per_op"]) for r in g])
        row["thp_kib"] = min(fnum(r["thp_kib"]) for r in g)
        row["buf_kib"] = fnum(g[0]["buf_kib"])
        row["thp_frac"] = row["thp_kib"] / row["buf_kib"]
        out.append(row)
    write("pitfall_pages.csv", out, ["bytes", "label", "pages", "n", "ns_median", "ns_q25", "ns_q75", "nsr_median", "nsr_q25", "nsr_q75",
                                     "walks_median", "walks_q25", "walks_q75", "walkcyc_median", "walkcyc_q25",
                                     "walkcyc_q75", "thp_kib", "buf_kib", "thp_frac"])
    unp = [r for r in rows if r["tag"] == "unpinned"]
    # No "alone" rows here: unpinned is compared with the pinned sibling / other-core rows of the same run.
    groups = defaultdict(list)
    for r in unp:
        groups[(spec(r["kernel"], r["bytes"]), r["place"])].append(r)
    out = []
    for (k, place), g in sorted(groups.items()):
        row = {"kernel": k, "place": place, "n": len(g)}
        add_stats(row, "ns", [fnum(r["ns_per_op"]) for r in g])
        add_stats(row, "nsr", [r["nsr"] for r in g])
        add_stats(row, "cyc", [fnum(r["cycles_per_op"]) for r in g])
        row["same_core_frac"] = sum(r["same_core"] == "1" for r in g) / len(g)
        row["same_core_pct"] = 100 * row["same_core_frac"]
        row["klabel"] = texlabel(k)
        row["moved_frac"] = sum((r["cpu_start"] != r["cpu_end"]) or (r["co_cpu_start"] != r["co_cpu_end"]) for r in g) / len(g)
        pairs = sorted({f"{r['cpu_start']}+{r['co_cpu_start']}" for r in g})
        row["cpu_pairs"] = " ".join(pairs[:4]) + (" ..." if len(pairs) > 4 else "")
        out.append(row)
    ab = []
    for tag in ("gpesync", "nosync"):
        g = [r for r in rows if r["tag"] == tag]
        if not g:
            continue
        row = {"tag": tag, "n": len(g), "hit": sum(int(r["gpe"]) > 0 for r in g)}
        add_stats(row, "ns", [fnum(r["ns_per_op"]) for r in g])
        add_stats(row, "nsr", [r["nsr"] for r in g])
        add_stats(row, "cyc", [fnum(r["cycles_per_op"]) for r in g])
        add_stats(row, "ghz", [fnum(r["ghz"]) for r in g])
        add_stats(row, "runfrac", [fnum(r.get("run_frac")) for r in g])
        add_stats(row, "coreghz", [fnum(r.get("core_ghz")) for r in g])
        v = [fnum(r["ns_per_op"]) for r in g]
        row["ns_min"], row["ns_max"] = min(v), max(v)
        row["ghz_min"] = min(fnum(r["ghz"]) for r in g)
        row["runfrac_min"] = min(fnum(r.get("run_frac")) for r in g)
        row["spread_pct"] = 100 * (row["ns_max"] / row["ns_min"] - 1)
        ab.append(row)
    write("pitfall_gpe.csv", ab, ["tag", "n", "hit", "ns_median", "ns_q25", "ns_q75", "nsr_median", "nsr_q25", "nsr_q75", "ns_min", "ns_max", "spread_pct",
                                  "cyc_median", "cyc_q25", "cyc_q75", "ghz_median", "ghz_q25", "ghz_q75", "ghz_min", "runfrac_median", "runfrac_q25", "runfrac_q75", "runfrac_min", "coreghz_median", "coreghz_q25", "coreghz_q75"])
    sp = os.path.join(d, "stolen.csv")
    if os.path.exists(sp):
        st = list(csv.DictReader(open(sp)))
        res = []
        for sync in ("1", "0"):
            g = [r for r in st if r["sync"] == sync]
            row = {"sync": sync, "n": len(g), "gpe_hit": sum(int(r["gpe"]) > 0 for r in g)}
            for c in ("run_frac", "run_frac2", "core_ghz", "core_ghz2", "utime_frac", "utime_frac2", "stime_frac", "irqs"):
                add_stats(row, c, [fnum(r[c]) for r in g])
            row["run_frac_min"] = min(fnum(r["run_frac"]) for r in g)
            row["stolen_max_pct"] = 100 * (1 - row["run_frac_min"])
            row["lt95"] = sum(fnum(r["run_frac"]) < 0.95 for r in g)
            a = [fnum(r["run_frac"]) for r in g]; b = [fnum(r["run_frac2"]) for r in g]
            ma, mb = sum(a) / len(a), sum(b) / len(b)
            cov = sum((x - ma) * (y - mb) for x, y in zip(a, b))
            den = math.sqrt(sum((x - ma) ** 2 for x in a) * sum((y - mb) ** 2 for y in b))
            row["corr"] = cov / den if den else math.nan
            res.append(row)
        cols = ["sync", "n", "gpe_hit"]
        for c in ("run_frac", "run_frac2", "core_ghz", "core_ghz2", "utime_frac", "utime_frac2", "stime_frac", "irqs"):
            cols += [f"{c}_median", f"{c}_q25", f"{c}_q75"]
        write("stolen.csv", res, cols + ["run_frac_min", "stolen_max_pct", "lt95", "corr"])
    write("pitfall_unpinned.csv", out, ["kernel", "klabel", "place", "n", "same_core_pct", "nsr_median", "nsr_q25", "nsr_q75", "ns_median", "ns_q25", "ns_q75", "cyc_median",
                                        "cyc_q25", "cyc_q75", "same_core_frac", "moved_frac", "cpu_pairs"])
    return d


def sanity(exps):
    """Worst-case per-window checks over every a1bench row of the reported runs."""
    out = []
    for exp, d in exps:
        if exp == "fault":
            continue
        rows = load(d)
        co = [r for r in rows if r["co_kernel"] != "none"]
        p2 = [r for r in rows if r["pages"] == "2m"] + [r for r in rows if r.get("co_pages") == "2m"]
        p4 = [r for r in rows if r["pages"] == "4k"] + [r for r in rows if r.get("co_pages") == "4k"]
        def frac2(r, which):
            k, b = (r["thp_kib"], r["buf_kib"]) if which == "p" else (r["co_thp_kib"], r["co_buf_kib"])
            return fnum(k) / fnum(b)
        thp2 = [frac2(r, "p") for r in rows if r["pages"] == "2m"] + [frac2(r, "c") for r in rows if r.get("co_pages") == "2m"]
        thp4 = [frac2(r, "p") for r in rows if r["pages"] == "4k"] + [frac2(r, "c") for r in rows if r.get("co_pages") == "4k"]
        pinned = [r for r in rows if r["place"] != "unpinned"]
        out.append({
            "experiment": exp, "windows": len(rows),
            "pin_ok": sum(r["pin_ok"] == "1" for r in pinned), "pinned": len(pinned),
            "overlap_min": min((fnum(r["overlap"]) for r in co), default=math.nan),
            "ctxsw_med": pct([int(r["ctxsw"]) for r in rows], 0.5),
            "ctxsw_max": max(int(r["ctxsw"]) for r in rows),
            "gpe_hit": sum(int(r["gpe"]) > 0 for r in rows if r["tag"] != "nosync"),
            "cover_min": min(fnum(r["cover"]) for r in rows),
            "thp2_min": min(thp2) if thp2 else math.nan,
            "thp4_max": max(thp4) if thp4 else math.nan,
            "runfrac_min": min(fnum(r["run_frac"]) for r in rows if r["tag"] != "nosync"),
            "lt95_pct": 100.0 * sum(fnum(r["run_frac"]) < 0.95 for r in rows) / len(rows),
        })
    for r in out:   # empty instead of nan, so the report table shows "--"
        for k, v in r.items():
            if isinstance(v, float) and math.isnan(v):
                r[k] = ""
    write("sanity.csv", out, ["experiment", "windows", "pin_ok", "pinned", "overlap_min", "ctxsw_med", "ctxsw_max",
                              "gpe_hit", "cover_min", "thp2_min", "thp4_max", "runfrac_min", "lt95_pct"])


def validate_summary():
    """Pass counts from the newest saved `make test` output (data/raw/validate/*.txt)."""
    import re
    files = sorted(glob.glob(os.path.join(RAW, "validate", "*.txt")))
    if not files:
        return
    txt = open(files[-1]).read()
    out = []
    for name in ("a1test", "a1test_asan", "a1test_tsan"):
        m = re.search(r"PASS: %s \((\d+) passed, (\d+) failed, (\d+) warnings\)" % name, txt)
        if m:
            p, f, w = map(int, m.groups())
            out.append({"item": name, "pass": p, "fail": f, "warn": w, "total": p + f + w})
    m = re.search(r"validate.sh: (\d+) passed, (\d+) failed", txt)
    if m:
        p, f = map(int, m.groups())
        out.append({"item": "validate", "pass": p, "fail": f, "warn": 0, "total": p + f})
    out.append({"item": "file", "pass": os.path.basename(files[-1]), "fail": "", "warn": "", "total": ""})
    write("validate.csv", out, ["item", "pass", "fail", "warn", "total"])


SYNC_RUNS = {"smt_pairs": "20261210-195513", "smt_sweep": "20261210-201302", "thp_sweep": "20261210-202529",
             "interaction": "20261210-204240", "smt_ports": "20261210-210353"}


def read_csv(name):
    p = os.path.join(OUT, name)
    return list(csv.DictReader(open(p))) if os.path.exists(p) else []


def pick(rows, col, **kv):
    for r in rows:
        if all(r.get(k) == v for k, v in kv.items()):
            return fnum(r.get(col))
    return math.nan


def stolen_share(d):
    rows = load(d)
    return 100.0 * sum(fnum(r["run_frac"]) < 0.95 for r in rows) / len(rows), \
        pct([fnum(r["run_frac"]) for r in rows], 0.5)


def sync_compare():
    """The first (GPE-burst-synchronised) batch, kept in data/raw/superseded/, processed with the same
    code into sync_*.csv, and a compact old-vs-new table of the headline results (rerun_compare.csv)."""
    global PREFIX
    sup = {e: os.path.join(RAW, "superseded", f"{e}_{t}") for e, t in SYNC_RUNS.items()}
    if not all(os.path.exists(os.path.join(d, "raw.csv")) for d in sup.values()):
        print("[sync_compare] superseded synchronised runs not found, skipped")
        return
    print("[superseded GPE-synchronised runs]")
    PREFIX = "sync_"
    try:
        smt_pairs(sup["smt_pairs"]); smt_sweep(sup["smt_sweep"]); thp_sweep(sup["thp_sweep"])
        interaction(sup["interaction"]); smt_ports(sup["smt_ports"])
    finally:
        PREFIX = ""
    items = [
        ("smt", "fma\\_indep pair, sibling (slowdown)", "smt_pairs.csv", "rslow_median", dict(primary="fma_indep", co="fma_indep", place="sib")),
        ("smt", "fma\\_indep + fma\\_dep sibling", "smt_pairs.csv", "rslow_median", dict(primary="fma_indep", co="fma_dep", place="sib")),
        ("smt", "chase 192K pair, sibling", "smt_pairs.csv", "rslow_median", dict(primary="chase@192k", co="chase@192k", place="sib")),
        ("smt", "DRAM chase pair, sibling", "smt_pairs.csv", "rslow_median", dict(primary="chase@512m", co="chase@512m", place="sib")),
        ("smt", "stream + fma\\_dep sibling", "smt_pairs.csv", "rslow_median", dict(primary="stream@512m", co="fma_dep", place="sib")),
        ("smt", "stream pair, sibling", "smt_pairs.csv", "rslow_median", dict(primary="stream@512m", co="stream@512m", place="sib")),
        ("smt", "chase 224K twin, sibling (sweep)", "smt_sweep.csv", "rslow_median", dict(label="224k", place="sib")),
        ("smt", "chase 16M twin, other core (sweep)", "smt_sweep.csv", "rslow_median", dict(label="16m", place="other")),
        ("thp", "THP speedup, chase 1M", "thp_speedup.csv", "speedup_median", dict(kernel="chase", label="1m")),
        ("thp", "THP speedup, chase 1G", "thp_speedup.csv", "speedup_median", dict(kernel="chase", label="1g")),
        ("thp", "THP speedup, chase 4G", "thp_speedup.csv", "speedup_median", dict(kernel="chase", label="4g")),
        ("thp", "THP speedup, gather 4G", "thp_speedup.csv", "speedup_median", dict(kernel="gather", label="4g")),
        ("thp", "walks/hop, chase 4G, 2M pages", "thp_sweep.csv", "walks_median", dict(kernel="chase", label="4g", pages="2m")),
        ("int", "2M walks/hop, 2G, hungry sibling", "interaction.csv", "walks_median", dict(label="2g", pages="2m", cond="chase_same-sib")),
        ("int", "4K walk cycles/hop, 2G, hungry sibling", "interaction.csv", "walkcyc_median", dict(label="2g", pages="4k", cond="chase_same-sib")),
        ("int", "huge-page benefit, 2G, alone", "interaction_benefit.csv", "benefit", dict(label="2g", cond="alone")),
        ("int", "huge-page benefit, 2G, hungry sibling", "interaction_benefit.csv", "benefit", dict(label="2g", cond="chase_same-sib")),
    ]
    out = []
    for grp, name, f, col, kv in items:
        old = pick(read_csv("sync_" + f), col, **kv)
        new = pick(read_csv(f), col, **kv)
        out.append({"group": grp, "key": f"{grp}{len(out)}", "item": name.replace(", ", "; "), "sync": old, "free": new,
                    "change_pct": 100.0 * (new / old - 1) if old == old and old and new == new else ""})
    # share of stolen windows
    for e in ("smt_pairs", "smt_sweep", "thp_sweep", "interaction"):
        nd = newest(e)
        if not nd:
            continue
        o, om = stolen_share(sup[e])
        n, nm = stolen_share(nd if e != "interaction" or not newest("interaction4k") else [nd, newest("interaction4k")])
        out.append({"group": "stolen", "key": "stolen-" + e, "item": f"{e.replace('_', chr(92) + '_')}: windows with run fraction $<$0.95 (\\%)",
                    "sync": o, "free": n, "change_pct": ""})
    write("rerun_compare.csv", out, ["group", "key", "item", "sync", "free", "change_pct"])


def main():
    run = None
    if len(sys.argv) > 2 and sys.argv[1] == "--run":
        run = sys.argv[2]
    used = []
    dirs = []
    for exp, fn in (("smt_pairs", smt_pairs), ("smt_ports", smt_ports), ("smt_sweep", smt_sweep), ("thp_sweep", thp_sweep),
                    ("fault", fault), ("interaction", interaction), ("pitfall", pitfall)):
        d = newest(exp, run)
        if not d:
            print(f"[{exp}] no raw data, skipped")
            continue
        print(f"[{exp}] {os.path.relpath(d, ROOT)}")
        used.append({"experiment": exp, "run": os.path.basename(d)})
        if exp == "interaction":
            d4 = newest("interaction4k", run)
            if d4:
                print(f"[interaction4k] {os.path.relpath(d4, ROOT)}")
                used.append({"experiment": "interaction4k", "run": os.path.basename(d4)})
                dirs.append(("interaction4k", d4))
                d = [d, d4]
        fn(d)
        dirs.append((exp, d if isinstance(d, str) else d[0]))
    sup = os.path.join(RAW, "superseded", "smt_pairs_20261210-194315")
    if os.path.exists(os.path.join(sup, "raw.csv")):
        print("[superseded smt_pairs, no GPE synchronisation]")
        smt_pairs(sup, prefix="superseded_")
    sanity(dirs)
    sync_compare()
    validate_summary()
    write("runs.csv", used, ["experiment", "run"])


if __name__ == "__main__":
    main()
