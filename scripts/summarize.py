#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Summarize a results directory written by round7.sh or supp7.sh.

    summarize.py <dir> health            were there failed runs or requests?
    summarize.py <dir> sched depth 0.5   throughput and CPU per phase of a
                                         schedule (depth, drift, share,
                                         reverse); 0.5 = seconds left out at
                                         the start of each phase
    summarize.py <dir> static            the fixed workloads, by queue depth
    summarize.py <dir> submit            the two submit policies compared
    summarize.py <dir> overhead          CPU per request against bare liburing
    summarize.py <dir> reg               registered against ordinary I/O
    summarize.py <dir> app               the buffer manager
    summarize.py <dir> switch depth_auto when each phase's lane was chosen
    summarize.py <dir> trace [glob]      noise in the 10 ms epochs

The directory is read as data; nothing in it is executed.
"""
import json, collections, sys, glob, os, re, statistics as st

def load(f):
    ts = collections.defaultdict(list); summ = collections.defaultdict(list); bad = 0
    for line in open(f):
        line = line.strip()
        if not line:
            continue
        try:
            d = json.loads(line)
        except Exception:
            bad += 1
            continue
        if d.get("error"):
            bad += 1
            continue
        (ts if d.get("ts") else summ)[d["mode"]].append(d)
    return ts, summ, bad

def pmeans(pts, key="iops", skip=1.0):
    out = {}
    for p in sorted({d["phase"] for d in pts}):
        pp = [d for d in pts if d["phase"] == p]; t0 = pp[0]["t"]
        v = [d[key] for d in pp if d["t"] >= t0 + skip] or [d[key] for d in pp]
        out[p] = sum(v) / len(v)
    return out

def pstd(pts, skip=1.0):
    """relative spread of the 100 ms samples within each phase"""
    out = {}
    for p in sorted({d["phase"] for d in pts}):
        pp = [d for d in pts if d["phase"] == p]; t0 = pp[0]["t"]
        v = [d["iops"] for d in pp if d["t"] >= t0 + skip] or [d["iops"] for d in pp]
        out[p] = (st.pstdev(v) / st.mean(v) * 100) if len(v) > 1 and st.mean(v) > 0 else 0
    return out

def lanes(pts):
    out = []
    for p in sorted({d["phase"] for d in pts}):
        c = collections.Counter(d.get("lane", "?") for d in pts if d["phase"] == p)
        n = sum(c.values()); top = c.most_common(2)
        out.append("+".join(f"{k[:5]}{v*100//n}" for k, v in top if v * 100 // n >= 10))
    return out

def variants(rdir, prefix):
    names = collections.OrderedDict()
    for f in sorted(glob.glob(f"{rdir}/{prefix}_*.jsonl")):
        base = os.path.basename(f)[len(prefix) + 1:-6]
        m = re.match(r"(.*)_r(\d+)$", base)
        names.setdefault(m.group(1) if m else base, []).append(f)
    return names

def sched(rdir, prefix, skip):
    names = variants(rdir, prefix)
    order = ["liburing_each", "liburing_wait", "irq", "iopoll", "hybrid", "sqpoll", "sqiopoll", "auto", "auto_klanes"]
    order += [n for n in names if n not in order]
    table = {}; info = {}
    for n in order:
        if n not in names:
            continue
        runs = []
        for f in names[n]:
            ts, summ, bad = load(f)
            if bad or not ts:
                print(f"!! {os.path.basename(f)}: {bad} bad lines, {len(ts)} series")
            for m in ts:
                runs.append((pmeans(ts[m], "iops", skip), pmeans(ts[m], "cores", skip), lanes(ts[m]),
                             summ[m][0] if summ.get(m) else {}, pstd(ts[m], skip), pmeans(ts[m], "p99_us", skip)))
        if not runs:
            continue
        ph = sorted(runs[0][0])
        mean = [st.mean(x[0][p] for x in runs) for p in ph]
        spr = [(max(x[0][p] for x in runs) - min(x[0][p] for x in runs)) / st.mean(x[0][p] for x in runs) * 100 for p in ph]
        cores = [st.mean(x[1][p] for x in runs) for p in ph]
        noise = [st.mean(x[4][p] for x in runs) for p in ph]
        p99 = [st.mean(x[5][p] for x in runs) for p in ph]
        table[n] = (mean, cores, spr, noise, p99); info[n] = runs
    print(f"{prefix.upper()} schedule: kIOPS per phase, mean of repeats (first {skip:g} s of each phase left out)")
    for n in table:
        mean, cores, spr, noise, p99 = table[n]
        print(f"{n:20}", " ".join(f"{m/1000:6.1f}" for m in mean), f"| avg {st.mean(mean)/1000:6.1f} | cores avg {st.mean(cores):.2f}",
              "| spread%", " ".join(f"{s:4.1f}" for s in spr), "| n", len(info[n]))
    print("\ncores per phase")
    for n in table:
        print(f"{n:20}", " ".join(f"{c:6.2f}" for c in table[n][1]))
    print("\nrelative spread of the 100 ms samples within a phase, %")
    for n in table:
        print(f"{n:20}", " ".join(f"{c:6.1f}" for c in table[n][3]))
    print("\np99 latency per phase, us")
    for n in table:
        print(f"{n:20}", " ".join(f"{c:6.0f}" for c in table[n][4]))
    print("\nwhat the library did (per repeat): lanes per phase | lane trials/wins | lazy epochs/epochs, submit trials/wins")
    for n in table:
        if n.startswith("liburing"):
            continue
        for i, x in enumerate(info[n]):
            s = x[3]
            print(f"{n:20} r{i+1}", " | ".join(x[2]) if n.startswith("auto") else "", "| lanes", s.get("probes"), "/", s.get("probe_wins"),
                  "| lazy", s.get("lazy_epochs"), "/", s.get("epochs"), "trials", s.get("lazy_trials"), "/", s.get("lazy_wins"), "| on trial", s.get("trial_epochs"))
    one = [n for n in ("liburing_each", "liburing_wait", "irq", "iopoll", "hybrid") if n in table]
    anyc = one + [n for n in ("sqpoll", "sqiopoll") if n in table]
    if not one:
        return
    nph = len(table[one[0]][0])
    orc1 = [max(table[n][0][p] for n in one) for p in range(nph)]
    orca = [max(table[n][0][p] for n in anyc) for p in range(nph)]
    print("\nbest fixed one-core mode per phase:", " ".join(f"{x/1000:6.1f}" for x in orc1), f"avg {st.mean(orc1)/1000:.1f}", [max(one, key=lambda n: table[n][0][p]) for p in range(nph)])
    print("best fixed mode of any kind      :", " ".join(f"{x/1000:6.1f}" for x in orca), f"avg {st.mean(orca)/1000:.1f}", [max(anyc, key=lambda n: table[n][0][p]) for p in range(nph)])
    print("\nper phase, % against the best fixed one-core mode | average | worst phase || average and worst against the best of any kind")
    for n in table:
        m = table[n][0]
        print(f"{n:20}", " ".join(f"{(m[p]/orc1[p]-1)*100:6.1f}" for p in range(nph)),
              f"| {(st.mean(m)/st.mean(orc1)-1)*100:6.1f} | {min((m[p]/orc1[p]-1)*100 for p in range(nph)):6.1f} || {(st.mean(m)/st.mean(orca)-1)*100:6.1f} {min((m[p]/orca[p]-1)*100 for p in range(nph)):6.1f}")

def cell(rows, **kw):
    r = [x for x in rows if all(x.get(k) == v for k, v in kw.items())]
    return f"{r[0]['iops']/1000:6.1f}({r[0]['cores']:.2f})" if r else "   --      "

def static(rdir):
    modes = ["liburing", "irq", "iopoll", "hybrid", "sqpoll", "sqiopoll", "auto"]
    print("QD sweep, no CPU work: kIOPS(cores) [max_batch 1 | 32]; autoK = controller with the kernel-thread lanes")
    print("qd  ", *[f"{m:>24}" for m in modes], f"{'autoK':>24}")
    for qd in (1, 2, 4, 8, 16, 32, 64, 128, 256):
        f, k = f"{rdir}/qd_{qd}_t0.jsonl", f"{rdir}/qdk_{qd}_t0.jsonl"
        if not os.path.exists(f):
            continue
        _, s, bad = load(f); _, kk, bad2 = load(k) if os.path.exists(k) else ({}, {}, 0)
        if bad or bad2:
            print(f"!! qd {qd}: {bad + bad2} bad lines")
        cells = [cell(s.get(m, []), max_batch=1) + " " + cell(s.get(m, []), max_batch=32) for m in modes]
        cells.append(cell(kk.get("auto", []), max_batch=1) + " " + cell(kk.get("auto", []), max_batch=32))
        print(f"{qd:<4}", *[f"{c:>24}" for c in cells])
        one = [x["iops"] for m in ("liburing", "irq", "iopoll", "hybrid") for x in s.get(m, [])]
        a = [x for x in s.get("auto", []) if x.get("max_batch") == 32]
        if one and a:
            t = sum(a[0]["lanes"].values()) or 1
            print(f"      auto(b32) vs best one-core {(a[0]['iops']/max(one)-1)*100:+.1f}%  lanes", {q: round(v / t, 2) for q, v in a[0]["lanes"].items() if v / t >= 0.05},
                  "lazy", a[0].get("lazy_epochs"), "/", a[0].get("epochs"), "p99", a[0].get("p99_us"))
    for qd in (32, 128):
        f, k = f"{rdir}/think_qd{qd}.jsonl", f"{rdir}/thinkk_qd{qd}.jsonl"
        if not os.path.exists(f):
            continue
        _, s, bad = load(f); _, kk, bad2 = load(k) if os.path.exists(k) else ({}, {}, 0)
        print(f"\nDepth {qd}, CPU work per request (ns): kIOPS(cores) [max_batch 1 | 32]" + (f"  !! {bad + bad2} bad lines" if bad or bad2 else ""))
        print("think", *[f"{m:>24}" for m in modes], f"{'autoK':>24}")
        for t in (500, 1000, 2000, 5000, 10000, 20000, 50000):
            cells = [cell(s.get(m, []), max_batch=1, think_ns=t) + " " + cell(s.get(m, []), max_batch=32, think_ns=t) for m in modes]
            cells.append(cell(kk.get("auto", []), max_batch=1, think_ns=t) + " " + cell(kk.get("auto", []), max_batch=32, think_ns=t))
            print(f"{t:<5}", *[f"{c:>24}" for c in cells])
            one = [x["iops"] for m in ("liburing", "irq", "iopoll", "hybrid") for x in s.get(m, []) if x.get("think_ns") == t]
            a = [x for x in s.get("auto", []) if x.get("max_batch") == 32 and x.get("think_ns") == t]
            if one and a:
                tt = sum(a[0]["lanes"].values()) or 1
                print(f"      auto(b32) vs best one-core {(a[0]['iops']/max(one)-1)*100:+.1f}%  lanes", {q: round(v / tt, 2) for q, v in a[0]["lanes"].items() if v / tt >= 0.05},
                      "lazy", a[0].get("lazy_epochs"), "/", a[0].get("epochs"))

def submit(rdir):
    print("The two submit policies on the interrupt lane: kIOPS(cores) rule | lazy | lazy vs rule %")
    for qd in (8, 32, 128):
        f0, f2 = f"{rdir}/submit_z0_qd{qd}.jsonl", f"{rdir}/submit_z2_qd{qd}.jsonl"
        if not (os.path.exists(f0) and os.path.exists(f2)):
            continue
        _, a, _ = load(f0); _, b, _ = load(f2)
        for t in (0, 500, 1000, 2000, 5000, 10000, 20000, 50000):
            x = [r for r in a.get("irq", []) if r.get("think_ns") == t]; y = [r for r in b.get("irq", []) if r.get("think_ns") == t]
            if x and y:
                print(f"  qd {qd:3} think {t:5}: {x[0]['iops']/1000:6.1f}({x[0]['cores']:.2f}) | {y[0]['iops']/1000:6.1f}({y[0]['cores']:.2f}) | {(y[0]['iops']/x[0]['iops']-1)*100:+6.1f}")

def app(rdir):
    for name in ("app.jsonl", "app_klanes.jsonl"):
        f = f"{rdir}/{name}"
        if not os.path.exists(f):
            continue
        ts, _, bad = load(f)
        print(f"{name}: ktx/s per phase: 0 cold 8x | 1 warming | 2 in-memory | 3 shift | 4 shared CPU | 5 8x" + (f"  !! {bad} bad lines" if bad else ""))
        for m in ts:
            pm = pmeans(ts[m], "tx_per_s"); pc = pmeans(ts[m], "cores")
            print(f"  {m:9}", " ".join(f"{pm[p]/1000:6.2f}" for p in sorted(pm)), "| cores", " ".join(f"{pc[p]:.2f}" for p in sorted(pc)), "|", " | ".join(lanes(ts[m])) if m == "auto" else "")

def health(rdir):
    files = sorted(glob.glob(f"{rdir}/*.jsonl")); badf = 0; lines = 0
    for f in files:
        ts, summ, bad = load(f)
        n = sum(len(v) for v in ts.values()) + sum(len(v) for v in summ.values()); lines += n
        if bad or not summ:
            badf += 1
            print(f"!! {os.path.basename(f)}: {bad} bad/error lines, {len(summ)} summaries")
    print(f"{len(files)} result files, {lines} lines, {badf} with problems")
    for name in ("machine.txt",):
        p = f"{rdir}/{name}"
        if os.path.exists(p):
            print(open(p).read())

def trace_rows(path):
    rows = []
    for line in open(path):
        f = line.split()
        if len(f) < 9:
            continue
        rows.append((float(f[0]), int(f[1]), f[2], int(f[3]), int(f[4]), float(f[5]), float(f[6]), float(f[7]), float(f[8]), float(f[9]) if len(f) > 9 else 0.0))
    return rows

def blocks(v, b):
    m = [sum(v[i:i + b]) / b for i in range(0, len(v) - b + 1, b)]
    return (st.pstdev(m) / st.mean(m) * 100) if len(m) > 1 and st.mean(m) > 0 else float("nan")

def trace(rdir, pattern):
    """Noise per phase at several averaging lengths, from steady epochs on the lane that held most of the phase."""
    for path in sorted(glob.glob(f"{rdir}/{pattern}")):
        rows = trace_rows(path)
        print(os.path.basename(path))
        for p in sorted({r[1] for r in rows}):
            pr = [r for r in rows if r[1] == p]
            lane = collections.Counter(r[2] for r in pr).most_common(1)[0][0]
            lz = collections.Counter(r[4] for r in pr).most_common(1)[0][0]
            t0 = pr[0][0]
            v = [r[5] for r in pr if r[2] == lane and r[3] == 0 and r[4] == lz and r[0] >= t0 + 0.3]
            ontrial = sum(1 for r in pr if r[3])
            if len(v) < 64:
                print(f"  phase {p}: only {len(v)} steady epochs on {lane}")
                continue
            n1 = [r[7] for r in pr if r[3] == 0 and r[0] >= t0 + 0.3]; n16 = [r[8] for r in pr if r[3] == 0 and r[0] >= t0 + 0.3]
            print("  phase %d %-8s %4d epochs mean %6.1fK depth %5.1f | spread %% of means of 1,2,4,8,16,32 epochs: %s | independent epochs would give at 16: %4.1f | library: single %4.1f, 16 as a trial takes it %4.1f | on trial %3d of %d epochs, lazy %d%%" % (
                p, lane, len(v), st.mean(v) / 1e3, st.mean(r[9] for r in pr), " ".join("%5.1f" % blocks(v, b) for b in (1, 2, 4, 8, 16, 32)),
                blocks(v, 1) / 4, st.mean(n1) * 100 if n1 else 0, st.mean(n16) * 100 / 4 if n16 else 0, ontrial, len(pr), 100 * sum(r[4] for r in pr) // len(pr)))

def switch(rdir, prefix):
    """From traces: when the lane and the submit policy changed after each phase began."""
    for path in sorted(glob.glob(f"{rdir}/trace_{prefix}_*.txt")):
        rows = trace_rows(path)
        out = []
        for p in sorted({r[1] for r in rows}):
            pr = [r for r in rows if r[1] == p]; t0 = pr[0][0]
            first_trial = next((r[0] - t0 for r in pr if r[3]), None)
            # the state held at the end of the phase, and when it was first held for good
            end = (pr[-1][2], pr[-1][4]); t_set = None
            for r in reversed(pr):
                if (r[2], r[4]) != end or r[3]:
                    break
                t_set = r[0] - t0
            out.append("p%d: first trial %s, settled on %s/%s at %s" % (p, "%.2fs" % first_trial if first_trial is not None else "none", end[0], "lazy" if end[1] else "rule", "%.2fs" % t_set if t_set is not None else "?"))
        print(os.path.basename(path)[6:-4].ljust(28), " | ".join(out))

def reg(rdir):
    modes = ["liburing", "irq", "iopoll", "hybrid", "sqpoll", "sqiopoll", "auto"]
    print("Registered file and fixed buffers against ordinary reads, no CPU work: kIOPS(cores), CPU us per request [max_batch 32]")
    for qd in (8, 32, 128):
        # round 7: registered is the default (qd_*), ordinary reads are qdunreg_*; round 6 had it the other way round
        a, b = f"{rdir}/qdunreg_{qd}_t0.jsonl", f"{rdir}/qd_{qd}_t0.jsonl"
        if not os.path.exists(a):
            a, b = f"{rdir}/qd_{qd}_t0.jsonl", f"{rdir}/qdreg_{qd}_t0.jsonl"
        if not (os.path.exists(a) and os.path.exists(b)):
            continue
        _, x, _ = load(a); _, y, _ = load(b)
        for m in modes:
            r0 = [r for r in x.get(m, []) if r.get("max_batch") == 32]; r1 = [r for r in y.get(m, []) if r.get("max_batch") == 32]
            if r0 and r1:
                print("  qd %3d %-9s plain %6.1fK(%.2f) %.3f us | registered %6.1fK(%.2f) %.3f us | rate %+5.1f%% cpu/io %+5.1f%%" % (
                    qd, m, r0[0]["iops"] / 1e3, r0[0]["cores"], r0[0]["cpu_us_per_io"], r1[0]["iops"] / 1e3, r1[0]["cores"], r1[0]["cpu_us_per_io"],
                    (r1[0]["iops"] / r0[0]["iops"] - 1) * 100, (r1[0]["cpu_us_per_io"] / r0[0]["cpu_us_per_io"] - 1) * 100))

def overhead(rdir):
    print("CPU per request against bare liburing submitting at the wait, no CPU work [max_batch 32]")
    for qd in (1, 2, 4, 8, 16, 32, 64, 128, 256):
        f = f"{rdir}/qd_{qd}_t0.jsonl"
        if not os.path.exists(f):
            continue
        _, x, _ = load(f)
        base = [r for r in x.get("liburing", []) if r.get("max_batch") == 32]
        for m in ("irq", "auto"):
            r = [r for r in x.get(m, []) if r.get("max_batch") == 32]
            if base and r:
                print("  qd %3d %-5s %.3f us against %.3f us: %+5.1f%% (%+4.0f ns), rate %6.1fK against %6.1fK" % (
                    qd, m, r[0]["cpu_us_per_io"], base[0]["cpu_us_per_io"], (r[0]["cpu_us_per_io"] / base[0]["cpu_us_per_io"] - 1) * 100,
                    (r[0]["cpu_us_per_io"] - base[0]["cpu_us_per_io"]) * 1000, r[0]["iops"] / 1e3, base[0]["iops"] / 1e3))

if __name__ == "__main__":
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    rdir, what = sys.argv[1], sys.argv[2]
    if what == "sched":
        sched(rdir, sys.argv[3], float(sys.argv[4]) if len(sys.argv) > 4 else 1.0)
    elif what == "static":
        static(rdir)
    elif what == "submit":
        submit(rdir)
    elif what == "app":
        app(rdir)
    elif what == "health":
        health(rdir)
    elif what == "trace":
        trace(rdir, sys.argv[3] if len(sys.argv) > 3 else "trace_*.txt")
    elif what == "switch":
        switch(rdir, sys.argv[3])
    elif what == "reg":
        reg(rdir)
    elif what == "overhead":
        overhead(rdir)
