import re, sys, glob, os

root = sys.argv[1]
sysfh = os.path.join(root, 'sys/src/libc/9syscall/sys.h')
outp = os.path.join(root, 'sys/src/9/port/systab.h')

defs = {}
for d in ('port', 'pc64', 'pc'):
    for f in glob.glob(os.path.join(root, 'sys/src/9', d, '*.c')):
        lines = open(f, errors='replace').read().splitlines()
        for i, ln in enumerate(lines):
            m = re.match(r'^(uintptr|void|uvlong|int|long)\s*$', ln.strip())
            if m and i + 1 < len(lines):
                m2 = re.match(r'^(sys\w+)\s*\(', lines[i + 1].strip())
                if m2:
                    defs[m2.group(1)] = m.group(1)

names = set()
for ln in open(sysfh):
    m = re.match(r'#define\s+([A-Z0-9_]+)\s+(\d+)', ln)
    if m:
        names.add((m.group(1), int(m.group(2))))
names = sorted(names, key=lambda x: x[1])

out = ['enum {']
out += ['\t%s = %d,' % (n, num) for n, num in names]
out += ['};', '']
seen = set()
for n, num in names:
    low = n.lower()
    fn = low if low.startswith('sys') else 'sys' + low
    fn = fn if fn in defs else 'sysr1'
    if fn not in seen:
        seen.add(fn)
        out.append('extern %s %s(va_list);' % (defs[fn], fn))
out.append('')
out.append('uintptr (*systab[])(va_list) = {')
for n, num in names:
    low = n.lower()
    fn = low if low.startswith('sys') else 'sys' + low
    fn = fn if fn in defs else 'sysr1'
    out.append('\t%s,' % fn)
out.append('};')
out.append('int nsyscall = %d;' % (names[-1][1] + 1))
open(outp, 'w').write('\n'.join(out) + '\n')
