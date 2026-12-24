import re, sys

def data2s(name, data):
    out = []
    out.append('#define D(o,s) DATA %scode+o(SB)/8, $s\n' % name)
    i = 0
    line = None
    while i < len(data):
        if i % 8 == 0:
            if line is not None:
                out.append(line + '")\n')
            line = 'D(%d,"' % i
        c = data[i]
        if 0x20 <= c <= 0x7e:
            if c in (0x5c, 0x22):
                line += '\\'
            line += chr(c)
        else:
            nxt = data[i+1] if i+1 < len(data) else None
            if nxt is not None and 0x30 <= nxt <= 0x37:
                line += '\\%03o' % c
            else:
                line += '\\%o' % c
        i += 1
    if line is not None:
        pad = (-len(data)) % 8
        line += '\\z' * pad
        out.append(line + '")\n')
    out.append('#undef D\n')
    out.append('GLOBL %scode+0(SB), $%d\n' % (name, len(data)))
    out.append('GLOBL %slen+0(SB), $4\n' % (name, len(data)))
    out.append('DATA %slen+0(SB)/4, $%d\n' % (name, len(data)))
    return ''.join(out)

def rootc(names):
    out = ['\n#include "u.h"\n',
           '#include "../port/lib.h"\n',
           '#include "mem.h"\n',
           '#include "dat.h"\n',
           '#include "fns.h"\n',
           '#include "io.h"\n',
           '#include "../port/error.h"\n\n']
    for cname in names:
        out.append('extern uchar %scode[];\n' % cname)
        out.append('extern ulong %slen;\n' % cname)
    out.append('\nvoid bootlinks(void){\n')
    for fsname, cname in names:
        out.append('\taddbootfile("%s", %scode, %slen);\n' % (fsname, cname, cname))
    out.append('\n}\n')
    return ''.join(out)

def main():
    conf, sfile, cfile = sys.argv[1], sys.argv[2], sys.argv[3]
    entries = []
    dirs = sys.argv[4:]
    src = open(conf).read()
    inb = False
    for ln in src.splitlines():
        t = ln.split()
        if not t or t[0].startswith('#'):
            if not inb:
                continue
            continue
        if not inb:
            if t[0] == 'bootdir':
                inb = True
            continue
        if t[0] in ('dev', 'link', 'misc', 'ip', 'port', 'boot'):
            inb = t[0] == 'bootdir'
            continue
        path = t[0]
        fsname = t[1] if len(t) > 1 else re.sub(r'.*/', '', path)
        cname = re.sub(r'[^a-zA-Z0-9_]', '_', path)
        data = None
        for d in dirs:
            try:
                data = open(d.rstrip('/') + '/' + path, 'rb').read()
                break
            except IOError:
                pass
        if data is None:
            sys.stderr.write('kernelbuild: no bootdir file %s\n' % path)
            sys.exit(1)
        entries.append((fsname, cname, data))
    s = ''.join(data2s(cname, data) for _, cname, data in entries)
    open(sfile, 'w').write(s)
    open(cfile, 'w').write(rootc([(fsname, cname) for fsname, cname, _ in entries]))

main()
