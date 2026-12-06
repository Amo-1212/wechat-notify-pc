
#define NOMINMAX
#include <windows.h>
#include <wincodec.h>
#include <cstdio>
#include <cstdarg>
#include <string>
#include <vector>
#include <algorithm>
#include <wrl/client.h>
template <typename T> using ComPtr = Microsoft::WRL::ComPtr<T>;

static void Log(const wchar_t* fmt, ...) {
    wchar_t buf[1024]; va_list ap; va_start(ap, fmt);
    _vsnwprintf_s(buf, _TRUNCATE, fmt, ap); va_end(ap);
    wprintf(L"%s\n", buf);
}

static std::wstring AppDataDir() { return L"C:\\Users\\Amo\\AppData\\Local\\WeChatNotify"; }
namespace {

std::wstring AvatarCacheDir()
{
    const std::wstring dir = AppDataDir() + L"\\avatars";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

// 会话名做文件名不安全（可能含 \ / : * ? " < > |），用 FNV-1a 哈希成固定长度的名字。
std::wstring AvatarPathFor(const std::wstring& chat)
{
    uint64_t h = 1469598103934665603ull;
    for (const wchar_t c : chat) {
        h ^= uint64_t(c);
        h *= 1099511628211ull;
    }
    wchar_t name[32]{};
    swprintf_s(name, L"%016llx.png", static_cast<unsigned long long>(h));
    return AvatarCacheDir() + L"\\" + name;
}

// 截屏幕上一块区域，裁掉行背景后按本体原尺寸存 PNG（卡片绘制时按需缩放，不预放大）。
// 要求目标点属于微信窗口，否则说明被挡住。
bool CaptureRegion(HWND target, const RECT& rc, const std::wstring& outPath)
{
    if (rc.right - rc.left < 8 || rc.bottom - rc.top < 8)
        return false;
    const POINT center{(rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2};
    DWORD targetPid = 0, underPid = 0;
    GetWindowThreadProcessId(target, &targetPid);
    const HWND under = WindowFromPoint(center);
    if (under)
        GetWindowThreadProcessId(under, &underPid);
    if (!under || underPid != targetPid) {
        Log(L"avatar: 目标区域被别的窗口盖住（under=%p），不截");
        return false;
    }

    const int w = rc.right - rc.left, h = rc.bottom - rc.top;
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateCompatibleBitmap(screen, w, h);
    HGDIOBJ old = SelectObject(mem, bmp);
    const BOOL blt = BitBlt(mem, 0, 0, w, h, screen, rc.left, rc.top, SRCCOPY | CAPTUREBLT);
    SelectObject(mem, old);
    ReleaseDC(nullptr, screen);
    if (!blt) {
        DeleteObject(bmp);
        DeleteDC(mem);
        return false;
    }

    bool ok = false;
    ComPtr<IWICImagingFactory> wic;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.GetAddressOf()))) &&
        wic) {
        ComPtr<IWICBitmap> src;
        ComPtr<IWICBitmapScaler> scaler;
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapEncoder> enc;
        ComPtr<IWICBitmapFrameEncode> frame;
        if (SUCCEEDED(wic->CreateBitmapFromHBITMAP(bmp, nullptr, WICBitmapIgnoreAlpha, src.GetAddressOf())) && src &&
            SUCCEEDED(wic->CreateBitmapScaler(scaler.GetAddressOf())) && scaler) {
            // 区域估算比头像本体大一点，四周会带上行背景（白底 / 绿色选中底）：
            // 自动把与角落背景同色的均匀边裁掉，只留头像本体再缩放。
            int bx = 0, by = 0, bw = w, bh = h;
            {
                BITMAPINFO bi{};
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = w;
                bi.bmiHeader.biHeight = -h; // 顶行在前
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                bi.bmiHeader.biCompression = BI_RGB;
                std::vector<BYTE> px(size_t(w) * h * 4);
                HGDIOBJ restore = SelectObject(mem, bmp);
                const BOOL got = GetDIBits(mem, bmp, 0, UINT(h), px.data(), &bi, DIB_RGB_COLORS);
                SelectObject(mem, restore);
                if (got) {
                    const auto at = [&px, w](int x, int y) -> const BYTE* {
                        return px.data() + (size_t(y) * w + x) * 4;
                    };
                    // 行背景可能是白底或绿色选中底，按角落取色会混色匹配不上；
                    // 改判「近单色」：一行/列内每个通道极差 <= 12 就当背景边裁掉。
                    const auto rowBg = [&](int y) {
                        BYTE lo[3] = {255, 255, 255}, hi[3] = {0, 0, 0};
                        for (int x = 0; x < w; ++x) {
                            const BYTE* c = at(x, y);
                            for (int k = 0; k < 3; ++k) {
                                lo[k] = std::min(lo[k], c[k]);
                                hi[k] = std::max(hi[k], c[k]);
                            }
                        }
                        return hi[0] - lo[0] <= 12 && hi[1] - lo[1] <= 12 && hi[2] - lo[2] <= 12;
                    };
                    const auto colBg = [&](int x) {
                        BYTE lo[3] = {255, 255, 255}, hi[3] = {0, 0, 0};
                        for (int y = 0; y < h; ++y) {
                            const BYTE* c = at(x, y);
                            for (int k = 0; k < 3; ++k) {
                                lo[k] = std::min(lo[k], c[k]);
                                hi[k] = std::max(hi[k], c[k]);
                            }
                        }
                        return hi[0] - lo[0] <= 12 && hi[1] - lo[1] <= 12 && hi[2] - lo[2] <= 12;
                    };
                    int top = 0, bottom = h - 1, left = 0, right = w - 1;
                    while (top < bottom && rowBg(top))
                        ++top;
                    while (bottom > top && rowBg(bottom))
                        --bottom;
                    while (left < right && colBg(left))
                        ++left;
                    while (right > left && colBg(right))
                        --right;
                    if (right - left + 1 >= 12 && bottom - top + 1 >= 12) {
                        bx = left;
                        by = top;
                        bw = right - left + 1;
                        bh = bottom - top + 1;
                        Log(L"avatar: 裁掉行背景，本体 %dx%d（原 %dx%d）", bw, bh, w, h);
                    }
                }
            }
            ComPtr<IWICBitmapClipper> clip;
            WICRect box{bx, by, bw, bh};
            const bool clipped =
                SUCCEEDED(wic->CreateBitmapClipper(clip.GetAddressOf())) && clip &&
                SUCCEEDED(clip->Initialize(src.Get(), &box));
            // 存本体原尺寸：Mac 卡片头像 46 DIP、Win11 卡 20 DIP、面板 22 DIP，
            // 128 是拍脑袋的数，放大只糊不清；显示端自己按 DPI 缩放即可。
            const UINT ow = UINT(bw), oh = UINT(bh);
            bool scaled = false;
            if (clipped)
                scaled = SUCCEEDED(
                    scaler->Initialize(clip.Get(), ow, oh, WICBitmapInterpolationModeFant));
            else
                scaled = SUCCEEDED(
                    scaler->Initialize(src.Get(), ow, oh, WICBitmapInterpolationModeFant));
            if (scaled && SUCCEEDED(wic->CreateStream(stream.GetAddressOf())) &&
            SUCCEEDED(stream->InitializeFromFilename(outPath.c_str(), GENERIC_WRITE)) &&
            SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, enc.GetAddressOf())) &&
            SUCCEEDED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
            SUCCEEDED(enc->CreateNewFrame(frame.GetAddressOf(), nullptr)) &&
            SUCCEEDED(frame->Initialize(nullptr))) {
            // 抓歪了（区域落在空白/纯色上）就别当成功：头像图至少要有明暗变化
            bool hasDetail = false;
            ComPtr<IWICBitmap> probe;
            if (SUCCEEDED(wic->CreateBitmapFromSource(scaler.Get(), WICBitmapCacheOnLoad, probe.GetAddressOf())) && probe) {
                ComPtr<IWICBitmapLock> lock;
                WICRect all{0, 0, INT32(ow), INT32(oh)};
                if (SUCCEEDED(probe->Lock(&all, WICBitmapLockRead, lock.GetAddressOf())) && lock) {
                    UINT cb = 0;
                    BYTE* data = nullptr;
                    if (SUCCEEDED(lock->GetDataPointer(&cb, &data)) && data && cb >= ow * oh * 4u) {
                        double sum = 0, sum2 = 0;
                        const size_t n = size_t(ow) * oh;
                        for (size_t i = 0; i < n; ++i) {
                            const double lum = 0.114 * data[i * 4] + 0.587 * data[i * 4 + 1] + 0.299 * data[i * 4 + 2];
                            sum += lum;
                            sum2 += lum * lum;
                        }
                        const double mean = sum / double(n);
                        const double var = sum2 / double(n) - mean * mean;
                        hasDetail = var > 36.0; // 标准差 > 6
                    }
                }
            }
            if (!hasDetail) {
                Log(L"avatar: 截到的区域几乎是纯色，判失败");
                ok = false;
            } else {
                WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
                frame->SetSize(INT32(ow), INT32(oh));
                frame->SetPixelFormat(&fmt);
                ok = SUCCEEDED(frame->WriteSource(scaler.Get(), nullptr)) && SUCCEEDED(frame->Commit()) && SUCCEEDED(enc->Commit());
            }
            } // 第二个 if（编码器链）结束
        } // 第一个 if（src/scaler 就绪）结束
    } // wic 工厂 if 结束
    DeleteObject(bmp);
    DeleteDC(mem);
    return ok;
}


} // namespace

LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }

int main() {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WNDCLASSW wc{}; wc.lpfnWndProc = WndProc; wc.lpszClassName = L"WcnCapTest";
    wc.hInstance = GetModuleHandleW(nullptr); wc.hbrBackground = CreateSolidBrush(RGB(200, 120, 60));
    RegisterClassW(&wc);
    HWND w = CreateWindowExW(0, wc.lpszClassName, L"cap", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                             60, 60, 300, 220, nullptr, nullptr, wc.hInstance, nullptr);
    HDC dc = GetDC(w);
    RECT rc; GetClientRect(w, &rc);
    FillRect(dc, &rc, CreateSolidBrush(RGB(235, 235, 235)));
    HBRUSH dark = CreateSolidBrush(RGB(60, 90, 160));
    SelectObject(dc, GetStockObject(NULL_PEN));
    SelectObject(dc, dark);
    Ellipse(dc, 10, 10, 90, 90);
    ReleaseDC(w, dc);

    const wchar_t* out = L"C://Users//Amo//AppData//Local//Temp//wcn_cap_test.png";
    DeleteFileW(out);
    // 窗口在 (60,60)，标题栏约 33px：屏幕坐标里圆块区域约 (90,100)-(130,140)
    RECT area{90, 100, 130, 140};
    for (int round = 1; round <= 2; ++round) {
        bool ok = CaptureRegion(w, area, out);
        printf("round %d: %s\n", round, ok ? "ok" : "FAILED");
    }
    return 0;
}
