import struct, sys, hashlib

path = r"C:/Users/Amo/AppData/Roaming/Tencent/Weixin/4.2.1.11/Weixin.dll"
data = open(path, "rb").read()
print("size:", len(data), "md5:", hashlib.md5(data).hexdigest())

# PE parse
e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
assert data[e_lfanew:e_lfanew+4] == b"PE\0\0"
coff = e_lfanew + 4
machine, nsec = struct.unpack_from("<HH", data, coff)[0:2]
opt_size = struct.unpack_from("<H", data, coff+16)[0]
opt = coff + 20
magic = struct.unpack_from("<H", data, opt)[0]
assert magic == 0x20B  # PE32+
image_base = struct.unpack_from("<Q", data, opt+24)[0]
print("image_base:", hex(image_base), "machine:", hex(machine), "sections:", nsec)

sec_off = opt + opt_size
sections = []
for i in range(nsec):
    o = sec_off + i*40
    name = data[o:o+8].rstrip(b"\0").decode()
    vsize, va, rsize, ptr = struct.unpack_from("<IIII", data, o+8)
    chars = struct.unpack_from("<I", data, o+36)[0]
    sections.append((name, va, vsize, ptr, rsize, chars))
    print(f"  {name:8} va={va:#x} vsize={vsize:#x} ptr={ptr:#x} rsize={rsize:#x} chars={chars:#x}")

def rva_to_off(rva):
    for name, va, vsize, ptr, rsize, chars in sections:
        if va <= rva < va + max(vsize, rsize):
            return ptr + (rva - va)
    return None

# 1. find key string
key = b"accessibility_enable_scheme\0"
offs = []
start = 0
while True:
    i = data.find(key, start)
    if i < 0: break
    offs.append(i); start = i+1
print("key occurrences:", [hex(o) for o in offs])

# 2. scan pattern: 88 0D disp32 C3  (mov [rip+d], cl; ret)
cands = []
text = next(s for s in sections if s[0] == ".text")
tname, tva, tvsize, tptr, trsize, tchars = text
blob = data[tptr:tptr+trsize]
pat_start = 0
while True:
    i = blob.find(b"\x88\x0d", pat_start)
    if i < 0 or i+7 > len(blob): break
    disp = struct.unpack_from("<i", blob, i+2)[0]
    if blob[i+6] == 0xC3:
        # rip = va of next instruction
        rip_va = image_base + tva + i + 6
        flag_va = (rip_va + disp) & 0xFFFFFFFFFFFFFFFF
        flag_rva = flag_va - image_base
        fo = rva_to_off(flag_rva)
        if fo is not None:
            cands.append((tptr+i, flag_va, flag_rva, fo, data[fo]))
    pat_start = i+1
print("pattern candidates:", len(cands))
for fileoff, fva, frva, fo, val in cands:
    print(f"  patch_off={fileoff:#x} flag_va={fva:#x} flag_rva={frva:#x} flag_off={fo:#x} init_val={val}")

# 3. also check already-patched form: C3 0D disp32 C3
patched = []
pat_start = 0
while True:
    i = blob.find(b"\xc3\x0d", pat_start)
    if i < 0 or i+7 > len(blob): break
    disp = struct.unpack_from("<i", blob, i+2)[0]
    if blob[i+6] == 0xC3:
        rip_va = image_base + tva + i + 6
        flag_va = (rip_va + disp) & 0xFFFFFFFFFFFFFFFF
        flag_rva = flag_va - image_base
        fo = rva_to_off(flag_rva)
        if fo is not None:
            patched.append((tptr+i, flag_va, fo, data[fo]))
    pat_start = i+1
print("already-patched-form candidates:", len(patched))
for fileoff, fva, fo, val in patched:
    print(f"  patch_off={fileoff:#x} flag_va={fva:#x} flag_off={fo:#x} flag_val={val}")

# 4. compare with bak
bak = open(path + ".bak", "rb").read()
print("bak size:", len(bak), "identical:", bak == data)
if bak != data:
    diffs = [i for i in range(min(len(bak), len(data))) if bak[i] != data[i]]
    print("diff count:", len(diffs), "first diffs:", [hex(i) for i in diffs[:20]])
