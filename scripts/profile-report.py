#!/usr/bin/env python3
"""Summarises a UC2_PROFILE capture: where the CPU time went, by module,
thread and function. Usage: profile-report.py uc2-profile.txt [top]"""
import bisect, collections, subprocess, sys

def main():
    path = sys.argv[1]
    top = int(sys.argv[2]) if len(sys.argv) > 2 else 25
    lines = open(path).read().splitlines()
    n = int(lines[0].split()[1])
    samples = [l.split() for l in lines[1:1 + n]]
    maps = []
    for l in lines[n + 2:]:
        f = l.split(maxsplit=5)
        if len(f) < 6 or 'x' not in f[1]:
            continue
        lo, hi = (int(x, 16) for x in f[0].split('-'))
        maps.append((lo, hi, f[5]))
    base = {}
    for l in lines[n + 2:]:
        f = l.split(maxsplit=5)
        if len(f) == 6:
            lo = int(f[0].split('-')[0], 16)
            if f[5] not in base or lo < base[f[5]]:
                base[f[5]] = lo
    maps.sort()
    starts = [m[0] for m in maps]
    syms = {}

    def symbols(mod):
        if mod not in syms:
            out = []
            try:
                txt = subprocess.run(['nm', '-C', '--defined-only', mod], capture_output=True, text=True).stdout
                for l in txt.splitlines():
                    p = l.split(maxsplit=2)
                    if len(p) == 3 and p[1] in 'tTwW':
                        out.append((int(p[0], 16), p[2]))
            except Exception:
                pass
            out.sort()
            syms[mod] = ([a for a, _ in out], [s for _, s in out])
        return syms[mod]

    by_mod, by_fn, by_tid = collections.Counter(), collections.Counter(), collections.Counter()
    for ip_s, tid in samples:
        ip = int(ip_s, 16)
        i = bisect.bisect_right(starts, ip) - 1
        mod = maps[i][2] if i >= 0 and maps[i][0] <= ip < maps[i][1] else '?'
        by_mod[mod.split('/')[-1]] += 1
        by_tid[tid] += 1
        fn = '?'
        if mod != '?' and not mod.startswith('['):
            addrs, names = symbols(mod)
            j = bisect.bisect_right(addrs, ip - base.get(mod, 0)) - 1
            if j >= 0:
                fn = names[j]
        by_fn[(mod.split('/')[-1], fn)] += 1
    total = max(1, len(samples))
    print(f'{len(samples)} samples (1 ms of CPU each)')
    print('\nBy module:')
    for m, c in by_mod.most_common(10):
        print(f'  {100 * c / total:5.1f}%  {m}')
    print('\nBy thread:')
    for t, c in by_tid.most_common(8):
        print(f'  {100 * c / total:5.1f}%  tid {t}')
    print('\nBy function:')
    for (m, f), c in by_fn.most_common(top):
        print(f'  {100 * c / total:5.1f}%  {m}: {f[:110]}')

main()
