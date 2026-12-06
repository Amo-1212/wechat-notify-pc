import ctypes, subprocess, sys, time, os
from ctypes import wintypes

u32 = ctypes.windll.user32
g32 = ctypes.windll.gdi32

exe = sys.argv[1]
out = sys.argv[2]
arg = sys.argv[3] if len(sys.argv) > 3 else "--principle"

proc = subprocess.Popen([exe] + sys.argv[3:])

# 窗口刚 Create 时尺寸可能还是 0，等它真的排好版再抓
hwnd = 0
r = wintypes.RECT()
for _ in range(40):
    time.sleep(0.25)
    hwnd = u32.FindWindowW("WcnPanel", None)
    if hwnd:
        u32.GetWindowRect(hwnd, ctypes.byref(r))
        if r.right - r.left > 100:
            break
if not hwnd:
    print("no window")
    proc.kill()
    sys.exit(1)

u32.SetForegroundWindow(hwnd)
u32.SetWindowPos(hwnd, -1, 0, 0, 0, 0, 0x0001 | 0x0002 | 0x0040)
time.sleep(0.8)

u32.GetWindowRect(hwnd, ctypes.byref(r))
w, h = r.right - r.left, r.bottom - r.top
print("rect", r.left, r.top, w, h)

hdc = u32.GetWindowDC(hwnd)
mdc = g32.CreateCompatibleDC(hdc)
bmp = g32.CreateCompatibleBitmap(hdc, w, h)
g32.SelectObject(mdc, bmp)
g32.BitBlt(mdc, 0, 0, w, h, hdc, 0, 0, 0x00CC0020 | 0x40000000)

class BITMAPINFOHEADER(ctypes.Structure):
    _fields_ = [("biSize", wintypes.DWORD), ("biWidth", wintypes.LONG), ("biHeight", wintypes.LONG),
                ("biPlanes", wintypes.WORD), ("biBitCount", wintypes.WORD), ("biCompression", wintypes.DWORD),
                ("biSizeImage", wintypes.DWORD), ("biXPelsPerMeter", wintypes.LONG),
                ("biYPelsPerMeter", wintypes.LONG), ("biClrUsed", wintypes.DWORD), ("biClrImportant", wintypes.DWORD)]

class BITMAPINFO(ctypes.Structure):
    _fields_ = [("bmiHeader", BITMAPINFOHEADER), ("bmiColors", wintypes.DWORD * 3)]

bi = BITMAPINFO()
bi.bmiHeader.biSize = ctypes.sizeof(BITMAPINFOHEADER)
bi.bmiHeader.biWidth = w
bi.bmiHeader.biHeight = -h
bi.bmiHeader.biPlanes = 1
bi.bmiHeader.biBitCount = 32
bi.bmiHeader.biCompression = 0

buf = ctypes.create_string_buffer(w * h * 4)
g32.GetDIBits(mdc, bmp, 0, h, buf, ctypes.byref(bi), 0)

# write BMP
import struct
hdr = struct.pack("<2sIHHI", b"BM", 14 + 40 + w * h * 4, 0, 0, 54)
ihdr = struct.pack("<IiiHHIIiiII", 40, w, -h, 1, 32, 0, w * h * 4, 0, 0, 0, 0)
raw = buf.raw
# BGRA -> keep, BMP 32bpp BI_RGB is fine
with open(out, "wb") as f:
    f.write(hdr + ihdr + raw)

g32.DeleteObject(bmp)
g32.DeleteDC(mdc)
u32.ReleaseDC(hwnd, hdc)
print("saved", out)

proc.kill()
