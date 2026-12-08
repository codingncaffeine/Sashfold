# tools/cross/alpine-sysroot.py <rootfs> <package...>: aarch64 Alpine 3.24 packages
# (with what they depend on) downloaded and unpacked into a sysroot, no
# scripts run; for cross-building with clang (tools/cross/a64-setup.sh).
import sys, tarfile, io, urllib.request, os
os.makedirs("pkgs", exist_ok=True)
base = "https://dl-cdn.alpinelinux.org/alpine/v3.24/main/aarch64/"
index = tarfile.open(fileobj=io.BytesIO(urllib.request.urlopen(base + "APKINDEX.tar.gz").read()))
text = index.extractfile("APKINDEX").read().decode()
pkgs, provides = {}, {}
for block in text.strip().split("\n\n"):
    f = {}
    for line in block.split("\n"):
        if len(line) > 2 and line[1] == ":":
            f.setdefault(line[0], []).append(line[2:])
    name = f["P"][0]; pkgs[name] = f
    for p in f.get("p", [""])[0].split():
        provides[p.split("=")[0]] = name
def resolve(dep):
    dep = dep.split("=")[0].split(">")[0].split("<")[0].split("~")[0]
    if dep.startswith("!"): return None
    return dep if dep in pkgs else provides.get(dep)
todo, done = list(sys.argv[2:]), set()
while todo:
    n = resolve(todo.pop())
    if not n or n in done: continue
    done.add(n)
    todo += pkgs[n].get("D", [""])[0].split()
for n in sorted(done):
    v = pkgs[n]["V"][0]; fn = f"pkgs/{n}-{v}.apk"
    if not os.path.exists(fn):
        open(fn, "wb").write(urllib.request.urlopen(base + f"{n}-{v}.apk").read())
    # an .apk is concatenated gzip tar streams: signature, control, data
    data = open(fn, "rb").read()
    import gzip, zlib
    pos = 0; members = []
    while pos < len(data):
        d = zlib.decompressobj(31); out = d.decompress(data[pos:]); members.append(out); pos = len(data) - len(d.unused_data)
        if not d.unused_data: break
    t = tarfile.open(fileobj=io.BytesIO(members[-1]))
    for m in t.getmembers():
        if m.name.startswith(".") : continue
        try: t.extract(m, sys.argv[1], filter="fully_trusted")
        except Exception as e: pass
print(len(done), "packages:", " ".join(sorted(done)))
