"""把 Chrome 截图的大渐变噪点压掉，重新编码成更小的 PNG。

Chrome 给大面积渐变加了抖动噪点，PNG 压不动（纯渐变底就 220KB）。
这里按 4 级/通道量化（1.6% 步长，肉眼无感），再逐行挑最优 filter 重编码。
"""
import struct, sys, zlib


def decode(path):
    d = open(path, 'rb').read()
    assert d[:8] == b'\x89PNG\r\n\x1a\n'
    i, idat, w, h, bd, ct = 8, b'', None, None, None, None
    while i < len(d):
        ln = struct.unpack('>I', d[i:i + 4])[0]
        typ = d[i + 4:i + 8]
        data = d[i + 8:i + 8 + ln]
        i += 12 + ln
        if typ == b'IHDR':
            w, h, bd, ct = struct.unpack('>IIBB', data[:10])
        elif typ == b'IDAT':
            idat += data
        elif typ == b'IEND':
            break
    raw = zlib.decompress(idat)
    ch = {0: 1, 2: 3, 4: 2, 6: 4}[ct]
    assert bd == 8, 'only 8-bit'
    stride = w * ch
    out = bytearray(h * stride)
    prev = bytearray(stride)
    pos = 0
    for y in range(h):
        f = raw[pos]
        pos += 1
        line = bytearray(raw[pos:pos + stride])
        pos += stride
        if f == 1:
            for x in range(ch, stride):
                line[x] = (line[x] + line[x - ch]) & 255
        elif f == 2:
            for x in range(stride):
                line[x] = (line[x] + prev[x]) & 255
        elif f == 3:
            for x in range(stride):
                a = line[x - ch] if x >= ch else 0
                line[x] = (line[x] + ((a + prev[x]) >> 1)) & 255
        elif f == 4:
            for x in range(stride):
                a = line[x - ch] if x >= ch else 0
                b = prev[x]
                c = prev[x - ch] if x >= ch else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                line[x] = (line[x] + pr) & 255
        out[y * stride:(y + 1) * stride] = line
        prev = line
    return w, h, ch, out


def quantize(w, h, ch, px, step):
    half = step // 2
    q = bytearray(px)
    if ch >= 3:
        for i in range(0, len(q), ch):
            q[i] = min(255, ((q[i] + half) // step) * step)
            q[i + 1] = min(255, ((q[i + 1] + half) // step) * step)
            q[i + 2] = min(255, ((q[i + 2] + half) // step) * step)
    return q


def encode(w, h, ch, px, out_path):
    stride = w * ch
    ct = {1: 0, 3: 2, 4: 6}[ch]
    raw = bytearray()
    prev = bytearray(stride)
    for y in range(h):
        line = px[y * stride:(y + 1) * stride]
        best = None
        for f in range(5):
            if f == 0:
                flt = line
            elif f == 1:
                flt = bytearray((line[x] - (line[x - ch] if x >= ch else 0)) & 255 for x in range(stride))
            elif f == 2:
                flt = bytearray((line[x] - prev[x]) & 255 for x in range(stride))
            elif f == 3:
                flt = bytearray(
                    (line[x] - (((line[x - ch] if x >= ch else 0) + prev[x]) >> 1)) & 255 for x in range(stride))
            else:
                flt = bytearray(stride)
                for x in range(stride):
                    a = line[x - ch] if x >= ch else 0
                    b = prev[x]
                    c = prev[x - ch] if x >= ch else 0
                    p = a + b - c
                    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                    pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                    flt[x] = (line[x] - pr) & 255
            score = sum(v if v < 128 else 256 - v for v in flt)
            if best is None or score < best[0]:
                best = (score, f, flt)
        raw.append(best[1])
        raw += best[2]
        prev = line

    def chunk(typ, data):
        return struct.pack('>I', len(data)) + typ + data + struct.pack('>I', zlib.crc32(typ + data) & 0xffffffff)

    ihdr = struct.pack('>IIBBBBB', w, h, 8, ct, 0, 0, 0)
    body = zlib.compress(bytes(raw), 9)
    png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', ihdr) + chunk(b'IDAT', body) + chunk(b'IEND', b'')
    open(out_path, 'wb').write(png)
    return len(png)


if __name__ == '__main__':
    src, dst = sys.argv[1], sys.argv[2]
    step = int(sys.argv[3]) if len(sys.argv) > 3 else 4
    w, h, ch, px = decode(src)
    q = quantize(w, h, ch, px, step)
    n = encode(w, h, ch, q, dst)
    print(f'{src} -> {dst}  {w}x{h} ch={ch} step={step}  {n/1024:.0f} KB')
