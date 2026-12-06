#!/usr/bin/env python3
"""Summarise N compare.sh logs: median (min-max) per setup. Usage: baseline-summary.py <file listing log paths>"""
import re, sys, statistics as st
paths = [l.strip() for l in open(sys.argv[1]) if l.strip()]
ORDER = ["restart", "restart-fast", "noreset", "noreset-fast", "ham-fast", "phoenix"]
LABEL = {
 "restart": "restart (QPLMS, reset, 500 us reopen)",
 "restart-fast": "restart-fast (QPLMS, reset, tight reopen)",
 "noreset": "noreset (QPLMS, no reset, 500 us reopen)",
 "noreset-fast": "noreset-fast (QPLMS, no reset, tight reopen)",
 "ham-fast": "ham-fast (HAM, reset, tight reopen)",
 "phoenix": "Phoenix (QPLMS, split driver)",
}
kv = lambda s: dict(re.findall(r"(\w+)=([-\d.]+)", s))
runs = {}   # setup -> list of dict
for p in paths:
    cur = {}
    for line in open(p, errors="replace"):
        m = re.match(r"^(RESULT|ONTIME|OUTAGE) setup=(\S+) sup=\S+ (rx|tx) (.*)", line)
        if not m: continue
        # the same lines appear twice (live output + "summary" grep): last write wins per (setup,kind,dir)
        d = kv(m.group(4))
        # a few lines in the logs are cut short (tee writes racing the summary grep): skip any line lacking its key
        need = {"RESULT": "client_errors", "ONTIME": "on_time_pct", "OUTAGE": "max"}[m.group(1)]
        if need not in d or not re.search(r"[\d.]$", m.group(4).strip()): continue
        cur.setdefault(m.group(2), {})[(m.group(1), m.group(3))] = d
    for s, d in cur.items():
        if ("RESULT", "rx") in d and ("RESULT", "tx") in d:
            runs.setdefault(s, []).append({
                "rx_lost": int(d[("RESULT","rx")]["lost"]), "tx_lost": int(d[("RESULT","tx")]["lost"]),
                "errs": int(d[("RESULT","rx")]["client_errors"]) + int(d[("RESULT","tx")]["client_errors"]),
                "dup": int(d[("RESULT","rx")]["duplicated"]) + int(d[("RESULT","tx")]["duplicated"]),
                "unk": int(d[("RESULT","rx")]["unknown"]) + int(d[("RESULT","tx")]["unknown"]),
                "out_med": max(float(d[("OUTAGE","rx")]["median"]), float(d[("OUTAGE","tx")]["median"])),
                "out_max": max(float(d[("OUTAGE","rx")]["max"]), float(d[("OUTAGE","tx")]["max"])),
                "ot_rx": float(d[("ONTIME","rx")]["on_time_pct"]), "ot_tx": float(d[("ONTIME","tx")]["on_time_pct"]),
            })
def f(v, fmt):
    v = sorted(v); return (fmt % st.median(v)) + " (" + (fmt % v[0]) + "-" + (fmt % v[-1]) + ")"
print("Kill -9 comparison, %d compare.sh runs (setups with fewer rows had missing results in some runs)." % len(paths))
print()
print("Each cell: median (min-max) over the runs. Per run: 10000 frames each way at 2000/s, 8 kills 500 ms apart. "
      "RX = peer to client, TX = client to peer. Client errors = RX plus TX threads. "
      "Outage = kill to next delivered frame; median of the 8 kills / worst of the 8 kills, larger of RX and TX. "
      "On-time = share of all frames sent that arrived within 10 ms of release (lost = not on time).")
print()
print("| setup | runs | RX lost | TX lost | client errors | outage median ms | outage worst ms | on-time RX % | on-time TX % | runs with 0 lost both ways |")
print("|---|---|---|---|---|---|---|---|---|---|")
for s in ORDER:
    r = runs.get(s)
    if not r: continue
    z = sum(1 for x in r if x["rx_lost"] == 0 and x["tx_lost"] == 0)
    print("| %s | %d | %s | %s | %s | %s | %s | %s | %s | %d of %d |" % (LABEL[s], len(r),
        f([x["rx_lost"] for x in r], "%d"), f([x["tx_lost"] for x in r], "%d"), f([x["errs"] for x in r], "%d"),
        f([x["out_med"] for x in r], "%.2f"), f([x["out_max"] for x in r], "%.2f"),
        f([x["ot_rx"] for x in r], "%.3f"), f([x["ot_tx"] for x in r], "%.3f"), z, len(r)))
print()
print("Duplicated or unknown (garbage) frames, summed over all runs: " + "; ".join(
    "%s dup=%d unk=%d" % (s, sum(x["dup"] for x in runs[s]), sum(x["unk"] for x in runs[s])) for s in ORDER if s in runs))
