import pathlib,re
root=pathlib.Path("application")
# find engine.cpp openContainer function boundaries and confirm lease usage scope
t=(root/"Python/engine.cpp").read_text(encoding="utf-8",errors="replace").splitlines()
hits=[(i+1,l) for i,l in enumerate(t) if "acquireLease" in l or "Lease lease" in l]
for n,l in hits: print(n, l.strip())
