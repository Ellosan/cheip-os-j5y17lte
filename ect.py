"""As root on the phone, only reads: Samsung's voltage tables (ECT) and this
chip's grade (ASV fuses)."""
import functools, mmap, os, struct
print = functools.partial(print, flush=True)
f = os.open("/dev/mem", os.O_RDONLY | os.O_SYNC)
def mem(at, n):
    page = at & ~4095
    m = mmap.mmap(f, (at - page + n + 4095) & ~4095, mmap.MAP_SHARED, mmap.PROT_READ, offset=page)
    v = memoryview(m); w = v.cast("I")
    r = b"".join(struct.pack("<I", w[(at - page + i) // 4]) for i in range(0, n, 4))
    w.release(); v.release(); m.close(); return r
d = mem(0x90000000, 0x14000)
print(d[:4], d[4:8])
w = struct.unpack("<8I", mem(0x100d9000, 32))
bits = lambda word, at, n: w[word] >> at & (1 << n) - 1
sg = lambda v: v - 16 if v > 7 else v
info = {}
for i, name in enumerate(("cpucl0", "cpucl1", "g3d", "mif", "int", "disp")):
    word, at = i // 2, i % 2 * 16
    info[name] = (bits(word, at, 4), sg(bits(word, at + 4, 4)), bits(word, at + 8, 2), bits(word, at + 10, 2), bits(word, at + 12, 4))
ver, fused = bits(3, 0, 7), bits(3, 7, 1)
print("table version", ver, "fused", fused, "group/modified/ssa10/ssa11/ssa0", info)
u = lambda at: struct.unpack_from("<I", d, at)[0]
def text(at):
    n = u(at) + 1; s = d[at + 4:at + 4 + n - 1].decode("ascii", "replace"); return s, at + 4 + (n + 3 & ~3)
at, blocks = 16, {}
for _ in range(u(12)):
    s, at = text(at); blocks[s] = u(at); at += 4
print(blocks)
b = blocks["ASV"]; pv, nd = u(b), u(b + 8); at = b + 12
for _ in range(nd):
    s, at = text(at); o = b + u(at); at += 4
    groups, levels, tables = u(o), u(o + 4), u(o + 8); o += 12
    lv = [u(o + 4 * i) for i in range(levels)]; o += 4 * levels
    print("==", s, "groups", groups, "tables", tables, "parser", pv)
    for t in range(tables):
        tv = u(o); o += 4; en = [1] * levels
        if pv >= 2: o += 8; en = [u(o + 4 * i) for i in range(levels)]; o += 4 * levels
        n = groups * levels
        if pv >= 3: v = [x * 6250 for x in d[o:o + n]]; o += n
        else: v = [u(o + 4 * i) for i in range(n)]; o += 4 * n
        if t != min(ver, tables - 1): continue
        for i in range(levels):
            print(" t%d %8d kHz %s" % (tv, lv[i], "on " if en[i] else "off"), " ".join("%d" % (x // 1000) for x in v[i * groups:(i + 1) * groups]))
