#!/usr/bin/env python3
"""AI mutant generator: asks Claude (through the `claude` CLI, headless) for realistic bugs in
Phoenix's recovery code, checks each edit applies exactly once, and writes ai/mutants-<time>.json.

  python3 ai/mutate-gen.py [-n 24] [--model opus] [--out ai/mutants.json]
  python3 ai/mutate-gen.py --response answer.json --source "..."   (validate an answer made elsewhere)

Needs the Claude Code CLI (`claude`) logged in; no API key is read or stored here. The output file is
what scripts/mutate.sh runs, so a run can be repeated without any AI access. Logs every step to
logs/mutate-gen-<time>.log (prompt size, model, timing, every rejected mutant and why).
"""
import argparse, datetime, json, os, pathlib, subprocess, sys, time

ROOT = pathlib.Path(__file__).resolve().parent.parent
FILES = ["src/phoenix_be.c", "src/phoenix_fe.c", "src/phoenix_shm.c", "include/phoenix_shm.h",
         "include/phoenix_be.h", "include/phoenix_devctl.h"]
SCHEMA = {
    "type": "object", "required": ["mutants"],
    "properties": {"mutants": {"type": "array", "items": {
        "type": "object", "required": ["id", "file", "old", "new", "area", "bug", "expect"],
        "properties": {k: {"type": "string"} for k in ["id", "file", "old", "new", "area", "bug", "expect"]}}}},
}

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-n", type=int, default=24)
    ap.add_argument("--model", default="opus")
    ap.add_argument("--out", default=None)
    ap.add_argument("--response", default=None, help="validate this saved model answer instead of calling claude")
    ap.add_argument("--source", default="claude CLI", help="who produced --response (recorded in the output)")
    a = ap.parse_args()
    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    (ROOT / "logs").mkdir(exist_ok=True)
    logf = open(ROOT / "logs" / f"mutate-gen-{stamp}.log", "a")
    def log(*m):
        line = f"[{datetime.datetime.now():%F %T}] " + " ".join(str(x) for x in m)
        print(line); logf.write(line + "\n"); logf.flush()

    rules = (ROOT / "ai" / "mutate-prompt.md").read_text().replace("{N:02d}", f"{a.n:02d}").replace("{N}", str(a.n))
    src = {f: (ROOT / f).read_text() for f in FILES}
    prompt = rules + "\n\n" + "".join(f"\n===== FILE: {f} =====\n{t}" for f, t in src.items())
    log(f"prompt {len(prompt)} chars, {len(FILES)} files, asking for {a.n} mutants, " + (f"answer from {a.source}" if a.response else f"model {a.model}"))

    if a.response:   # answer already produced elsewhere (e.g. by a Claude Code agent given the same prompt)
        log(f"reading the model's answer from {a.response} (source: {a.source})")
        env = {"result": pathlib.Path(a.response).read_text()}
    else:
        cmd = ["claude", "-p", "--model", a.model, "--output-format", "json", "--no-session-persistence",
               "--json-schema", json.dumps(SCHEMA), "--disallowedTools", "Bash,Edit,Write,WebFetch,WebSearch,Agent"]
        t0 = time.time()
        r = subprocess.run(cmd, input=prompt, capture_output=True, text=True, cwd="/tmp", timeout=1800)
        log(f"claude exit {r.returncode} after {time.time() - t0:.0f} s, {len(r.stdout)} chars out")
        if r.returncode != 0:
            log("stderr:", r.stderr[-1000:], "stdout:", r.stdout[-1000:]); sys.exit(1)
        env = json.loads(r.stdout)
        if env.get("is_error"):
            log("claude error:", env.get("result", "")[:500]); sys.exit(1)
    log("usage:", json.dumps({k: env.get(k) for k in ("total_cost_usd", "duration_ms", "num_turns", "usage") if k in env}))
    data = env.get("structured_output")
    if data is None:
        txt = env.get("result", "").strip()
        txt = txt[txt.find("{"): txt.rfind("}") + 1]
        data = json.loads(txt)

    keep, seen = [], set()
    for m in data["mutants"]:
        f = m.get("file", "")
        why = None
        if f not in src: why = f"unknown file {f!r}"
        elif m["old"] == m["new"]: why = "old == new"
        elif src[f].count(m["old"]) != 1: why = f"old occurs {src[f].count(m['old'])} times"
        elif "cp(" in m["old"] and "cp(" not in m["new"]: why = "removes a crash-point hook"
        elif (f, m["old"], m["new"]) in seen: why = "duplicate"
        if why:
            log(f"REJECT {m.get('id')}: {why}"); continue
        seen.add((f, m["old"], m["new"]))
        keep.append(m)
        log(f"KEEP {m['id']} [{m['area']}] {f}: {m['bug']}")
    out = pathlib.Path(a.out) if a.out else ROOT / "ai" / f"mutants-{stamp}.json"
    out.write_text(json.dumps({"generated": stamp, "model": None if a.response else a.model, "source": a.source if a.response else "claude CLI", "asked": a.n, "kept": len(keep),
                               "files": FILES, "mutants": keep}, indent=2) + "\n")
    log(f"wrote {out} ({len(keep)} of {len(data['mutants'])} kept)")

if __name__ == "__main__":
    main()
