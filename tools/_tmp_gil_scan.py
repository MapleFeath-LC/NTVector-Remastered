
import re, pathlib
root = pathlib.Path("application")
risky = re.compile(r'\b(ci|conn|client|lp|inst|localPlayer|instance)\s*->')
def strip_comment(line):
    out=[]; i=0; instr=None
    while i < len(line):
        c=line[i]
        if instr:
            if c=='\\': out.append(line[i:i+2]); i+=2; continue
            if c==instr: instr=None
            out.append(c); i+=1; continue
        if c in '"\'': instr=c; out.append(c); i+=1; continue
        if c=='/' and i+1<len(line) and line[i+1]=='/': break
        out.append(c); i+=1
    return ''.join(out)
for f in sorted(root.rglob('*')):
    if f.suffix not in ('.cpp','.h'): continue
    if '/include/' in str(f): continue
    raw = f.read_text(encoding='utf-8', errors='replace').splitlines()
    lines=[strip_comment(l) for l in raw]
    i=0
    while i < len(lines):
        if lines[i].strip()=='Py_BEGIN_ALLOW_THREADS':
            j=i+1
            hits=[]
            while j < len(lines) and lines[j].strip()!='Py_END_ALLOW_THREADS':
                if risky.search(lines[j]): hits.append((j+1, raw[j].strip()))
                j+=1
            print(f"{f}:{i+1}-{j+1}  ({j-i} lines)  hits={len(hits)}")
            for n,l in hits: print("    ", n, l[:140])
            i=j
        i+=1
