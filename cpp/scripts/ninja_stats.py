#!/usr/bin/env python3
"""Summarise a .ninja_log: total compile/link time, per-area time, top TUs."""
import sys, collections
rows = {}
for ln in open(sys.argv[1]):
    if ln.startswith('#'): continue
    s, e, _, out, _ = ln.rstrip('\n').split('\t')
    rows[out] = (int(e) - int(s)) / 1000
comp = {k: v for k, v in rows.items() if k.endswith('.o')}
print(f"compile {sum(comp.values())/60:.1f} min, other {sum(v for k,v in rows.items() if k not in comp)/60:.1f} min, {len(comp)} objects")
area = collections.Counter()
for k, v in comp.items():
    p = k.split('/CMakeFiles/')[0]; area[p] += v
for k, v in area.most_common(12): print(f"  {k:30} {v/60:5.1f} min")
for k, v in sorted(comp.items(), key=lambda x: -x[1])[:int(sys.argv[2]) if len(sys.argv) > 2 else 15]:
    print(f"  {v:5.1f}s {k.split('.dir/')[-1]}")
