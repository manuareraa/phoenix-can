#!/usr/bin/env python3
"""Apply one mutant from a mutants JSON file to a copy of the repo.
  python3 ai/mutate-apply.py <mutants.json> <id> <repo-copy-dir>
  python3 ai/mutate-apply.py <mutants.json> --list        (prints the ids, one per line)
Exit 0 = applied; 2 = the edit no longer matches exactly once (source changed since generation)."""
import json, pathlib, sys

d = json.loads(pathlib.Path(sys.argv[1]).read_text())
if sys.argv[2] == "--list":
    print("\n".join(m["id"] for m in d["mutants"])); sys.exit(0)
m = next((m for m in d["mutants"] if m["id"] == sys.argv[2]), None)
if not m:
    print(f"no mutant {sys.argv[2]}"); sys.exit(2)
p = pathlib.Path(sys.argv[3]) / m["file"]
s = p.read_text()
if s.count(m["old"]) != 1:
    print(f"{m['id']}: old text occurs {s.count(m['old'])} times in {m['file']}"); sys.exit(2)
p.write_text(s.replace(m["old"], m["new"], 1))
print(f"{m['id']} applied to {m['file']} [{m['area']}]: {m['bug']}")
