# 用图标文件夹里的 PNG 重新拼一个多尺寸 .ico（不依赖 Pillow）。
# 用法： python tools/build_ico.py <图标目录> <输出 ico>
#   icon_new_256.png / icon_128.png / icon_64.png / icon_48.png / icon_32.png 原样打包；
#   16px 由 128px 在预乘 alpha 下做面积平均降采样（直接缩放会出现黑边）。
import struct, sys, zlib

def read_png(path):
    data = open(path, 'rb').read()
    assert data[:8] == b'\x89PNG\r\n\x1a\n', path
    pos, idat, w, h = 8, b'', 0, 0
    while pos < len(data):
        ln, = struct.unpack('>I', data[pos:pos + 4])
        typ = data[pos + 4:pos + 8]
        body = data[pos + 8:pos + 8 + ln]
        if typ == b'IHDR':
            w, h, depth, color, _, _, interlace = struct.unpack('>IIBBBBB', body)
            assert depth == 8 and color == 6 and interlace == 0, '只支持 8 位 RGBA'
        elif typ == b'IDAT':
            idat += body
        elif typ == b'IEND':
            break
        pos += 12 + ln
    raw = zlib.decompress(idat)
    stride, bpp = w * 4, 4
    out, prev = [], bytearray(stride)
    p = 0
    for _ in range(h):
        f = raw[p]
        line = bytearray(raw[p + 1:p + 1 + stride])
        p += 1 + stride
        for i in range(stride):
            a = line[i - bpp] if i >= bpp else 0
            b = prev[i]
            c = prev[i - bpp] if i >= bpp else 0
            if f == 1:
                line[i] = (line[i] + a) & 0xFF
            elif f == 2:
                line[i] = (line[i] + b) & 0xFF
            elif f == 3:
                line[i] = (line[i] + (a + b) // 2) & 0xFF
            elif f == 4:
                pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)
                pr = a if pa <= pb and pa <= pc else (b if pb <= pc else c)
                line[i] = (line[i] + pr) & 0xFF
        out.append(bytes(line))
        prev = line
    return w, h, out

def write_png(w, h, rows):
    def chunk(typ, body):
        return (struct.pack('>I', len(body)) + typ + body +
                struct.pack('>I', zlib.crc32(typ + body) & 0xFFFFFFFF))
    raw = b''.join(b'\x00' + r for r in rows)
    return (b'\x89PNG\r\n\x1a\n' +
            chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 6, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(raw, 9)) + chunk(b'IEND', b''))

def downscale(w, h, rows, size):
    """面积平均降采样，在预乘 alpha 空间里算，避免透明边缘发黑。
    支持任意比例（源尺寸不必是目标尺寸的整数倍）。"""
    sx, sy = w / size, h / size
    dst = []
    for y in range(size):
        line = bytearray()
        y0, y1 = y * sy, (y + 1) * sy
        for x in range(size):
            x0, x1 = x * sx, (x + 1) * sx
            r = g = b = a = wsum = 0.0
            for src_y in range(int(y0), min(h, int(y1) + 1)):
                cov_y = min(y1, src_y + 1) - max(y0, src_y)
                if cov_y <= 0:
                    continue
                row = rows[src_y]
                for src_x in range(int(x0), min(w, int(x1) + 1)):
                    cov_x = min(x1, src_x + 1) - max(x0, src_x)
                    if cov_x <= 0:
                        continue
                    wt = cov_x * cov_y
                    i = src_x * 4
                    al = row[i + 3]
                    r += row[i] * al * wt
                    g += row[i + 1] * al * wt
                    b += row[i + 2] * al * wt
                    a += al * wt
                    wsum += wt
            if a > 0:
                line += bytes((min(255, int(r / a)), min(255, int(g / a)), min(255, int(b / a)),
                               min(255, int(a / wsum))))
            else:
                line += b'\x00\x00\x00\x00'
        dst.append(bytes(line))
    return dst

def main():
    folder, out_path = sys.argv[1].rstrip('\\/'), sys.argv[2]
    plan = [(256, 'icon_new_256.png'), (128, 'icon_128.png'), (64, 'icon_64.png'),
            (48, 'icon_48.png'), (32, 'icon_32.png')]
    blobs = []
    for size, name in plan:
        data = open(f'{folder}/{name}', 'rb').read()
        w, h = struct.unpack('>II', data[16:24])
        assert w == size and h == size, f'{name} 不是 {size}x{size}'
        blobs.append((size, data))
    # 缺的档自己从 256 做面积平均：16/24 是 Explorer 列表和小图标视图常用的，
    # 96 是"大图标"缩放档；缺档时系统会拿别的尺寸硬缩，边缘会糊。
    w, h, rows = read_png(f'{folder}/icon_new_256.png')
    for size in (96, 24, 16):
        blobs.append((size, write_png(size, size, downscale(w, h, rows, size))))

    blobs.sort(key=lambda it: -it[0])
    head = struct.pack('<HHH', 0, 1, len(blobs))
    offset = 6 + 16 * len(blobs)
    entries, body = b'', b''
    for size, data in blobs:
        entries += struct.pack('<BBBBHHII', size if size < 256 else 0, size if size < 256 else 0, 0, 0, 1, 32,
                               len(data), offset + len(body))
        body += data
    open(out_path, 'wb').write(head + entries + body)
    print(f'{out_path}: ' + ', '.join(f'{s}px/{len(d)}B' for s, d in blobs))

main()
