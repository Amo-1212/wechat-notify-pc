import struct

path = r"C:/Users/Amo/AppData/Roaming/Tencent/Weixin/4.2.1.11/Weixin.dll"
data = open(path, "rb").read()
e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
coff = e_lfanew + 4
opt_size = struct.unpack_from("<H", data, coff+16)[0]
opt = coff + 20
image_base = struct.unpack_from("<Q", data, opt+24)[0]
nsec = struct.unpack_from("<H", data, coff+6)[0]
sec_off = opt + opt_size
sections = []
for i in range(nsec):
    o = sec_off + i*40
    name = data[o:o+8].rstrip(b"\0").decode("latin-1")
    vsize, va, rsize, ptr = struct.unpack_from("<IIII", data, o+8)
    sections.append((name, va, vsize, ptr, rsize))

def rva_to_off(rva):
    for name, va, vsize, ptr, rsize in sections:
        if va <= rva < va + max(vsize, rsize):
            return ptr + (rva - va)
    return None

def off_to_rva(off):
    for name, va, vsize, ptr, rsize in sections:
        if ptr <= off < ptr + rsize:
            return va + (off - ptr)
    return None

tname, tva, tvsize, tptr, trsize = next(s for s in sections if s[0] == ".text")

# 1. key string location
key = b"accessibility_enable_scheme\0"
key_off = data.find(key)
assert key_off >= 0, "key not found"
key_rva = off_to_rva(key_off)
key_va = image_base + key_rva
print(f"key: off={key_off:#x} rva={key_rva:#x} va={key_va:#x}")

# 2. .pdata -> function table (rva -> (start,end))
pdata = next(s for s in sections if s[0] == ".pdata")
blob = data[pdata[3]:pdata[3]+pdata[4]]
funcs = {}  # start_rva -> end_rva
for i in range(0, len(blob) - 11, 12):
    s, e, u = struct.unpack_from("<III", blob, i)
    if s == 0: continue
    funcs[s] = e
print("functions in .pdata:", len(funcs))

import bisect
starts = sorted(funcs.keys())
def func_of(rva):
    idx = bisect.bisect_right(starts, rva) - 1
    if idx < 0: return None
    s = starts[idx]
    if s <= rva < funcs[s]: return s
    return None

# 3. find lea rip-rel referencing key_va in .text
#    patterns: [48|4C] 8D modrm(mod=00,rm=101 => modrm&0xC7==0x05) disp32
tcode = data[tptr:tptr+trsize]
ref_sites = []  # file offsets of the lea instruction start
for pre in (b"\x48\x8d", b"\x4c\x8d"):
    i = 0
    while True:
        i = tcode.find(pre, i)
        if i < 0 or i+7 > len(tcode): break
        modrm = tcode[i+2]
        if modrm & 0xC7 == 0x05:
            disp = struct.unpack_from("<i", tcode, i+3)[0]
            target_va = image_base + tva + i + 7 + disp
            if target_va == key_va:
                ref_sites.append(tptr + i)
        i += 1
print("lea refs to key:", len(ref_sites), [hex(x) for x in ref_sites])

ref_funcs = set()
for off in ref_sites:
    f = func_of(off_to_rva(off))
    if f is not None:
        ref_funcs.add(f)
print("containing functions:", [hex(f) for f in sorted(ref_funcs)])

# 4. in each ref function, byte-scan E8/E9 rel32; check setter shape at target
setter_shape = set()  # file offsets of setter-shaped sites
i = 0
while True:
    i = tcode.find(b"\x88\x0d", i)
    if i < 0 or i+7 > len(tcode): break
    if tcode[i+6] == 0xC3:
        setter_shape.add(tptr + i)
    i += 1
print("setter-shaped sites total:", len(setter_shape))

results = {}  # patch_off -> flag info
for fstart in sorted(ref_funcs):
    fend = funcs[fstart]
    foff = rva_to_off(fstart)
    flen = fend - fstart
    fbytes = data[foff:foff+flen]
    j = 0
    while True:
        j = fbytes.find(b"\xe8", j)
        if j < 0: break
        if j+5 <= len(fbytes):
            rel = struct.unpack_from("<i", fbytes, j+1)[0]
            target_rva = fstart + j + 5 + rel
            toff = rva_to_off(target_rva)
            if toff is not None and toff in setter_shape:
                disp = struct.unpack_from("<i", tcode, toff-tptr+2)[0]
                rip = tva + (toff-tptr) + 6
                flag_rva = rip + disp
                fo = rva_to_off(flag_rva)
                results[toff] = (target_rva, flag_rva, data[fo])
        j += 1
print("unique setter sites found via ref functions:", len(results))
for toff, (trva, flag_rva, init) in sorted(results.items()):
    print(f"  patch_off={toff:#x} target_rva={trva:#x} flag_rva={flag_rva:#x} init={init}")
