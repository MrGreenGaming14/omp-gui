#!/usr/bin/env python3
"""Preprocess TUs with `-E -H` (from compile_commands.json) and report:
preprocessed line count, header count per family, and which *project* header
first pulled each heavy family into the TU.
  include_trace.py <build_dir> <tu-substring>...   (no args after build: top-level summary of all)
"""
import json, os, re, shlex, subprocess, sys
from collections import Counter, defaultdict

build = sys.argv[1]
pats = sys.argv[2:]
db = json.load(open(os.path.join(build, 'compile_commands.json')))
SRC_ROOT = os.path.realpath(os.path.join(build, '..', 'cpp'))

def family(path):
    if '/asio' in path: return 'asio'
    if '/qt6/' in path or '/Qt' in path: return 'Qt'
    if 'toml++' in path: return 'toml++'
    if 'yyjson' in path: return 'yyjson'
    if '/c++/' in path: return 'libstdc++'
    if path.startswith(SRC_ROOT): return 'project'
    return 'other'

def trace(entry):
    args = shlex.split(entry['command']) if 'command' in entry else entry['arguments']
    if args[0].endswith('ccache'): args = args[1:]
    out = []; skip = False
    for a in args:
        if skip: skip = False; continue
        if a == '-o': skip = True; continue
        if a in ('-c',) or a.startswith('-MD') or a in ('-MF', '-MT', '-MQ'):
            if a in ('-MF', '-MT', '-MQ'): skip = True
            continue
        if a.startswith('-MF') or a.startswith('-MT'): continue
        out.append(a)
    p = subprocess.run(out + ['-E', '-H', '-o', '/dev/stdout'], cwd=entry['directory'],
                       capture_output=True, text=True)
    lines = p.stdout.count('\n')
    fam = Counter(); blame = defaultdict(Counter); stack = []
    for ln in p.stderr.splitlines():
        m = re.match(r'^(\.+) (.*)$', ln)
        if not m: continue
        depth, path = len(m.group(1)), os.path.realpath(m.group(2))
        stack[depth - 1:] = [path]
        f = family(path); fam[f] += 1
        if f not in ('project', 'libstdc++', 'other'):
            # first project header on the stack (deepest project ancestor)
            owner = next((s for s in reversed(stack[:-1]) if family(s) == 'project'), entry['file'])
            blame[f][os.path.relpath(owner, SRC_ROOT)] += 1
    return lines, fam, blame

sel = [e for e in db if any(x in e['file'] for x in pats)] if pats else db
for e in sel:
    lines, fam, blame = trace(e)
    print(f"== {os.path.relpath(e['file'], SRC_ROOT)}: {lines} pp lines; headers {dict(fam)}")
    for f, c in blame.items():
        print(f"   {f}: " + ', '.join(f'{k}({v})' for k, v in c.most_common(6)))
