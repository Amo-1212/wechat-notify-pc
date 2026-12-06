import struct

path = r"C:/Users/Amo/AppData/Roaming/Tencent/Weixin/4.2.1.11/Weixin.dll"
data = open(path, "rb").read()
e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
coff = e_lfanew + 4
opt_size = struct.unpack_from("<H", data, coff+16)[0]
opt = coff + 20
image_base = struct.unpack_from("<Q", data, opt+24)[0]
sec_off = opt + opt_size
nsec = struct.unpack_from("<H", data, coff+6)[0]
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
blob = data[tptr:tptr+trsize]

# setter-shaped candidates: 88 0D disp32 C3
cands = set()
i = 0
while True:
    i = blob.find(b"\x88\x0d", i)
    if i < 0 or i+7 > len(blob): break
    if blob[i+6] == 0xC3:
        disp = struct.unpack_from("<i", blob, i+2)[0]
        rip = tva + i + 6
        flag_rva = rip + disp
        fo = rva_to_off(flag_rva)
        if fo is not None:
            cands.add(tptr + i)
    i += 1
print("setter-shaped:", len(cands), [hex(c) for c in sorted(cands)])

# collect direct call/jmp targets (E8/E9 rel32) across .text
targets = set()
i = 0
find_e8 = blob.find
while True:
    i = find_e8(b"\xe8", i)
    if i < 0 or i+5 > len(blob): break
    rel = struct.unpack_from("<i", blob, i+1)[0]
    targets.add(tva + i + 5 + rel)
    i += 1
i = 0
while True:
    i = find_e8(b"\xe9", i)
    if i < 0 or i+5 > len(blob): break
    rel = struct.unpack_from("<i", blob, i+1)[0]
    targets.add(tva + i + 5 + rel)
    i += 1
print("call/jmp targets:", len(targets))

# which candidates are call/jmp targets?
hit = [c for c in sorted(cands) if off_to_rva(c) in targets]
print("candidates that are call targets:", len(hit), [hex(c) for c in hit])

# for each hit, decode flag & init value
for c in hit:
    disp = struct.unpack_from("<i", blob, c-tptr+2)[0]
    rip = tva + (c-tptr) + 6
    flag_rva = rip + disp
    fo = rva_to_off(flag_rva)
    print(f"  patch_off={c:#x} rva={off_to_rva(c):#x} flag_rva={flag_rva:#x} init={data[fo]}")
