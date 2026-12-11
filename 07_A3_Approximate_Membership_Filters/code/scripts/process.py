#!/usr/bin/env python3
"""process.py — reduce A3 raw runs to the processed CSVs read by the report (stdlib only).

    scripts/process.py [--data DIR] [--run EXP=YYYYmmdd-HHMMSS ...]

For each experiment the NEWEST raw run directory data/raw/<exp>/<ts>/ is used unless
--run pins one. Repetitions are reduced to median / q25 / q75 (linear interpolation, the
same definition as 00_common tools/summarize). False-positive rates are POOLED over
repetitions (sum of false positives / sum of negative probes) with a Wilson 95 % interval.
Writes data/processed/*.csv and data/processed/runs.csv (which raw run fed which file).
"""
import argparse
import csv
import glob
import math
import os
import sys
from collections import defaultdict

Z = 1.959963984540054


def quant(v, p):
    v = sorted(v)
    if not v:
        return float("nan")
    if len(v) == 1:
        return v[0]
    i = p * (len(v) - 1)
    lo = int(i)
    if lo + 1 >= len(v):
        return v[-1]
    return v[lo] + (i - lo) * (v[lo + 1] - v[lo])


def med(v):
    return quant(v, 0.5)


def wilson(x, n):
    if n == 0:
        return float("nan"), float("nan"), float("nan")
    p = x / n
    d = 1 + Z * Z / n
    c = (p + Z * Z / (2 * n)) / d
    h = Z * math.sqrt(p * (1 - p) / n + Z * Z / (4 * n * n)) / d
    return p, max(0.0, c - h), c + h


def fnum(x):
    try:
        v = float(x)
    except (TypeError, ValueError):
        return float("nan")
    return v


def fmt(x):
    if isinstance(x, (str, bool)):
        return str(int(x)) if isinstance(x, bool) else x
    if isinstance(x, int):
        return str(x)
    if x is None or math.isnan(x) or math.isinf(x):
        return "nan"
    return "%.7g" % x


def write(path, header, rows):
    with open(path, "w", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(header)
        for r in rows:
            w.writerow([fmt(x) for x in r])
    print("  wrote", os.path.relpath(path), "(%d rows)" % len(rows))


def read(path):
    with open(path, newline="") as fh:
        return list(csv.DictReader(fh))


def stats3(vals):
    return [med(vals), quant(vals, 0.25), quant(vals, 0.75)]


def family(name):
    for f in ("bbloom", "bloom", "xor", "cuckoo"):
        if name.startswith(f):
            return f
    return name


# ------------------------------------------------------------------ theory (same models as amq.c)
def theory_bloom(b, k):
    return (1 - math.exp(-k / b)) ** k


def theory_bbloom(b, k):
    lam = 512.0 / b
    jmax = int(lam + 14 * math.sqrt(lam) + 40)
    q = math.log1p(-1 / 512)
    logp, s = -lam, 0.0
    for j in range(jmax + 1):
        s += math.exp(logp) * (-math.expm1(k * j * q)) ** k
        logp += math.log(lam) - math.log(j + 1)
    return s


def exact_bbloom(b, k, m=512):
    """Blocked-Bloom FPR WITHOUT the 'expected fill' approximation: inside a block, the number X of
    set bits after t = k*j uniform throws has the occupancy distribution (DP below); a negative
    matches with probability E[(X/m)^k] >= (E[X]/m)^k (Jensen), which the textbook formula uses."""
    lam = m / b
    jmax = int(lam + 14 * math.sqrt(lam) + 40)
    dist = [0.0] * (m + 1)
    dist[0] = 1.0
    res, logp = 0.0, -lam
    for t in range(k * jmax + 1):
        if t % k == 0:
            res += math.exp(logp) * sum(p * (x / m) ** k for x, p in enumerate(dist) if p)
            logp += math.log(lam) - math.log(t // k + 1)
        nd = [0.0] * (m + 1)
        for x, p in enumerate(dist):
            if p < 1e-300:
                continue
            nd[x] += p * x / m
            if x < m:
                nd[x + 1] += p * (m - x) / m
        dist = nd
    return res


def opt(fun, b):
    return min((fun(b, k), k) for k in range(1, 30))


def theory_rows():
    rows = []
    b = 2.0
    while b <= 34.0 + 1e-9:
        fb, kb = opt(theory_bloom, b)
        fbb, kbb = opt(theory_bbloom, b)
        f_xor = 2 ** (-(b / 1.23))                   # f = b / 1.23 bits per slot
        a = 0.95                                     # cuckoo at load 0.95: b = f / a
        f_ck = 8 * a / 2 ** (a * b)
        rows.append([b, fb, kb, fbb, kbb, fbb / fb, f_xor, f_ck])
        b += 0.25
    return rows


# ------------------------------------------------------------------ runs
class Runs:
    def __init__(self, data, pins):
        self.data = data
        self.pins = pins
        self.used = []

    def latest(self, exp):
        if exp in self.pins:
            d = os.path.join(self.data, "raw", exp, self.pins[exp])
            return d if os.path.isdir(d) else None
        ds = sorted(d for d in glob.glob(os.path.join(self.data, "raw", exp, "*")) if os.path.isdir(d))
        return ds[-1] if ds else None

    def get(self, exp, fname, out):
        d = self.latest(exp)
        if not d or not os.path.exists(os.path.join(d, fname)):
            return None
        self.used.append([out, exp, os.path.basename(d), fname])
        return read(os.path.join(d, fname))


def perfstat_rows(runs):
    rows = []
    for exp in ("fpr", "lookup", "lookup_branch", "cuckoo", "cuckoo_big", "build", "thp", "threads", "pitfall"):
        d = runs.latest(exp)
        if not d:
            continue
        for p in sorted(glob.glob(os.path.join(d, "perfstat_*.txt")), key=lambda s: int(s.rsplit("_", 1)[1][:-4])):
            vals = {}
            with open(p) as fh:
                for line in fh:
                    parts = line.strip().split(",")
                    if len(parts) >= 3 and parts[0] and parts[0][0].isdigit():
                        vals[parts[2].split(":")[0]] = float(parts[0])
            cyc = vals.get("cycles")
            tc = vals.get("task-clock")                  # msec
            ins = vals.get("instructions")
            if cyc and tc:
                rows.append([exp, os.path.basename(d), int(p.rsplit("_", 1)[1][:-4]), tc / 1000.0,
                             cyc / (tc * 1e6), ins / cyc if ins else float("nan")])
    return rows


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--data", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "data"))
    ap.add_argument("--run", action="append", default=[])
    a = ap.parse_args()
    pins = dict(r.split("=", 1) for r in a.run)
    data = os.path.abspath(a.data)
    out = os.path.join(data, "processed")
    os.makedirs(out, exist_ok=True)
    runs = Runs(data, pins)
    P = lambda n: os.path.join(out, n)

    write(P("theory.csv"), ["bits", "bloom_fpr", "bloom_k", "bbloom_fpr", "bbloom_k", "bbloom_penalty", "xor_fpr",
                            "cuckoo95_fpr"], theory_rows())

    # -------------------------------------------------------------- fpr
    raw = runs.get("fpr", "raw.csv", "fpr.csv")
    if raw:
        g = defaultdict(list)
        for r in raw:
            g[(r["spec"], int(r["n_nominal"]))].append(r)
        rows = []
        for (spec, nn), rs in sorted(g.items(), key=lambda t: (family(t[0][0]), t[0][0], t[0][1])):
            fp = sum(int(r["false_pos"]) for r in rs)
            neg = sum(int(r["negatives"]) for r in rs)
            p, lo, hi = wilson(fp, neg)
            th = med([fnum(r["theory_fpr"]) for r in rs])
            target = float(spec.split(":")[1]) if ":" in spec else float("nan")
            rows.append([rs[0]["filter"], spec, family(rs[0]["filter"]), target, int(rs[0]["fbits"]), nn,
                         int(rs[0]["n"]), med([fnum(r["bits_per_entry"]) for r in rs]),
                         med([fnum(r["load"]) for r in rs]), int(rs[0]["k"]), fp, neg, p, lo, hi, th,
                         p / th if th else float("nan"), sum(int(r["false_neg"]) for r in rs),
                         sum(int(r["failed_inserts"]) for r in rs), len(rs),
                         med([fnum(r["build_s"]) for r in rs]),
                         "cuckoo95" if "~" in spec else family(rs[0]["filter"]),
                         spec.replace("~0.95", "at95")])
        ex = []
        for r in rows:
            if r[2] == "bbloom":
                e = exact_bbloom(r[7], r[9])
                ex.append([r[1], r[5], r[7], r[9], r[15], e, e / r[15], r[12], r[13], r[14], r[12] / r[15], r[12] / e])
        write(P("bbloom_exact.csv"), ["spec", "n_nominal", "bits_per_entry", "k", "model_fpr", "exact_fpr",
                                      "exact_over_model", "fpr", "fpr_lo", "fpr_hi", "meas_over_model",
                                      "meas_over_exact"], ex)
        # validation summary: measured vs model over every configuration (blocked Bloom vs the exact model)
        exm = {(e[0], e[1]): e[5] for e in ex}
        inside, ratios, probes = 0, [], 0
        for r in rows:
            model = exm.get((r[1], r[5]), r[15])
            ratios.append(r[12] / model)
            inside += r[13] <= model <= r[14]
            probes += r[11]
        write(P("validation.csv"), ["configs", "probes", "false_neg_total", "model_in_ci", "ratio_min", "ratio_max",
                                    "failed_inserts_total"],
              [[len(rows), probes, sum(r[17] for r in rows), inside, min(ratios), max(ratios), sum(r[18] for r in rows)]])
        write(P("fpr.csv"), ["filter", "spec", "family", "target", "fbits", "n_nominal", "n", "bits_per_entry", "load",
                             "k", "false_pos", "negatives", "fpr", "fpr_lo", "fpr_hi", "theory_fpr", "meas_over_theory",
                             "false_neg", "failed_inserts", "reps", "build_s", "group", "id"], rows)
    raw = runs.get("fpr", "raw_sweep.csv", "fpr_sweep.csv")
    if raw:
        g = defaultdict(list)
        for r in raw:
            g[(r["filter"], float(r["spec"].split("@")[1]))].append(r)
        rows = []
        for (flt, b), rs in sorted(g.items()):
            fp = sum(int(r["false_pos"]) for r in rs)
            neg = sum(int(r["negatives"]) for r in rs)
            p, lo, hi = wilson(fp, neg)
            th = med([fnum(r["theory_fpr"]) for r in rs])
            rows.append([flt, b, med([fnum(r["bits_per_entry"]) for r in rs]), int(rs[0]["k"]), fp, neg, p, lo, hi,
                         th, p / th, sum(int(r["false_neg"]) for r in rs)])
        for r in rows:   # exact occupancy model for the blocked rows
            r.append(exact_bbloom(r[2], r[3]) if r[0] == "bbloom" else float("nan"))
        write(P("fpr_sweep.csv"), ["filter", "bits", "bits_per_entry", "k", "false_pos", "negatives", "fpr", "fpr_lo",
                                   "fpr_hi", "theory_fpr", "meas_over_theory", "false_neg", "exact_fpr"], rows)
        # blocked-vs-classic penalty at equal bits (measured)
        by = defaultdict(dict)
        for r in rows:
            by[r[1]][r[0]] = r
        pen = []
        for b in sorted(by):
            if "bbloom" in by[b] and "bloom" in by[b]:
                pen.append([b, by[b]["bbloom"][6], by[b]["bloom"][6], by[b]["bbloom"][6] / by[b]["bloom"][6],
                            by[b]["bbloom"][9] / by[b]["bloom"][9]])
        write(P("bloom_penalty.csv"), ["bits", "bbloom_fpr", "bloom_fpr", "penalty_meas", "penalty_theory"], pen)

    # -------------------------------------------------------------- lookup (+ branch counters, thp)
    def lookup_rows(raw, keys, extra):
        g = defaultdict(list)
        for r in raw:
            g[tuple(r[k] for k in keys)].append(r)
        rows = []
        for kk, rs in g.items():
            q = float(rs[0]["queries"])
            per = lambda col: [fnum(r[col]) / q for r in rs]
            row = list(kk)
            row += [family(rs[0]["filter"]), med([fnum(r["bits_per_entry"]) for r in rs]),
                    int(rs[0]["bytes"]) / 2 ** 20, min(fnum(r["thp_frac"]) for r in rs)]
            for col in ("mops", "ns_per_lookup", "lat_p50_ns", "lat_p95_ns", "lat_p99_ns", "lat_p999_ns"):
                row += stats3([fnum(r[col]) for r in rs])
            row += stats3([fnum(r["eff_ghz"]) for r in rs])
            row += [med(per("cycles")), med(per("instructions")), med(per("ev2")), med(per("ev3"))]
            row += [med([fnum(r["timer_ovh_cyc"]) for r in rs]), med([fnum(r["tsc_ghz"]) for r in rs])]
            # every positive query must hit: count reps with hits < expected (false negatives)
            row += [sum(1 for r in rs if int(r["hits"]) < int(r["expected_hits_min"])), len(rs)]
            row += extra(rs)
            rows.append(row)
        order = {"bbloom": 0, "bloom": 1, "xor8": 2, "xor12": 3, "xor16": 4, "cuckoo8": 5, "cuckoo12": 6, "cuckoo16": 7}

        def sk(x):
            if x.isdigit():
                return (0, int(x), "")
            return (1, order.get(x, 99), x)
        rows.sort(key=lambda r: tuple(sk(x) for x in r[:len(keys)]))
        hdr = list(keys) + ["family", "bits_per_entry", "footprint_mib", "thp_frac_min"]
        for col in ("mops", "ns", "p50", "p95", "p99", "p999", "ghz"):
            hdr += [col + "_median", col + "_q25", col + "_q75"]
        return rows, hdr

    def misses(rs):
        return []

    raw = runs.get("lookup", "raw.csv", "lookup.csv")
    if raw:
        rows, hdr = lookup_rows(raw, ("n", "filter", "neg_share"), misses)
        hdr += ["cyc_per_q", "ins_per_q", "llc_per_q", "dtlb_per_q", "timer_ovh_cyc", "tsc_ghz", "fn_reps", "reps"]
        write(P("lookup.csv"), hdr, rows)
        # negative-vs-positive ratio and MLP ratio per (n, filter)
        idx = {(r[0], r[1], r[2]): r for r in rows}
        ns_col = hdr.index("ns_median")
        p50_col = hdr.index("p50_median")
        rat = []
        for (n, f, s), r in sorted(idx.items(), key=lambda t: (int(t[0][0]), t[0][1])):
            if s != "0":
                continue
            r90 = idx.get((n, f, "90"))
            r50 = idx.get((n, f, "50"))
            rat.append([n, f, r[ns_col], r50[ns_col] if r50 else float("nan"), r90[ns_col] if r90 else float("nan"),
                        (r90[ns_col] / r[ns_col]) if r90 else float("nan"),
                        r[p50_col] / r[ns_col], r[hdr.index("footprint_mib")]])
        # least-squares fit ns/lookup = a + b * instructions/lookup at 40 M (all shares), with and without classic Bloom
        ic, nc = hdr.index("ins_per_q"), hdr.index("ns_median")
        fits = []
        for label, excl in (("all", ()), ("no_bloom", ("bloom",))):
            pts = [(r[ic], r[nc]) for r in rows if r[0] == "40000000" and r[1] not in excl]
            if len(pts) >= 3:
                mx = sum(p[0] for p in pts) / len(pts)
                my = sum(p[1] for p in pts) / len(pts)
                sxx = sum((p[0] - mx) ** 2 for p in pts)
                sxy = sum((p[0] - mx) * (p[1] - my) for p in pts)
                syy = sum((p[1] - my) ** 2 for p in pts)
                b = sxy / sxx
                fits.append([label, len(pts), b, my - b * mx, sxy / math.sqrt(sxx * syy)])
        write(P("ins_fit.csv"), ["set", "points", "slope_ns_per_ins", "intercept_ns", "r"], fits)
        # ranges across filters and negative shares, per set size and filter group (quoted in the text)
        H = {c: hdr.index(c) for c in hdr}
        groups = {"all": None, "xor_cuckoo": ("xor8", "xor12", "xor16", "cuckoo8", "cuckoo12", "cuckoo16"),
                  "bloom": ("bbloom", "bloom")}
        tail = []
        for n in sorted({r[0] for r in rows}, key=int):
            for g, members in groups.items():
                rs = [r for r in rows if r[0] == n and (members is None or r[1] in members)]
                if not rs:
                    continue
                def rng(f):
                    v = [f(r) for r in rs]
                    v = [x for x in v if x == x]
                    return [min(v), max(v)] if v else [float("nan")] * 2
                rs0 = [r for r in rs if r[2] == "0"]
                pb = [r[H["p50_median"]] / r[H["ns_median"]] for r in rs0]
                tail.append([n, g] + rng(lambda r: r[H["p50_median"]]) + rng(lambda r: r[H["p95_median"]])
                            + rng(lambda r: r[H["p99_median"]]) + rng(lambda r: r[H["p999_median"]])
                            + rng(lambda r: r[H["p99_median"]] / r[H["p50_median"]])
                            + [min(pb) if pb else float("nan"), max(pb) if pb else float("nan")]
                            + rng(lambda r: r[H["dtlb_per_q"]]) + rng(lambda r: r[H["ins_per_q"]])
                            + rng(lambda r: r[H["llc_per_q"]]))
        write(P("lookup_tail.csv"), ["n", "group", "p50_min", "p50_max", "p95_min", "p95_max", "p99_min", "p99_max",
                                     "p999_min", "p999_max", "p99_over_p50_min", "p99_over_p50_max",
                                     "p50_over_batch_min", "p50_over_batch_max", "dtlb_min", "dtlb_max",
                                     "ins_min", "ins_max", "llc_min", "llc_max"], tail)
        write(P("lookup_ratio.csv"), ["n", "filter", "ns_pos", "ns_mix50", "ns_neg90", "neg90_over_pos",
                                      "p50_over_batch", "footprint_mib"], rat)
    raw = runs.get("lookup_branch", "raw.csv", "lookup_branch.csv")
    if raw:
        rows, hdr = lookup_rows(raw, ("n", "filter", "neg_share"), misses)
        hdr += ["cyc_per_q", "ins_per_q", "brmiss_per_q", "l1dmiss_per_q", "timer_ovh_cyc", "tsc_ghz", "fn_reps", "reps"]
        write(P("lookup_branch.csv"), hdr, rows)
    raw = runs.get("thp", "raw.csv", "thp.csv")
    if raw:
        rows, hdr = lookup_rows(raw, ("filter", "thp"), misses)
        hdr += ["cyc_per_q", "ins_per_q", "llc_per_q", "dtlb_per_q", "timer_ovh_cyc", "tsc_ghz", "fn_reps", "reps"]
        for r in rows:
            r[1] = {"1": "on", "2": "off"}.get(r[1], r[1])
        write(P("thp.csv"), hdr, rows)
        on = {r[0]: r for r in rows if r[1] == "on"}
        off = {r[0]: r for r in rows if r[1] == "off"}
        ns_col, dt = hdr.index("ns_median"), hdr.index("dtlb_per_q")
        tr = [[f, on[f][ns_col], off[f][ns_col], off[f][ns_col] / on[f][ns_col], on[f][dt], off[f][dt],
               on[f][hdr.index("thp_frac_min")], off[f][hdr.index("thp_frac_min")]] for f in on if f in off]
        write(P("thp_ratio.csv"), ["filter", "ns_on", "ns_off", "off_over_on", "dtlb_on", "dtlb_off", "thp_frac_on",
                                   "thp_frac_off"], tr)

    # -------------------------------------------------------------- cuckoo load factor
    for exp, tag in (("cuckoo", "small"), ("cuckoo_big", "big")):
        raw = runs.get(exp, "raw.csv", "cuckoo_%s.csv" % tag)
        if not raw:
            continue
        g = defaultdict(list)
        summ = defaultdict(list)
        for r in raw:
            if r["phase"] == "summary":
                summ[int(r["fbits"])].append(r)
            else:
                g[(r["phase"], int(r["fbits"]), int(r["step"]))].append(r)
        rows = []
        for (ph, fb, st), rs in sorted(g.items()):
            ops = [fnum(r["ops"]) for r in rs]
            fail = [fnum(r["failed"]) / fnum(r["ops"]) for r in rs]
            row = [ph, fb, int(rs[0]["nbuckets"]), st, med([fnum(r["load_before"]) for r in rs]),
                   med([fnum(r["load_after"]) for r in rs]), med(ops)]
            row += stats3([fnum(r["ns_per_op"]) for r in rs])
            row += [med([fnum(r["evictions_per_insert"]) for r in rs]), med(fail), max(fail)]
            if ph == "insert":
                fp = sum(int(r["false_pos"]) for r in rs)
                neg = sum(int(r["neg_probes"]) for r in rs)
                p, lo, hi = wilson(fp, neg)
                row += [p, lo, hi, med([fnum(r["theory_fpr"]) for r in rs])]
            else:
                row += [float("nan")] * 4
            row += [len(rs)]
            rows.append(row)
        write(P("cuckoo_%s.csv" % tag), ["phase", "fbits", "nbuckets", "step", "load_before", "load_after", "ops",
                                         "ns_median", "ns_q25", "ns_q75", "evict_per_insert", "fail_frac",
                                         "fail_frac_max", "fpr", "fpr_lo", "fpr_hi", "theory_fpr", "reps"], rows)
        srows = []
        for fb, rs in sorted(summ.items()):
            ff = [fnum(r["first_fail_load"]) for r in rs]
            srows.append([fb, int(rs[0]["nbuckets"]), med(ff), min(ff), max(ff),
                          med([fnum(r["load_after"]) for r in rs]),
                          med([fnum(r["evictions_per_insert"]) for r in rs]),
                          sum(int(r["failed"]) for r in rs), sum(int(r["false_pos"]) for r in rs),
                          sum(int(r["neg_probes"]) for r in rs), len(rs)])
        write(P("cuckoo_%s_summary.csv" % tag), ["fbits", "nbuckets", "first_fail_load", "first_fail_min",
                                                 "first_fail_max", "final_load", "evict_per_insert_overall",
                                                 "failed_total", "false_neg_total", "left_after_delete", "reps"], srows)

    # -------------------------------------------------------------- build
    raw = runs.get("build", "raw.csv", "build.csv")
    if raw:
        g = defaultdict(list)
        for r in raw:
            g[(r["filter"], int(r["n"]))].append(r)
        rows = []
        for (f, n), rs in sorted(g.items()):
            ok = [r for r in rs if r["build_s"] != "NA"]
            rows.append([f, family(f), n] + stats3([fnum(r["ns_per_key"]) for r in ok]) +
                        stats3([fnum(r["mkeys_per_s"]) for r in ok]) +
                        [med([fnum(r["tries"]) for r in ok]), max(int(r["tries"]) for r in ok),
                         med([fnum(r["bits_per_entry"]) for r in ok]), len(rs) - len(ok), len(rs),
                         med([fnum(r["build_s"]) for r in ok])])
        write(P("build.csv"), ["filter", "family", "n", "ns_median", "ns_q25", "ns_q75", "mkeys_median", "mkeys_q25",
                               "mkeys_q75", "tries_median", "tries_max", "bits_per_entry", "failed_builds", "reps",
                               "build_s_median"], rows)

    # -------------------------------------------------------------- threads
    raw = runs.get("threads", "raw.csv", "threads.csv")
    if raw:
        g = defaultdict(list)
        for r in raw:
            g[(int(r["n"]), r["filter"], int(r["threads"]))].append(r)
        base = {(n, f): med([fnum(r["agg_mops"]) for r in rs]) for (n, f, t), rs in g.items() if t == 1}
        rows = []
        for (n, f, t), rs in sorted(g.items()):
            m = stats3([fnum(r["agg_mops"]) for r in rs])
            b = base.get((n, f), float("nan"))
            phys = min(t, 8)
            # filter cache lines touched per lookup (blocked Bloom 1, cuckoo 2 buckets, XOR 3 slots) -> line traffic
            lines = 1 if f == "bbloom" else 2 if f.startswith("cuckoo") else 3 if f.startswith("xor") else float("nan")
            rows.append([n, f, t] + m + [m[0] / b, m[0] / b / phys, all(r["all_pinned"] == "1" for r in rs), len(rs),
                         m[0] * lines * 64 / 1000.0])
        write(P("threads.csv"), ["n", "filter", "threads", "mops_median", "mops_q25", "mops_q75", "speedup",
                                 "eff_per_core", "pinned", "reps", "line_gbs"], rows)

    # -------------------------------------------------------------- pitfall
    raw = runs.get("pitfall", "raw_fpr.csv", "pitfall_fpr.csv")
    if raw:
        g = defaultdict(list)
        for r in raw:
            g[(r["spec"], int(r["n_nominal"]))].append(r)
        rows = []
        for (spec, nn), rs in sorted(g.items()):
            fp = sum(int(r["false_pos"]) for r in rs)
            neg = sum(int(r["negatives"]) for r in rs)
            p, lo, hi = wilson(fp, neg)
            th = med([fnum(r["theory_fpr"]) for r in rs])
            rows.append([spec, rs[0]["filter"], nn, med([fnum(r["bits_per_entry"]) for r in rs]),
                         int(rs[0]["k"]), med([fnum(r["load"]) for r in rs]), fp, neg, p, lo, hi, th, p / th,
                         sum(int(r["false_neg"]) for r in rs), len(rs)])
        write(P("pitfall_fpr.csv"), ["spec", "filter", "n", "bits_per_entry", "k", "load_or_bitsset", "false_pos",
                                     "negatives", "fpr", "fpr_lo", "fpr_hi", "theory_fpr", "meas_over_theory",
                                     "false_neg", "reps"], rows)
    raw = runs.get("pitfall", "raw_overfill.csv", "overfill.csv")
    if raw:
        g = defaultdict(list)
        for r in raw:
            g[(r["variant"], int(r["fbits"]))].append(r)
        rows = []
        for (v, fb), rs in sorted(g.items()):
            rows.append([v, fb, int(rs[0]["nbuckets"]), int(rs[0]["attempted"]),
                         med([fnum(r["reported_ok"]) for r in rs]), med([fnum(r["reported_failed"]) for r in rs]),
                         med([fnum(r["first_fail_load"]) for r in rs]), med([fnum(r["final_load"]) for r in rs]),
                         med([fnum(r["lost_victims"]) for r in rs]), med([fnum(r["false_neg_reported_ok"]) for r in rs]),
                         min(int(r["false_neg_reported_ok"]) for r in rs), max(int(r["false_neg_reported_ok"]) for r in rs),
                         med([fnum(r["false_neg_any_reported_ok_pct"]) for r in rs]), len(rs)])
        write(P("overfill.csv"), ["variant", "fbits", "nbuckets", "attempted", "reported_ok", "reported_failed",
                                  "first_fail_load", "final_load", "lost_victims", "false_neg", "false_neg_min",
                                  "false_neg_max", "false_neg_pct", "reps"], rows)
    raw = runs.get("pitfall", "raw_timer.csv", "timer.csv")
    if raw:
        g = defaultdict(list)
        for r in raw:
            g[(int(r["n"]), r["filter"], r["timer"])].append(r)
        rows = []
        for (n, f, t), rs in sorted(g.items()):
            ov = med([fnum(r["overhead_ns"]) for r in rs])
            raw50 = med([fnum(r["raw_p50_ns"]) for r in rs])
            rows.append([n, f, t, ov, raw50, med([fnum(r["raw_p99_ns"]) for r in rs]),
                         med([fnum(r["corr_p50_ns"]) for r in rs]), med([fnum(r["corr_p99_ns"]) for r in rs]),
                         med([fnum(r["batch_ns_per_lookup"]) for r in rs]), ov / raw50 * 100,
                         raw50 / med([fnum(r["batch_ns_per_lookup"]) for r in rs]), len(rs)])
        write(P("timer.csv"), ["n", "filter", "timer", "overhead_ns", "raw_p50_ns", "raw_p99_ns", "corr_p50_ns",
                               "corr_p99_ns", "batch_ns", "overhead_pct_of_raw", "raw_over_batch", "reps"], rows)

    d = runs.latest("tests")
    if d and os.path.exists(os.path.join(d, "make_test.txt")):
        import re
        txt = open(os.path.join(d, "make_test.txt")).read()
        m1 = re.search(r"amqtest: (\d+) passed, (\d+) failed", txt)
        m2 = re.search(r"amqtest --quick: (\d+) passed, (\d+) failed", txt)
        m3 = re.search(r"validate.sh: (\d+) passed, (\d+) failed", txt)
        nf = len(re.findall(r"^PASS .*no false negatives", txt, re.M))
        runs.used.append(["tests.csv", "tests", os.path.basename(d), "make_test.txt"])
        write(P("tests.csv"), ["unit_pass", "unit_fail", "san_pass", "san_fail", "gate_pass", "gate_fail", "fn_checks"],
              [[int(m1.group(1)) if m1 else -1, int(m1.group(2)) if m1 else -1,
                int(m2.group(1)) if m2 else -1, int(m2.group(2)) if m2 else -1,
                int(m3.group(1)) if m3 else -1, int(m3.group(2)) if m3 else -1, nf]])

    ps = perfstat_rows(runs)
    write(P("perfstat.csv"), ["experiment", "run", "invocation", "task_s", "eff_ghz", "ipc"], ps)
    # effective frequency summary: every lookup batch (in-process counters) and every perf-stat'ed invocation
    fr = []
    ghz = []
    nb = nfn = 0
    for exp in ("lookup", "lookup_branch", "thp"):
        d = runs.latest(exp)
        if d and os.path.exists(os.path.join(d, "raw.csv")):
            rr = read(os.path.join(d, "raw.csv"))
            ghz += [fnum(r["eff_ghz"]) for r in rr if fnum(r["eff_ghz"]) == fnum(r["eff_ghz"])]
            nb += len(rr)
            nfn += sum(1 for r in rr if int(r["hits"]) < int(r["expected_hits_min"]))
    write(P("lookupcheck.csv"), ["batches", "fn_batches"], [[nb, nfn]])
    if ghz:
        fr.append(["lookup", len(ghz), med(ghz), quant(ghz, 0.25), quant(ghz, 0.75), min(ghz), max(ghz)])
    g2 = [r[4] for r in ps]
    if g2:
        fr.append(["all_perfstat", len(g2), med(g2), quant(g2, 0.25), quant(g2, 0.75), min(g2), max(g2)])
    write(P("freq.csv"), ["what", "count", "ghz_median", "ghz_q25", "ghz_q75", "ghz_min", "ghz_max"], fr)
    # wall-clock budget per experiment: newest file in the run directory minus the directory timestamp
    import datetime
    bud = []
    for exp in ("fpr", "lookup", "lookup_branch", "cuckoo", "cuckoo_big", "build", "thp", "threads", "pitfall"):
        d = runs.latest(exp)
        if not d:
            continue
        t0 = datetime.datetime.strptime(os.path.basename(d), "%Y%m%d-%H%M%S").timestamp()
        t1 = max(os.path.getmtime(f) for f in glob.glob(os.path.join(d, "*")))
        bud.append([exp, os.path.basename(d), (t1 - t0) / 60.0])
    if bud:
        bud.append(["total", "", sum(b[2] for b in bud)])
    write(P("budget.csv"), ["experiment", "run", "minutes"], bud)
    write(P("runs.csv"), ["processed", "experiment", "run", "raw_file"], runs.used)
    return 0


if __name__ == "__main__":
    sys.exit(main())
