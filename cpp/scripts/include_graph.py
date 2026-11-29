#!/usr/bin/env python3
"""Project-header include graph: which of our headers transitively pull heavy
third-party/std headers, and how many TUs inherit each. Usage:
  include_graph.py [cpp_root]   (default: directory above this script)
Resolves `#include "x"` and `<loa/...>` against every */include dir and the
including file's directory. No compiler needed."""
import os, re, sys
from collections import defaultdict

ROOT = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), '..'))
HEAVY = {
    'asio': re.compile(r'^asio(\.hpp|/)'),
    'Qt': re.compile(r'^Q[A-Za-z]+(/|$)|^Qt[A-Za-z]+/'),
    'toml++': re.compile(r'^toml\+\+'),
    'yyjson': re.compile(r'^yyjson'),
    'format': re.compile(r'^format$'),
    'regex': re.compile(r'^regex$'),
    'ranges': re.compile(r'^ranges$'),
    'variant': re.compile(r'^variant$'),
    'sqlite': re.compile(r'^sqlite3'),
    'chrono': re.compile(r'^chrono$'),
}
INC = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.M)

files, inc_dirs = [], []
for d, dn, fn in os.walk(ROOT):
    dn[:] = [x for x in dn if x not in ('build', '.git', '_deps')]
    if os.path.basename(d) == 'include':
        inc_dirs.append(d)
    for f in fn:
        if f.endswith(('.hpp', '.h', '.cpp')):
            files.append(os.path.join(d, f))

def resolve(src, name):
    for base in [os.path.dirname(src)] + inc_dirs:
        p = os.path.normpath(os.path.join(base, name))
        if os.path.isfile(p) and p.startswith(ROOT):
            return p
    return None

direct_local, direct_ext = {}, {}
for f in files:
    txt = open(f, errors='ignore').read()
    loc, ext = [], []
    for name in INC.findall(txt):
        r = resolve(f, name)
        (loc if r else ext).append(r or name)
    direct_local[f], direct_ext[f] = loc, ext

memo = {}
def closure(f, stack=()):
    if f in memo:
        return memo[f]
    hs, seen = set(), {f}
    todo = [f]
    while todo:
        x = todo.pop()
        for e in direct_ext.get(x, []):
            for k, rx in HEAVY.items():
                if rx.search(e):
                    hs.add(k)
        for y in direct_local.get(x, []):
            if y not in seen:
                seen.add(y); todo.append(y)
    memo[f] = (hs, seen)
    return memo[f]

tus = [f for f in files if f.endswith('.cpp')]
inherit = defaultdict(int)          # header -> number of TUs including it
for t in tus:
    for h in closure(t)[1]:
        if h != t:
            inherit[h] += 1

rel = lambda p: os.path.relpath(p, ROOT)
print('# heavy deps per TU (count of TUs reaching each)')
cnt = defaultdict(int)
for t in tus:
    for k in closure(t)[0]:
        cnt[k] += 1
for k, v in sorted(cnt.items(), key=lambda x: -x[1]):
    print(f'{k:8} {v:4} / {len(tus)} TUs')

print('\n# our headers that DIRECTLY include a heavy dep, ranked by TUs inheriting them')
rows = []
for h in files:
    if h.endswith('.cpp'):
        continue
    direct = sorted({k for e in direct_ext[h] for k, rx in HEAVY.items() if rx.search(e)} - {'variant', 'chrono'})
    if direct:
        rows.append((inherit[h], rel(h), ','.join(direct)))
for n, h, d in sorted(rows, reverse=True)[:60]:
    print(f'{n:4}  {h}  [{d}]')

print('\n# most-included project headers (fan-in) and their transitive local header count')
for h, n in sorted(inherit.items(), key=lambda x: -x[1])[:40]:
    if not h.endswith('.cpp'):
        print(f'{n:4}  {rel(h)}  local_closure={len(closure(h)[1])}  heavy={",".join(sorted(closure(h)[0]))}')
