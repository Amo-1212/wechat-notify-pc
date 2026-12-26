#include "card.h"

#include "gpu_render.h"
#include "log.h"
#include "resource.h"
#include "uia_reader.h"

#include <windows.h>
#include <windowsx.h>

#include <d2d1.h>
#include <d2d1helper.h>
#include <dwrite.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace wcn {

namespace {

constexpr wchar_t kCardClass[] = L"WcnCard";
constexpr wchar_t kEngineClass[] = L"WcnEngine";

// 尺寸单位：DIP。实际像素 = DIP * DPI 缩放。
// kShadow / kShadowMac 是投影留白：窗口比卡片四周各大一截，投影画在这块留白里。
// 留白必须 ≥ 投影最外层扩张（层数 × growStep + 向下偏移 3），否则投影会被窗口边缘切平：
//   普通卡片 14 × 1.1 + 3 = 18.4 → 20；
//   胶囊     5  × 1.1 + 3 =  8.5 → 10。
constexpr float kW = 364, kH = 120, kRadius = 8, kShadow = 20, kGap = 8, kMargin = 16, kPad = 16;
// Mac 风格：宽度与卡片一致，高度按旧比例缩小；背景复用卡片配色，四角用连续曲率圆角。
constexpr float kWm = 360, kHm = 68, kRadiusMac = 25, kShadowMac = 10, kGapMac = kGap;

// 堆叠翻页（Atrium 风格）：滚轮给速度 → 摩擦衰减 → 临界阻尼弹簧吸附整卡；首尾少量越界再弹回。
// 参数与 Atrium 的 notification_paint.cpp 同量级（push 6.5 / friction 5.5 / spring 110 / overrun 8）。
constexpr float kStPush = 6.0f, kStFriction = 5.5f, kStCoast = 2.5f, kStSpring = 110.0f, kStOverrun = 7.0f;
constexpr float kStPeek = 12.0f, kStLift = 22.0f; // 后面卡露边 / 翻走卡抬升（DIP）
constexpr ULONGLONG kStFollowMs = 90;             // 触控板细步：停手 90ms 后吸附
constexpr ULONGLONG kStPushThrottleMs = 250;      // 两次翻页最小间隔，防连滚时“一直闪”

DWORD GetDpi()
{
    DPI_AWARENESS_CONTEXT ctx = GetThreadDpiAwarenessContext();
    const UINT dpi = GetDpiForSystem();
    (void)ctx;
    return dpi ? dpi : 96;
}

bool SystemUsesDark()
{
    DWORD light = 1, size = sizeof(light);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme",
                     RRF_RT_REG_DWORD, nullptr, &light, &size) == ERROR_SUCCESS)
        return light == 0;
    return true;
}

// 连续曲率圆角（squircle / iOS 平滑圆角）：每角两段三次贝塞尔，直边到曲线的曲率为 0。
// 参数按 Figma corner smoothing 60%（iOS 预设）的近似实现。
ComPtr<ID2D1PathGeometry> MakeSmoothRectGeometry(ID2D1Factory* factory, const D2D1_RECT_F& rect, float radius)
{
    if (!factory || radius <= 0)
        return nullptr;
    const float w = rect.right - rect.left, h = rect.bottom - rect.top;
    radius = std::min(radius, std::min(w, h) / 2.8f); // 过渡区各占 1.4r，避免上下两角重叠

    constexpr float smooth = 0.4f; // 80 高卡片放不下 60% 平滑的过渡区，取 40% 兼顾"曲率连续"与直边
    const float c = 0.2929f * radius;
    const float b = float(1.5 * std::pow(2.0 * c * c, 1.5) / (c * radius));
    const float a = radius * (1.0f + smooth) - c - c - b;
    const float ab = a + b, cb = c + b, abc = a + b + c, abcc = a + b + c + c;

    ComPtr<ID2D1PathGeometry> geo;
    HRESULT hr = factory->CreatePathGeometry(geo.GetAddressOf());
    if (FAILED(hr)) {
        Log(L"card: CreatePathGeometry 失败 0x%08X", unsigned(hr));
        return nullptr;
    }
    ComPtr<ID2D1GeometrySink> sink;
    hr = geo->Open(sink.GetAddressOf());
    if (FAILED(hr)) {
        Log(L"card: GeometrySink Open 失败 0x%08X", unsigned(hr));
        return nullptr;
    }

    sink->SetFillMode(D2D1_FILL_MODE_WINDING);
    float x = rect.left, y = rect.top;
    // 关键：先把跟踪点移到起笔位置，否则后面所有相对坐标都会少算 abcc（上边会跑到卡片外面）。
    y += abcc;
    sink->BeginFigure(D2D1::Point2F(x, y), D2D1_FIGURE_BEGIN_FILLED);
    auto bez = [&](float dx1, float dy1, float dx2, float dy2, float dx3, float dy3) {
        sink->AddBezier(D2D1::BezierSegment(D2D1::Point2F(x + dx1, y + dy1), D2D1::Point2F(x + dx2, y + dy2),
                                            D2D1::Point2F(x + dx3, y + dy3)));
        x += dx3;
        y += dy3;
    };
    auto line = [&](float x2, float y2) {
        sink->AddLine(D2D1::Point2F(x2, y2));
        x = x2;
        y = y2;
    };

    // 左上
    bez(0, -a, 0, -ab, c, -abc);
    bez(c, -c, cb, -c, abc, -c);
    line(rect.right - abcc, y);
    // 右上
    bez(a, 0, ab, 0, abc, c);
    bez(c, c, c, cb, c, abc);
    line(x, rect.bottom - abcc);
    // 右下
    bez(0, a, 0, ab, -c, abc);
    bez(-c, c, -cb, c, -abc, c);
    line(rect.left + abcc, y);
    // 左下
    bez(-a, 0, -ab, 0, -abc, -c);
    bez(-c, -c, -c, -cb, -c, -abc);
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    hr = sink->Close();
    if (FAILED(hr))
        Log(L"card: GeometrySink Close 失败 0x%08X", unsigned(hr));
    return geo;
}

// 圆角矩形覆盖率（0–1，边缘 1px 羽化），用于把截屏背景裁成卡片的形状。
inline float RoundedCoverage(float px, float py, const D2D1_RECT_F& r, float radius)
{
    if (px < r.left || px > r.right || py < r.top || py > r.bottom)
        return 0.0f;
    const float cx = std::clamp(px, r.left + radius, r.right - radius);
    const float cy = std::clamp(py, r.top + radius, r.bottom - radius);
    const float dx = px - cx, dy = py - cy;
    const float d = std::sqrt(dx * dx + dy * dy);
    return std::clamp(radius + 0.5f - d, 0.0f, 1.0f);
}

// 桌面快照的只读视图（像素 BGRA、自上而下，和 BitBlt 出来的 DIB 一致）
struct DeskShot {
    const unsigned char* px = nullptr;
    int x = 0, y = 0, w = 0, h = 0;
    size_t bytes = 0; // 快照实际字节数：必须 >= w*h*4，否则索引会越界读（多屏/截图失败时崩 0xc0000005）
    bool valid() const {
        if (!px || w <= 0 || h <= 0)
            return false;
        // 用 64 位算，防 w*h*4 溢出；字节数不足一律当无效，绝不进 memcpy
        const unsigned long long need = (unsigned long long)(unsigned int)w * (unsigned int)h * 4ull;
        return (unsigned long long)bytes >= need;
    }
};

// 方框模糊核心：从快照里取出 iw*ih 块、三趟方框模糊、抠出卡片区做圆角预乘。
// 抽成独立函数是为了能在外面用 __try/__except 兜底——本函数内所有可能越界的
// 索引在调用前已钳制，但多屏/损坏快照仍可能触发 SEH 访问冲突；崩了也只返回 false，
// 让上层跳过模糊背景，绝不把整个程序带崩。
static bool BoxBlurBg(ID2D1RenderTarget* rt, const DeskShot& desk, int x, int y, int w, int h, int r, float radius,
                      const D2D1_RECT_F& card, ComPtr<ID2D1Bitmap>& out)
{
    const int pad = std::min(2 * r, 260);
    // 取样区域比卡片四周各多 pad，并裁到快照范围内。
    // 全程用 64 位有符号坐标计算：多屏时 x/y 可能是很大的负数，int 加减会溢出成
    // 正数，进而在下面 (ay-desk.y+row) 处越界读 desk.px → 0xc0000005。
    const long long x64 = x, y64 = y, w64 = w, h64 = h;
    const long long dx = desk.x, dy = desk.y, dw = desk.w, dh = desk.h;
    const long long ax = std::max(x64 - pad, dx), ay = std::max(y64 - pad, dy);
    const long long bx = std::min(x64 + w64 + pad, dx + dw), by = std::min(y64 + h64 + pad, dy + dh);
    if (bx - ax < w64 || by - ay < h64) // 快照里装不下整张卡片（贴边/多屏错位），这次就不做模糊
        return true;
    const long long bw = bx - ax, bh = by - ay; // 实际取样尺寸
    const long long offx = x64 - ax, offy = y64 - ay; // 卡片在取样里的左上角
    // 最后一道闸：取样矩形必须完整落在快照内，任一维超限就放弃，绝不进 memcpy。
    if (bw <= 0 || bh <= 0 || ax < dx || ay < dy || bx > dx + dw || by > dy + dh)
        return true;
    const int iw = int(bw), ih = int(bh), ioffx = int(offx), ioffy = int(offy);

    std::vector<unsigned char> src(size_t(iw) * ih * 4), dst(src.size());
    for (int row = 0; row < ih; ++row) {
        const size_t sy = size_t(ay - dy + row), sx = size_t(ax - dx);
        // 逐行校验源指针落在快照内（防御性：任何算错都跳过这行）
        if (sy >= size_t(dh) || sx > size_t(dw) || sx + size_t(iw) > size_t(dw))
            continue;
        const unsigned char* s = desk.px + (sy * size_t(dw) + sx) * 4;
        std::memcpy(src.data() + size_t(row) * iw * 4, s, size_t(iw) * 4);
    }

    for (int pass = 0; pass < 3; ++pass) {
        const int win = 2 * r + 1;
        for (int row = 0; row < ih; ++row) { // 横向
            for (int c = 0; c < 3; ++c) {
                int sum = 0;
                for (int i = -r; i <= r; ++i)
                    sum += src[(size_t(row) * iw + std::clamp(i, 0, iw - 1)) * 4 + c];
                for (int i = 0; i < iw; ++i) {
                    dst[(size_t(row) * iw + i) * 4 + c] = (unsigned char)(sum / win);
                    sum += src[(size_t(row) * iw + std::clamp(i + r + 1, 0, iw - 1)) * 4 + c] -
                           src[(size_t(row) * iw + std::clamp(i - r, 0, iw - 1)) * 4 + c];
                }
            }
        }
        std::memcpy(src.data(), dst.data(), src.size());
        for (int col = 0; col < iw; ++col) { // 纵向
            for (int c = 0; c < 3; ++c) {
                int sum = 0;
                for (int i = -r; i <= r; ++i)
                    sum += src[(size_t(std::clamp(i, 0, ih - 1)) * iw + col) * 4 + c];
                for (int row = 0; row < ih; ++row) {
                    dst[(size_t(row) * iw + col) * 4 + c] = (unsigned char)(sum / win);
                    sum += src[(size_t(std::clamp(row + r + 1, 0, ih - 1)) * iw + col) * 4 + c] -
                           src[(size_t(std::clamp(row - r, 0, ih - 1)) * iw + col) * 4 + c];
                }
            }
        }
        std::memcpy(src.data(), dst.data(), src.size());
    }

    // 把卡片那块抠出来，做圆角遮罩 + 预乘
    std::vector<unsigned char> fin(size_t(w) * h * 4);
    for (int row = 0; row < h; ++row) {
        // 源行必须落在 src 内：卡片取样区装不下时（理论上前面已挡）跳过，防止越界读
        if (ioffy + row < 0 || ioffy + row >= ih || ioffx < 0 || ioffx + w > iw)
            continue;
        const unsigned char* srow = src.data() + (size_t(ioffy + row) * iw + ioffx) * 4;
        unsigned char* drow = fin.data() + size_t(row) * w * 4;
        std::memcpy(drow, srow, size_t(w) * 4);
    }
    for (int row = 0; row < h; ++row) {
        for (int col = 0; col < w; ++col) {
            unsigned char* p4 = fin.data() + (size_t(row) * w + col) * 4;
            // 这里必须用页面内坐标：fin 已经从截图里按 offx/offy 裁成整页大小，
            // 而 card 也是页面坐标系（shadow..shadow+卡片宽）。早先用的是屏幕绝对坐标
            // （x + col），永远落在 card 外面，遮罩把 alpha 全算成 0，模糊底图等于没有。
            const float a = RoundedCoverage(float(col) + 0.5f, float(row) + 0.5f, card, radius);
            const unsigned char av = (unsigned char)std::lround(a * 255.0f);
            for (int c = 0; c < 3; ++c)
                p4[c] = (unsigned char)(p4[c] * av / 255);
            p4[3] = av;
        }
    }

    const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    rt->CreateBitmap(D2D1::SizeU(UINT(w), UINT(h)), fin.data(), UINT(w) * 4, props, out.GetAddressOf());
    return true;
}

// 「模糊」滑块：从桌面快照里裁出卡片背后那块做方框模糊，再按圆角裁好当背景。
// 快照只在屏幕上没有卡片时截（见 ToastHost::Show），所以不会把卡片自己拍进去。
// 截图范围比卡片四周各多一圈（pad）：方框模糊在边界只能重复采样边缘像素，
// 不补这一圈，模糊值大时四周就会出现被拉长的色带。
ComPtr<ID2D1Bitmap> CaptureBackdrop(ID2D1RenderTarget* rt, const DeskShot& desk, int x, int y, int w, int h,
                                    int blurPx, const D2D1_RECT_F& card, float radius)
{
    ComPtr<ID2D1Bitmap> out;
    if (!rt || !desk.valid() || w <= 0 || h <= 0 || blurPx <= 0)
        return out;

    const int r = std::clamp(blurPx, 1, 200);
    // 核心计算抽到独立函数，所有索引在 BoxBlurBg 内用 size_t + 逐级边界校验钳制，
    // 多屏负坐标/损坏快照都不会越界读 desk.px（这是 2.5 在别人机器 0xc0000005 的根因）。
    BoxBlurBg(rt, desk, x, y, w, h, r, radius, card, out);
    return out;
}

// 旧路径保留（编译期不再调用）：下面这段是重构前的实现，仅作对照，避免误删。

// 阴影滑块（0–100%）→ 投影强度系数：30% 即出厂强度 1.0，上限 2.0 免得糊成一片。
inline float ShadowBoost(int shadow)
{
    return std::min(2.0f, float(std::clamp(shadow, 0, 100)) / 30.0f);
}

// 卡片背景：投影 + 浅/深两套配色 + 描边。普通卡片和 Mac 风格共用，保证背景完全一致。
void DrawCardBackground(ID2D1RenderTarget* rt, const D2D1_RECT_F& card, float radius, bool dark, float s,
                        float bgAlpha, bool smooth = false, float shadowBoost = 1.0f)
{
    ComPtr<ID2D1SolidColorBrush> brush;
    rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0), brush.GetAddressOf());

    // shadowBoost <= 0 表示不画投影（阴影滑块拉到 0）。
    if (brush && shadowBoost > 0.0f) {
        const int layers = smooth ? 5 : 14;      // Mac 阴影更紧凑，窗口留白可收窄
        const float growStep = 1.1f;
        for (int i = layers; i >= 1; --i) {
            const float grow = float(i) * growStep * s;
            const float alpha = (dark ? 0.030f : 0.022f) * (1.0f - float(i) / float(layers + 2)) * shadowBoost;
            brush->SetColor(D2D1::ColorF(0, 0, 0, alpha));
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(card.left - grow, card.top - grow + 3 * s, card.right + grow, card.bottom + grow + 3 * s),
                                  radius + grow * 0.6f, radius + grow * 0.6f),
                brush.Get());
        }
    }

    // 浅色统一用 #FC→#F2 的灰白渐变：卡片在纯白背景上也有明确边界。
    // 之前 Mac 单独用 1.0→0xFA 的“纯白”，顶部 20px 和白色桌面完全同色，看起来像凭空多了一块白。
    const D2D1_COLOR_F top = dark ? D2D1::ColorF(0x2E / 255.0f, 0x2E / 255.0f, 0x2E / 255.0f, bgAlpha)
                                  : D2D1::ColorF(0xFC / 255.0f, 0xFC / 255.0f, 0xFC / 255.0f, bgAlpha);
    const D2D1_COLOR_F bottom = dark ? D2D1::ColorF(0x25 / 255.0f, 0x25 / 255.0f, 0x25 / 255.0f, bgAlpha)
                                     : D2D1::ColorF(0xF2 / 255.0f, 0xF2 / 255.0f, 0xF2 / 255.0f, bgAlpha);
    ComPtr<ID2D1GradientStopCollection> stops;
    const D2D1_GRADIENT_STOP gs[2] = {{0.0f, top}, {1.0f, bottom}};
    rt->CreateGradientStopCollection(gs, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, stops.GetAddressOf());
    ComPtr<ID2D1LinearGradientBrush> fill;
    if (stops) {
        rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(card.left, card.top),
                                                                         D2D1::Point2F(card.left, card.bottom)),
                                      stops.Get(), fill.GetAddressOf());
    }
    ComPtr<ID2D1PathGeometry> smoothGeo, smoothBorderGeo;
    if (smooth) {
        // 曲率连续的过渡区每角占 1.4r，卡片放不下时（r > 高/2.8）退回普通圆角：
        // 半径 ≥ 高/2 时 D2D 自己会画成标准胶囊，正好是胶囊卡想要的全角效果。
        const float fit = std::min(card.right - card.left, card.bottom - card.top) / 2.8f;
        if (radius <= fit + 1.0f) { // 容差 1px：胶囊默认 25 只超 0.7，仍走平滑圆角（内部会夹到 24.3）
            ComPtr<ID2D1Factory> factory;
            rt->GetFactory(factory.GetAddressOf());
            smoothGeo = MakeSmoothRectGeometry(factory.Get(), card, radius);
            smoothBorderGeo = MakeSmoothRectGeometry(
                factory.Get(), D2D1::RectF(card.left + 0.5f * s, card.top + 0.5f * s, card.right - 0.5f * s, card.bottom - 0.5f * s),
                std::max(0.0f, radius - 0.5f * s));
        }
    }
    if (fill) {
        if (smoothGeo)
            rt->FillGeometry(smoothGeo.Get(), fill.Get());
        else
            rt->FillRoundedRectangle(D2D1::RoundedRect(card, radius, radius), fill.Get());
        ComPtr<ID2D1SolidColorBrush> border;
        rt->CreateSolidColorBrush(dark ? D2D1::ColorF(1, 1, 1, 0.09f) : D2D1::ColorF(0, 0, 0, 0.07f), border.GetAddressOf());
        if (border) {
            if (smoothBorderGeo)
                rt->DrawGeometry(smoothBorderGeo.Get(), border.Get(), 1.0f * s);
            else
                rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(card.left + 0.5f * s, card.top + 0.5f * s,
                                                                      card.right - 0.5f * s, card.bottom - 0.5f * s),
                                                           radius, radius),
                                         border.Get(), 1.0f * s);
        }
    }
}

// 「随背景」（theme==3）：按通知的实际背景决定文字用黑还是白。
// 卡片底色和桌面快照那块按不透明度混合后再算亮度：亮底配黑字、暗底配白字。
// 开了模糊、背后是深色壁纸时，也不会出现「深色背景 + 黑字」看不清的情况。
// 返回 true = 用深色（黑）字。
bool AdaptiveInkDark(const std::vector<unsigned char>& desk, int deskX, int deskY, int deskW, int deskH, int cardX,
                     int cardY, int cardW, int cardH, bool cardDark, int opacity)
{
    const double cardLuma = cardDark ? 0.17 : 0.96; // 卡片自身底色的相对亮度
    double luma = cardLuma;
    const double alpha = std::clamp(opacity, 0, 100) / 100.0;
    // 不透明时卡片底色就是全部背景，不用再看桌面
    // 快照字节数必须够 w*h*4，否则索引越界读 → 0xc0000005（多屏/截图失败）
    const unsigned long long need = (unsigned long long)(unsigned int)deskW * (unsigned int)deskH * 4ull;
    if (alpha < 0.999 && deskW > 0 && deskH > 0 && (unsigned long long)desk.size() >= need) {
        // 全程 64 位：多屏负坐标下 int 加减会溢出成有效区间，进而越界读
        const long long cX = cardX, cY = cardY, cW = cardW, cH = cardH;
        const long long dx = deskX, dy = deskY, dw = deskW, dh = deskH;
        const long long x0 = std::max(cX, dx), y0 = std::max(cY, dy);
        const long long x1 = std::min(cX + cW, dx + dw), y1 = std::min(cY + cH, dy + dh);
        if (x1 > x0 && y1 > y0 && x0 >= dx && y0 >= dy && x1 <= dx + dw && y1 <= dy + dh) {
            double sum = 0.0;
            int n = 0;
            for (long long y = y0; y < y1; y += 4) { // 每 4 像素取一个点，算平均亮度够用
                const size_t rowOff = size_t(y - dy) * size_t(dw) * 4;
                if (rowOff >= desk.size())
                    break;
                const unsigned char* row = desk.data() + rowOff;
                for (long long x = x0; x < x1; x += 4) {
                    const size_t colOff = size_t(x - dx) * 4;
                    if (rowOff + colOff + 4 > desk.size())
                        break;
                    const unsigned char* px = row + colOff; // BGRA
                    sum += 0.299 * px[2] + 0.587 * px[1] + 0.114 * px[0];
                    ++n;
                }
            }
            if (n > 0) {
                const double deskLuma = sum / double(n) / 255.0;
                luma = deskLuma * (1.0 - alpha) + cardLuma * alpha;
            }
        }
    }
    return luma > 0.5; // 亮底 → 黑字
}

struct Canvas {
    // ---- CPU 路径（GDA + DCRenderTarget + UpdateLayeredWindow） ----
    HDC dc = nullptr;
    HBITMAP bmp = nullptr;
    HGDIOBJ old = nullptr;
    void* bits = nullptr;
    ComPtr<ID2D1DCRenderTarget> rt;
    // ---- GPU 路径（D3D11 + D2D DeviceContext + DComp swap chain） ----
    GpuRenderer::Surface gpu;
    bool useGpu = false;
    int w = 0, h = 0;

    ~Canvas() { Release(); }

    void Release()
    {
        gpu.Reset();
        rt.Reset();
        if (dc && old)
            SelectObject(dc, old);
        if (bmp)
            DeleteObject(bmp);
        if (dc)
            DeleteDC(dc);
        dc = nullptr;
        bmp = nullptr;
        old = nullptr;
        bits = nullptr;
        w = h = 0;
    }

    // hwnd 仅在 GPU 路径用到（DComp target 绑定窗口）。
    bool Ensure(ID2D1Factory* factory, int width, int height, HWND hwnd)
    {
        const bool wantGpu = GpuRenderer::Get().Available();
        if ((rt || gpu.swap) && w == width && h == height && useGpu == wantGpu)
            return true;
        Release();
        useGpu = wantGpu;
        if (useGpu) {
            // CreateSurface 成功必须记下 w/h，否则下一帧缓存判断恒 false，
            // 每帧 Release 重建 swap chain + visual，opacity 归零 → 卡片永远透明。
            if (GpuRenderer::Get().CreateSurface(hwnd, width, height, gpu)) {
                w = width;
                h = height;
                return true;
            }
            return false;
        }

        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = width;
        bi.bmiHeader.biHeight = -height; // 自顶向下
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        dc = CreateCompatibleDC(nullptr);
        if (!dc)
            return false;
        void* px = nullptr;
        bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &px, nullptr, 0);
        if (!bmp || !px) {
            Release();
            return false;
        }
        old = SelectObject(dc, bmp);
        w = width;
        h = height;
        bits = px;
        const D2D1_RENDER_TARGET_PROPERTIES props =
            D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
                                         D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
        if (FAILED(factory->CreateDCRenderTarget(&props, rt.GetAddressOf()))) {
            Release();
            return false;
        }
        RECT rc{0, 0, width, height};
        if (FAILED(rt->BindDC(dc, &rc))) {
            Release();
            return false;
        }
        return true;
    }

    ID2D1RenderTarget* RT()
    {
        return useGpu ? static_cast<ID2D1RenderTarget*>(GpuRenderer::Get().DC()) : static_cast<ID2D1RenderTarget*>(rt.Get());
    }

    // 预乘 alpha：整块像素按系数衰减即可整体淡入淡出（CPU 路径专用）。
    void Fade(float alpha)
    {
        if (useGpu || !bits || alpha >= 0.999f)
            return;
        const float a = std::clamp(alpha, 0.0f, 1.0f);
        auto* p = static_cast<uint8_t*>(bits);
        const size_t n = size_t(w) * size_t(h) * 4;
        for (size_t i = 0; i < n; i += 4) {
            p[i + 0] = uint8_t(p[i + 0] * a);
            p[i + 1] = uint8_t(p[i + 1] * a);
            p[i + 2] = uint8_t(p[i + 2] * a);
            p[i + 3] = uint8_t(p[i + 3] * a);
        }
    }

    void Present(HWND hwnd, int x, int y, float alpha)
    {
        if (useGpu) {
            // CPU 路径的 UpdateLayeredWindow 带 dst 会顺带移动窗口；GPU 路径的 swap->Present
            // 只更新内容，必须自己 SetWindowPos 把卡片挪到目标位置。
            SetWindowPos(hwnd, nullptr, x, y, 0, 0, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOSIZE | SWP_NOREDRAW);
            GpuRenderer::Get().PresentSurface(gpu, alpha);
            return;
        }
        if (!dc || !bmp)
            return;
        HDC screen = GetDC(nullptr);
        POINT dst{x, y};
        POINT src{0, 0};
        SIZE size{w, h};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(hwnd, screen, &dst, &size, dc, &src, 0, &blend, ULW_ALPHA);
        ReleaseDC(nullptr, screen);
    }
};

} // namespace

struct ToastHost::Painter {
    ComPtr<ID2D1Factory> d2d;
    ComPtr<IDWriteFactory> dwrite;
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IDWriteTextFormat> fApp, fTitle, fBody, fTime, fGlyph, fSmall, fMacTitle, fMacBody;
    std::map<std::wstring, ComPtr<ID2D1Bitmap>> icons;
    float scale = 0;

    bool Init()
    {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.GetAddressOf())))
            return false;
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(dwrite.GetAddressOf()))))
            return false;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.GetAddressOf()))))
            return false;
        return true;
    }

    bool EnsureFormats(float s)
    {
        if (scale == s && fTitle)
            return true;
        scale = s;
        const wchar_t* family = L"Microsoft YaHei UI";
        if (FAILED(dwrite->CreateTextFormat(family, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                            12 * s, L"zh-CN", fApp.ReleaseAndGetAddressOf())))
            return false;
        if (FAILED(dwrite->CreateTextFormat(family, nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
                                            DWRITE_FONT_STRETCH_NORMAL, 14 * s, L"zh-CN", fTitle.ReleaseAndGetAddressOf())))
            return false;
        if (FAILED(dwrite->CreateTextFormat(family, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                            13 * s, L"zh-CN", fBody.ReleaseAndGetAddressOf())))
            return false;
        if (FAILED(dwrite->CreateTextFormat(family, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                            12 * s, L"zh-CN", fTime.ReleaseAndGetAddressOf())))
            return false;
        if (FAILED(dwrite->CreateTextFormat(L"Segoe MDL2 Assets", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                            DWRITE_FONT_STRETCH_NORMAL, 9 * s, L"en-US", fGlyph.ReleaseAndGetAddressOf())))
            return false;
        if (FAILED(dwrite->CreateTextFormat(family, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                            DWRITE_FONT_STRETCH_NORMAL, 12 * s, L"zh-CN", fSmall.ReleaseAndGetAddressOf())))
            return false;

        if (fSmall) {
            fSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            fSmall->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            fSmall->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }

        // Mac 风格：标题偏大加粗、正文次之，均单行截断；尺寸按卡片宽度等比缩小。
        if (FAILED(dwrite->CreateTextFormat(family, nullptr, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL,
                                            DWRITE_FONT_STRETCH_NORMAL, 15 * s, L"zh-CN", fMacTitle.ReleaseAndGetAddressOf())))
            return false;
        if (FAILED(dwrite->CreateTextFormat(family, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                            DWRITE_FONT_STRETCH_NORMAL, 13 * s, L"zh-CN", fMacBody.ReleaseAndGetAddressOf())))
            return false;
        fMacTitle->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        fMacTitle->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        fMacBody->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        fMacBody->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        fApp->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        fApp->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        fTitle->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        fBody->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        fBody->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_DEFAULT, 0, 0);
        fTime->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        fTime->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        fTime->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        fGlyph->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        fGlyph->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        return true;
    }

    // 从 exe 取 32px 图标（带 alpha），转成 D2D 位图。
    // 程序自带图标（res/app.rc 的 IDI_APPICON）：卡片的"头像"就是它，和 exe/托盘一致。
    // 位图属于某一渲染目标，必须每次为目标新建（跨目标复用会 D2DERR_WRONG_RESOURCE_DOMAIN）。
    ComPtr<ID2D1Bitmap> LoadOwn(ID2D1RenderTarget* rt)
    {
        ComPtr<ID2D1Bitmap> ownIcon;
        if (!wic || !rt)
            return ownIcon;
        HICON icon = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON, 64, 64, LR_DEFAULTCOLOR);
        if (!icon)
            icon = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE);
        if (!icon) {
            Log(L"card: 自带图标缺失，退回 exe 图标");
            return nullptr;
        }
        ICONINFO ii{};
        if (GetIconInfo(icon, &ii)) {
            ComPtr<IWICBitmap> wicbmp;
            if (ii.hbmColor && SUCCEEDED(wic->CreateBitmapFromHBITMAP(ii.hbmColor, nullptr, WICBitmapUseAlpha, wicbmp.GetAddressOf())) &&
                wicbmp) {
                ComPtr<IWICFormatConverter> converter;
                if (SUCCEEDED(wic->CreateFormatConverter(converter.GetAddressOf())) && converter &&
                    SUCCEEDED(converter->Initialize(wicbmp.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                                    WICBitmapPaletteTypeCustom))) {
                    const D2D1_BITMAP_PROPERTIES props =
                        D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                    rt->CreateBitmapFromWicBitmap(converter.Get(), &props, ownIcon.GetAddressOf());
                }
            }
            if (ii.hbmColor)
                DeleteObject(ii.hbmColor);
            if (ii.hbmMask)
                DeleteObject(ii.hbmMask);
        }
        DestroyIcon(icon);
        return ownIcon;
    }

    // 文件头像：用户在「会话头像」页挑的图片（微信缓存里是无扩展名的 jpg，WIC 按内容认格式）。
    // 先整块读进内存再 CreateDecoderFromMemory：CreateDecoderFromFilename 的句柄
    // 会随缓存的位图/解码器存活，之前出现过「解除绑定后 PNG 一直被占用、重新抓取写不进」。
    ComPtr<ID2D1Bitmap> LoadImageFile(const std::wstring& path, ID2D1RenderTarget* rt)
    {
        if (path.empty() || !wic || !rt)
            return nullptr;
        ComPtr<IWICBitmapDecoder> decoder;
        // buf 必须活到解码结束：InitializeFromMemory 不复制数据，提前析构 = 解码器引用已释放内存
        std::vector<BYTE> buf;
        {
            HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (f == INVALID_HANDLE_VALUE)
                return nullptr;
            LARGE_INTEGER sz{};
            GetFileSizeEx(f, &sz);
            buf.resize(size_t(sz.QuadPart));
            DWORD got = 0;
            const BOOL rd = ReadFile(f, buf.data(), DWORD(buf.size()), &got, nullptr);
            CloseHandle(f);
            if (!rd || got != buf.size() || buf.empty())
                return nullptr;
            ComPtr<IWICStream> memStream;
            if (FAILED(wic->CreateStream(memStream.GetAddressOf())) || !memStream ||
                FAILED(memStream->InitializeFromMemory(buf.data(), UINT(buf.size()))) ||
                FAILED(wic->CreateDecoderFromStream(memStream.Get(), nullptr, WICDecodeMetadataCacheOnDemand,
                                                    decoder.GetAddressOf())) ||
                !decoder)
                return nullptr;
        }
        ComPtr<IWICBitmapFrameDecode> frame;
        if (FAILED(decoder->GetFrame(0, frame.GetAddressOf())) || !frame)
            return nullptr;
        ComPtr<IWICFormatConverter> converter;
        if (FAILED(wic->CreateFormatConverter(converter.GetAddressOf())) || !converter ||
            FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                         WICBitmapPaletteTypeCustom)))
            return nullptr;
        ComPtr<ID2D1Bitmap> bmp;
        const D2D1_BITMAP_PROPERTIES props =
            D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        if (FAILED(rt->CreateBitmapFromWicBitmap(converter.Get(), &props, bmp.GetAddressOf())))
            return nullptr;
        return bmp;
    }

    // 圆角裁剪后画图：头像方图直接画是硬直角，和卡片的圆角对不上。
    void DrawRound(ID2D1RenderTarget* rt, ID2D1Bitmap* bmp, const D2D1_RECT_F& r, float radius)
    {
        if (!bmp || !rt)
            return;
        ComPtr<ID2D1Factory> factory;
        rt->GetFactory(factory.GetAddressOf());
        ComPtr<ID2D1RoundedRectangleGeometry> geo;
        ComPtr<ID2D1Layer> layer;
        // geometry 必须来自 rt 自己的工厂：GPU 路径的 DeviceContext 由 GpuRenderer 的工厂创建，
        // 用 Painter::d2d 的跨工厂 geometry 会让 PushLayer/EndDraw 报 D2DERR_RECREATE_TARGET。
        if (!factory || FAILED(factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(r, radius, radius), geo.GetAddressOf())) ||
            !geo || FAILED(rt->CreateLayer(layer.GetAddressOf())) || !layer) {
            rt->DrawBitmap(bmp, r, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            return;
        }
        const D2D1_LAYER_PARAMETERS lp =
            D2D1::LayerParameters(D2D1::InfiniteRect(), geo.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        rt->PushLayer(lp, layer.Get());
        rt->DrawBitmap(bmp, r, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        rt->PopLayer();
    }

    // 连续曲率（squircle）圆角裁剪画图：和 Mac 卡片背景同一套曲率曲线，头像观感与卡片一致。
    void DrawSmooth(ID2D1RenderTarget* rt, ID2D1Bitmap* bmp, const D2D1_RECT_F& r, float radius)
    {
        if (!bmp || !rt || !d2d)
            return;
        ComPtr<ID2D1Factory> factory;
        rt->GetFactory(factory.GetAddressOf());
        ComPtr<ID2D1Geometry> geo = MakeSmoothRectGeometry(factory.Get(), r, radius);
        ComPtr<ID2D1Layer> layer;
        if (!geo || FAILED(rt->CreateLayer(layer.GetAddressOf())) || !layer) {
            rt->DrawBitmap(bmp, r, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            return;
        }
        const D2D1_LAYER_PARAMETERS lp =
            D2D1::LayerParameters(D2D1::InfiniteRect(), geo.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        rt->PushLayer(lp, layer.Get());
        rt->DrawBitmap(bmp, r, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        rt->PopLayer();
    }

    ComPtr<ID2D1Bitmap> Load(const std::wstring& exe, ID2D1RenderTarget* rt)
    {
        if (exe.empty() || !wic || !rt)
            return nullptr;
        ComPtr<IShellItemImageFactory> factory;
        const HRESULT hr1 = SHCreateItemFromParsingName(exe.c_str(), nullptr, IID_PPV_ARGS(factory.GetAddressOf()));
        if (FAILED(hr1) || !factory)
            return nullptr;
        HBITMAP hbmp = nullptr;
        const SIZE size{32, 32};
        if (FAILED(factory->GetImage(size, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &hbmp)) || !hbmp)
            return nullptr;
        ComPtr<IWICBitmap> wicbmp;
        ComPtr<ID2D1Bitmap> bmp;
        if (SUCCEEDED(wic->CreateBitmapFromHBITMAP(hbmp, nullptr, WICBitmapUseAlpha, wicbmp.GetAddressOf())) && wicbmp) {
            // D2D 只吃预乘 BGRA：先过一道格式转换，直接喂原始位图会失败。
            ComPtr<IWICFormatConverter> converter;
            if (SUCCEEDED(wic->CreateFormatConverter(converter.GetAddressOf())) && converter &&
                SUCCEEDED(converter->Initialize(wicbmp.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                                WICBitmapPaletteTypeCustom))) {
                const D2D1_BITMAP_PROPERTIES props =
                    D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                rt->CreateBitmapFromWicBitmap(converter.Get(), &props, bmp.GetAddressOf());
            }
        }
        DeleteObject(hbmp);
        return bmp;
    }
};

struct ToastHost::Item {
    Notice n;
    HWND hwnd = nullptr;
    Canvas canvas;
    float x = 0, y = 0, yTarget = 0;
    float alpha = 0, alphaTarget = 1;
    float content = 1, contentTarget = 1; // 堆叠翻页：最前卡画正文，后面卡只露玻璃边
    int remainingMs = 6000;
    bool hover = false, closeHover = false, muteHover = false, avatarHover = false, dying = false, placed = false, needPaint = true, iconTried = false;
    bool demoHold = false;    // 演示卡（堆叠翻页）：不自动消失，便于慢慢翻
    bool drag = false;        // 测试卡（效果测试）：开了「自定义位置」才能按住左键拖动
    bool dragging = false;    // 拖动进行中
    bool dragMoved = false;   // 这次按住已经真的移动过（超过阈值，松手算拖动不算点击）
    POINT dragStartCursor{};  // 按下时光标位置
    float dragStartX = 0, dragStartY = 0; // 按下时卡片位置
    bool blurTried = false;            // 毛玻璃背景只在第一帧截一次（之后窗口已经盖住桌面）
    ComPtr<ID2D1Bitmap> bgBlur;        // 圆角遮罩好的模糊背景
    float cornerY = 0; // Mac 卡：标题行墨迹的光学中心（页面坐标），HotZones 把 ×/不再提醒 热区垂直对齐到这一行
    int pageW = 0, pageH = 0, cardW = 0, cardH = 0;
    float s = 1;
    bool dark = true;
    ComPtr<ID2D1Bitmap> icon;
};

ToastHost& ToastHost::Get()
{
    static ToastHost host;
    return host;
}

bool ToastHost::Create(HINSTANCE instance)
{
    instance_ = instance;
    painter_ = std::make_unique<Painter>();
    if (!painter_->Init())
        return false;
    GpuRenderer::Get().Init(); // 失败会自动回退 CPU 路径
    scale_ = float(GetDpi()) / 96.0f;
    ApplyTheme();

    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = 0;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kCardClass;
    if (!RegisterClassExW(&wc))
        return false;

    WNDCLASSEXW ec{sizeof(ec)};
    ec.lpfnWndProc = EngineProc;
    ec.hInstance = instance;
    ec.lpszClassName = kEngineClass;
    if (!RegisterClassExW(&ec))
        return false;

    // 注意：这里不能再用 HWND_MESSAGE。消息窗口不是桌面上的顶层窗口，既不能成为前台窗口，
    // 也不能作为 TrackPopupMenu 的宿主 —— 托盘右键会完全没反应。改成一个隐藏的 1×1 工具窗口。
    engine_ = CreateWindowExW(WS_EX_TOOLWINDOW, kEngineClass, L"WeChatNotify", WS_POPUP, -32000, -32000, 1, 1, nullptr,
                              nullptr, instance, nullptr);
    if (!engine_)
        return false;
    // 必须真的"可见"（虽然只有 1×1 且在屏幕外）：explorer 的托盘只给可见窗口投递点击消息，
    // 隐藏窗口的图标点下去毫无反应。
    ShowWindow(engine_, SW_SHOWNOACTIVATE);
    SetTimer(engine_, 1, 15, nullptr);
    // 滚轮走 Raw Input：卡片是 WS_EX_NOACTIVATE，普通 WM_MOUSEWHEEL 只发给焦点窗口，收不到。
    // RIDEV_INPUTSINK 让未获焦时也能收到；EngineProc 里只把落在卡片窗口上的滚轮转给堆叠。
    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 1; // Generic Desktop Controls
    rid.usUsage = 2;     // Mouse
    rid.dwFlags = RIDEV_INPUTSINK;
    rid.hwndTarget = engine_;
    if (!RegisterRawInputDevices(&rid, 1, sizeof(rid)))
        Log(L"card: RegisterRawInputDevices 失败 %u（堆叠翻页滚轮不可用）", GetLastError());
    return true;
}

void ToastHost::ApplyTheme()
{
    const bool dark = options_.theme == 2 ? true : options_.theme == 1 ? false : SystemUsesDark();
    if (dark == dark_)
        return;
    dark_ = dark;
    for (auto& item : items_) {
        item->dark = dark;
        item->needPaint = true;
    }
}

void ToastHost::SetOptions(const CardOptions& options)
{
    options_ = options;
    // GPU 实时渲染开关：开 = GPU z-order 实时模糊（可截图），关 = CPU 静态快照。
    // GPU/CPU 两条路径的窗口样式互斥（NOREDIRECTIONBITMAP vs LAYERED），切换时必须重建
    // 已存在的卡片窗口。先在 GpuRenderer 上切禁用开关，再逐张重建。
    GpuRenderer::Get().SetDisabled(!options_.gpuRealtime);
    GpuRenderer::Get().SetRefreshInterval(DWORD(std::clamp(options_.renderIntervalMs, 20, 200)));
    for (auto& item : items_)
        RebuildForRenderPath(*item);
    ApplyTheme();
    scale_ = float(GetDpi()) / 96.0f;
    Relayout();
}

// 按当前渲染路径重建卡片窗口：GPU 路径用 NOREDIRECTIONBITMAP + DComp，
// CPU 路径用 LAYERED + UpdateLayeredWindow；样式互斥，不能原地改。
void ToastHost::RebuildForRenderPath(Item& item)
{
    if (!item.hwnd)
        return;
    const bool gpu = GpuRenderer::Get().Available();
    const DWORD exStyle = gpu
        ? (WS_EX_NOREDIRECTIONBITMAP | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST)
        : (WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST);
    const DWORD cur = GetWindowLongPtrW(item.hwnd, GWL_EXSTYLE);
    if ((cur & (WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED)) == (exStyle & (WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED)))
        return; // 目标路径没变，不动（SetOptions 每次配置变更都调，别浪费重建）

    item.canvas.Release();
    item.bgBlur.Reset();
    item.blurTried = false;
    SetWindowLongPtrW(item.hwnd, GWLP_USERDATA, 0);
    DestroyWindow(item.hwnd);
    item.hwnd = nullptr;

    item.hwnd = CreateWindowExW(exStyle, kCardClass, L"", WS_POPUP, 0, 0,
                                item.pageW, item.pageH, nullptr, nullptr, instance_, nullptr);
    if (!item.hwnd)
        return;
    if (gpu)
        ShowWindow(item.hwnd, SW_SHOWNOACTIVATE);
    // z-order 合成只采其他进程窗口，卡片自身不进背景，无需 WDA 防自拍，恒定可截图。
    SetWindowDisplayAffinity(item.hwnd, WDA_NONE);
    SetWindowLongPtrW(item.hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&item));
    item.needPaint = true;
    // CPU 路径的毛玻璃来自桌面快照，切过来时必须重新抓一张（旧快照可能是 GPU 路径下没抓的）
    if (!gpu)
        deskValid_ = false;
}

void ToastHost::SetAvatars(std::vector<std::pair<std::wstring, std::wstring>> table)
{
    avatars_ = std::move(table);
    // 正在显示的卡片也换成新头像：清掉图标缓存，下一帧重画
    for (auto& item : items_) {
        item->icon = nullptr;
        item->iconTried = false;
        item->avatarHover = false;
        item->needPaint = true;
    }
}

std::wstring ToastHost::AvatarFor(const std::wstring& chat) const
{
    for (const auto& [name, path] : avatars_)
        if (_wcsicmp(name.c_str(), chat.c_str()) == 0)
            return path;
    return {};
}

bool ToastHost::ShouldShowAvatarButton(const Item& item) const
{
    // 有来源图片或已绑定会话头像时卡片已经显示图片，不再给抓取按钮。
    // 只看当前生效的 avatars_：notifyAvatar 关掉时表里为空，按钮仍可用。
    return options_.avatarBtn && !item.n.chat.empty() && item.n.sourceImage.empty() &&
           AvatarFor(item.n.chat).empty();
}

bool ToastHost::WorkArea(RECT& out) const
{
    MONITORINFO mi{sizeof(mi)};
    HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (!GetMonitorInfoW(mon, &mi))
        return false;
    out = mi.rcWork;
    return true;
}

// 截一张整个虚拟桌面的快照。只在屏幕上没有卡片时调用：那一刻截到的才是真实桌面，
// 不会把上一张卡片（新卡正好落在旧卡的位置）或者正在画的这张自己拍进去。
bool ToastHost::GrabDesktop()
{
    deskValid_ = false;
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 0 || vh <= 0)
        return false;
    HDC screen = GetDC(nullptr);
    if (!screen)
        return false;
    HDC mem = CreateCompatibleDC(screen);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = vw;
    bi.bmiHeader.biHeight = -vh; // 负数 = 自上而下
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib = mem ? CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    if (dib && bits) {
        HGDIOBJ old = SelectObject(mem, dib);
        BitBlt(mem, 0, 0, vw, vh, screen, vx, vy, SRCCOPY);
        SelectObject(mem, old);
        desk_.assign(static_cast<unsigned char*>(bits),
                     static_cast<unsigned char*>(bits) + size_t(vw) * size_t(vh) * 4);
        deskX_ = vx;
        deskY_ = vy;
        deskW_ = vw;
        deskH_ = vh;
        deskValid_ = true;
    }
    if (dib)
        DeleteObject(dib);
    if (mem)
        DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    return deskValid_;
}

void ToastHost::Show(Notice notice)
{
    if (!painter_)
        return;
    // 全屏游戏、演示模式、专注助手：跟 Windows 一样不打扰。
    QUERY_USER_NOTIFICATION_STATE state = QUNS_ACCEPTS_NOTIFICATIONS;
    if (SUCCEEDED(SHQueryUserNotificationState(&state)) &&
        (state == QUNS_RUNNING_D3D_FULL_SCREEN || state == QUNS_PRESENTATION_MODE || state == QUNS_NOT_PRESENT || state == QUNS_QUIET_TIME)) {
        Log(L"card: 系统状态 %d 不弹卡片", int(state));
        return;
    }
    auto item = std::make_unique<Item>();
    item->n = std::move(notice);
    item->s = scale_;
    item->dark = dark_;
    const bool mac = options_.style == 1;
    // 宽高来自样式页「卡片外观」的宽度/高度滑块（各外观一套值）；没设置时回退到内置尺寸
    const int defW = mac ? kWm : kW;
    const int defH = mac ? kHm : kH;
    const int minH = mac ? kMinCardHeightMac : kMinCardHeightCard;
    const int maxH = mac ? kMaxCardHeightMac : kMaxCardHeight;
    const int wantW = std::clamp(options_.width > 0 ? options_.width : defW, kMinCardWidth, kMaxCardWidth);
    const int wantH = std::clamp(options_.height > 0 ? options_.height : defH, minH, maxH);
    item->cardW = int(std::lround(wantW * scale_));
    item->cardH = int(std::lround(wantH * scale_));
    const int margin = int(std::lround((mac ? kShadowMac : kShadow) * scale_));
    item->pageW = item->cardW + margin * 2;
    item->pageH = item->cardH + margin * 2;
    item->remainingMs = std::max(1000, options_.timeoutSec * 1000);
    item->drag = notice.drag;
    item->demoHold = notice.demoHold;

    if (!painter_->EnsureFormats(scale_))
        return;
    item->icon = nullptr; // 图标按需从 exe 提取（见 Paint）

    // GPU 路径：DComp 交换链上屏，窗口用 NOREDIRECTIONBITMAP（无 GDI 重定向位图，零 CPU 拷贝）；
    // CPU 路径：保持 WS_EX_LAYERED + UpdateLayeredWindow。
    const bool gpu = GpuRenderer::Get().Available();
    const DWORD exStyle = gpu
        ? (WS_EX_NOREDIRECTIONBITMAP | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST)
        : (WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST);
    item->hwnd = CreateWindowExW(exStyle, kCardClass, L"", WS_POPUP, 0, 0,
                                 item->pageW, item->pageH, nullptr, nullptr, instance_, nullptr);
    if (!item->hwnd)
        return;
    // DComp target 必须绑定到已显示的窗口：CreateSurface(CreateTargetForHwnd) 在首次 Paint 里调用，
    // 若那时窗口还没 ShowWindow，visual 不会渲染（bind 到不可见 HWND），之后 Show 也不刷新。
    if (gpu)
        ShowWindow(item->hwnd, SW_SHOWNOACTIVATE);
    // z-order 模糊背景由其他进程的可见窗口按 z-order 合成，卡片自身不进背景，
    // 因此无需 WDA_EXCLUDEFROMCAPTURE，恒定 WDA_NONE（实时模糊 + 可截图两全）。
    SetWindowDisplayAffinity(item->hwnd, WDA_NONE);
    SetWindowLongPtrW(item->hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(item.get()));

    // 「模糊」要的是卡片背后的真实桌面：屏幕上没有卡片时才截，截一次给这一批卡片共用。
    // 之前是在 Paint 里现截，那时前一张卡片已经在同一位置显示，拍到的就是它自己。
    // 「随背景」（theme==3）判断文字黑白也要这份快照：卡片半透明时桌面会透出来。
    if (!gpu && (options_.blur > 0 || options_.theme == 3) && !deskValid_) {
        bool anyVisible = false;
        for (auto& it : items_)
            if (!it->dying)
                anyVisible = true;
        if (!anyVisible)
            GrabDesktop();
    }

    items_.push_back(std::move(item));

    // 超过上限：最早的一张先走。
    int active = 0;
    for (auto& it : items_)
        if (!it->dying)
            ++active;
    for (auto& it : items_)
        if (active > std::max(1, options_.maxCards) && !it->dying) {
            Dismiss(*it);
            --active;
        }

    Relayout();
    Tick();
}

void ToastHost::Dismiss(Item& item)
{
    if (item.dying)
        return;
    item.dying = true;
    item.alphaTarget = 0.0f;
    item.yTarget = item.y - 10 * item.s;
    Relayout();
}

void ToastHost::DestroyItem(Item& item)
{
    if (item.hwnd) {
        SetWindowLongPtrW(item.hwnd, GWLP_USERDATA, 0);
        DestroyWindow(item.hwnd);
        item.hwnd = nullptr;
    }
}

// 右上角两个按钮的命中矩形（像素，相对分层窗口左上角）。绘制和鼠标处理共用一套坐标。
void ToastHost::HotZones(const Item& item, RECT& close, RECT& mute, RECT& avatar) const
{
    const float s = item.s;
    // Mac 卡片投影边距是 kShadowMac(6)，普通卡片是 kShadow(16)；用错会把 ×/不再提醒 整体推偏。
    const float shadow = (options_.style == 1 ? kShadowMac : kShadow) * s;
    const float pad = kPad * s;
    const float right = shadow + float(item.cardW) - pad;
    if (options_.style == 1 && item.cornerY > 0) {
        // Mac 卡：× 热区垂直居中对齐标题行（item.cornerY 由 PaintMac 按标题墨迹光学中心写入），
        // 不再写死在卡片顶部，否则卡片一改高就与时间/不再提醒错位。
        const float half = 12 * s;
        close = RECT{LONG(std::lround(right - 24 * s)), LONG(std::lround(item.cornerY - half)),
                     LONG(std::lround(right)), LONG(std::lround(item.cornerY + half))};
    } else {
        close = RECT{LONG(std::lround(right - 24 * s)), LONG(std::lround(shadow + pad - 6 * s)), LONG(std::lround(right)),
                     LONG(std::lround(shadow + pad + 18 * s))};
    }
    // “不再提醒”贴着关闭按钮左边，留 10px 缝；「获取头像」再贴着「不再提醒」左边。
    // 已有头像（或来源图片）时 ShouldShowAvatarButton 为假，avatar 热区置空。
    const float gap = 10 * s, pill = 60 * s;
    mute = RECT{LONG(std::lround(close.left - gap - pill)), close.top, LONG(std::lround(close.left - gap)), close.bottom};
    if (ShouldShowAvatarButton(item)) {
        avatar = RECT{LONG(std::lround(mute.left - gap - pill)), mute.top,
                      LONG(std::lround(mute.left - gap)), mute.bottom};
    } else {
        avatar = RECT{}; // 关掉开关 / 测试卡没会话名：热区置空，不会误命中 (0,0)
    }
}

void ToastHost::MoveTestCardBy(int dx, int dy)
{
    if (!options_.customPos)
        return;
    Item* target = nullptr;
    for (auto& it : items_)
        if (it->drag && !it->dying && !it->dragging)
            target = it.get();
    if (!target)
        return;

    RECT mw{};
    HMONITOR mon = MonitorFromWindow(target->hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(mi)};
    if (mon && GetMonitorInfoW(mon, &mi))
        mw = mi.rcWork;
    if (!mw.right && !mw.bottom)
        WorkArea(mw);
    const int pad = int(std::lround(4 * target->s));
    float nx = std::clamp(target->x + float(dx), float(mw.left + pad),
                          float(std::max(mw.left + pad, mw.right - target->cardW - pad)));
    float ny = std::clamp(target->y + float(dy), float(mw.top + pad),
                          float(std::max(mw.top + pad, mw.bottom - target->cardH - pad)));
    target->x = nx;
    target->y = ny;
    target->yTarget = ny;
    target->blurTried = false; // 背景变了：下一帧重新取模糊快照
    target->needPaint = true;
    const float shadow = float(int(std::lround((options_.style == 1 ? kShadowMac : kShadow) * target->s)));
    SetWindowPos(target->hwnd, nullptr, int(std::lround(nx - shadow)), int(std::lround(ny - shadow)), 0, 0,
                 SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOSIZE | SWP_NOREDRAW);

    const int fx = int(std::lround(nx)), fy = int(std::lround(ny));
    Log(L"card: 方向键微调 → (%d,%d) 位移 (%d,%d)", fx, fy, dx, dy);
    // 只更新锚点给下一张新卡用，不 Relayout：否则会把屏幕上正在显示的正常消息卡
    // 也按新锚点重排（表现为按方向键时正常卡突然往上跳）。
    options_.customX = fx;
    options_.customY = fy;
    if (posHandler_)
        posHandler_(fx, fy); // 只写配置；不会再触发全局重排
    Tick();
}

void ToastHost::DismissAll()
{
    for (auto& item : items_)
        Dismiss(*item);
}

bool ToastHost::IsCardWindow(HWND h) const
{
    for (const auto& it : items_)
        if (it->hwnd && it->hwnd == h)
            return true;
    return false;
}

void ToastHost::PushStack(int wheelDelta)
{
    // 「任意位置」+ 堆叠翻页可共存：自定义位置也允许滚轮翻牌。
    if (!options_.stackPaging)
        return;
    // 只数活卡：翻页索引 = 从最新(0)到最旧(n-1)，与 Relayout 的 i 相反。
    size_t n = 0;
    for (const auto& it : items_)
        if (!it->dying)
            ++n;
    if (n < 2 || wheelDelta == 0)
        return;
    const float last = float(n - 1);

    // 整格滚轮（>= WHEEL_DELTA）：250ms 节流，防光标停在卡上时别处滚动被
    // RIDEV_INPUTSINK 全局捕获后连续误翻。去掉了「首次激活」门槛——第一下即翻。
    if (std::abs(wheelDelta) >= WHEEL_DELTA) {
        const ULONGLONG now = GetTickCount64();
        if (stackLastPush_ && now - stackLastPush_ < kStPushThrottleMs)
            return;
        stackLastPush_ = now;
    }

    if (std::abs(wheelDelta) < WHEEL_DELTA) {
        float step = -float(wheelDelta) / WHEEL_DELTA;
        if (stackPos_ + step < 0 || stackPos_ + step > last)
            step *= 0.35f;
        stackPos_ = std::clamp(stackPos_ + step, -0.3f, last + 0.3f);
        stackVel_ = 0;
        stackGoal_ = -1;
        stackMoving_ = true;
        stackFollow_ = GetTickCount64();
        Relayout();
        return;
    }
    stackFollow_ = 0;
    if (!stackMoving_ || stackGoal_ >= 0)
        stackFrom_ = int(std::lround(std::clamp(stackPos_, 0.f, last)));
    float push = -float(wheelDelta) / WHEEL_DELTA * kStPush;
    if ((push < 0 && stackPos_ <= 0.01f) || (push > 0 && stackPos_ >= last - 0.01f))
        push *= 0.35f;
    if ((push > 0) != (stackVel_ > 0))
        stackVel_ = 0;
    stackVel_ += push;
    stackGoal_ = -1;
    stackMoving_ = true;
    Relayout();
}

bool ToastHost::StepStack(float dtMs)
{
    if (!stackMoving_)
        return false;
    size_t n = 0;
    for (const auto& it : items_)
        if (!it->dying)
            ++n;
    const float last = float(n ? n - 1 : 0);
    const float t = std::clamp(dtMs, 0.f, 50.f) / 1000.f;
    if (stackFollow_) {
        if (GetTickCount64() - stackFollow_ < kStFollowMs)
            return true;
        stackFollow_ = 0;
        stackGoal_ = std::clamp(std::round(stackPos_), 0.f, last);
    }
    const bool out = stackPos_ < 0 || stackPos_ > last;
    if (stackGoal_ < 0 && !out && std::fabs(stackVel_) > kStCoast) {
        stackVel_ *= std::exp(-kStFriction * t);
        stackPos_ += stackVel_ * t;
        return true;
    }
    if (stackGoal_ < 0) {
        float goal = std::round(stackPos_ + stackVel_ / kStFriction);
        if (int(goal) == stackFrom_ && std::fabs(stackVel_) > 0.01f)
            goal += stackVel_ > 0 ? 1.f : -1.f;
        stackGoal_ = std::clamp(goal, 0.f, last);
        if ((stackGoal_ == 0 && stackVel_ < 0) || (stackGoal_ == last && stackVel_ > 0))
            stackVel_ = std::clamp(stackVel_, -kStOverrun, kStOverrun);
    }
    stackGoal_ = std::min(stackGoal_, last);
    const float k = kStSpring, d = 2 * std::sqrt(kStSpring);
    const int steps = std::max(1, int(std::ceil(t / 0.004f)));
    const float h = t / float(steps);
    for (int i = 0; i < steps; ++i) {
        stackVel_ += (k * (stackGoal_ - stackPos_) - d * stackVel_) * h;
        stackPos_ += stackVel_ * h;
    }
    if (std::fabs(stackGoal_ - stackPos_) < 0.002f && std::fabs(stackVel_) < 0.02f) {
        const int front = int(std::lround(stackGoal_));
        stackPos_ = stackGoal_;
        stackVel_ = 0;
        stackMoving_ = false;
        stackGoal_ = -1;
        Log(L"card: 堆叠翻页停在第 %d 张（共 %zu）", front + 1, n);
        return false;
    }
    return true;
}

void ToastHost::Relayout()
{
    RECT work{};
    if (!WorkArea(work))
        return;
    const int margin = int(std::lround(kMargin * scale_));
    const int gap = int(std::lround((options_.style == 1 ? kGapMac : kGap) * scale_));

    const bool left = options_.corner == 0 || options_.corner == 3;
    const bool centerX = options_.corner == 4 || options_.corner == 5; // 中上/中下：水平居中

    // 堆叠翻页：所有活卡共用一个锚点，按 stackPos 决定谁在最前、谁露边、谁抬升淡出。
    // 「任意位置」+ 堆叠翻页共存：锚点改用拖定的 customX/customY，露边方向按锚点在上/下半屏定。
    size_t liveCount = 0;
    for (const auto& it : items_)
        if (!it->dying)
            ++liveCount;
    const bool stacked = options_.stackPaging && liveCount >= 2;
    if (stacked) {
        size_t live = liveCount;
            const bool stackCustom = options_.customPos && (options_.customX != 0 || options_.customY != 0);
            const bool stackDown = stackCustom && options_.customY < (work.top + work.bottom) / 2;
            const bool top = stackCustom ? !stackDown
                                         : (options_.corner == 0 || options_.corner == 2 || options_.corner == 4);
            const float peek = kStPeek * scale_, lift = kStLift * scale_;
            const float last = float(live - 1);
            stackPos_ = std::clamp(stackPos_, 0.f, last);
            stackFront_ = int(std::lround(stackPos_));
            // items_ 从最旧到最新；翻页下标 0 = 最新，所以 rank = live-1-活卡序号。
            size_t rank = 0;
            for (int i = int(items_.size()) - 1; i >= 0; --i) {
                Item& item = *items_[i];
                if (item.dying)
                    continue;
                const float rel = float(rank) - stackPos_;
                const int cardW = item.cardW, cardH = item.cardH;
                const float x = stackCustom ? float(options_.customX)
                                            : float(centerX ? work.left + (work.right - work.left - cardW) / 2
                                                            : (left ? work.left + margin : work.right - margin - cardW));
                float dy = 0, a = 1, c = 1;
                if (rel >= 0) {
                    const float k = std::min(rel, 2.f);
                    dy = (top ? 1.f : -1.f) * peek * k;
                    a = std::clamp(3.f - rel, 0.f, 1.f);
                    // 翻入卡文字：原来 ×1.6 太陡，翻页中途 rel≈0.5 时 c 只剩 0.36，
                    // 和翻走卡（那时 c≈0）叠一起就是「文字闪一下全没了」。改成 ×1.0，
                    // rel=0→c=1、rel=1→c=0 两端不变，中段更亮。
                    const float v = std::clamp(1.f - rel, 0.f, 1.f);
                    c = 1.f - (1.f - v) * (1.f - v); // EaseOut：只有最前卡画正文
                } else {
                    const float u = std::min(-rel, 1.f);
                    dy = (top ? 1.f : -1.f) * (2.f * peek + lift) * u;
                    a = (1.f - u) * (1.f - u);
                    // 翻走卡文字：原来 ×2 让 rel=-0.5 时 c 直接归零，改成 ×1 慢一半淡出，
                    // 与翻入卡错开，避免两张卡文字同时消失看着像闪。
                    const float v = u;
                    c = 1.f - (1.f - (1.f - v) * (1.f - v));
                }
                const float baseY = stackCustom ? float(options_.customY)
                                                : float(top ? work.top + margin : work.bottom - margin - cardH);
                const float goal = baseY + dy;
                if (std::fabs(item.yTarget - goal) > 0.6f)
                    item.blurTried = false;
                item.x = x;
                item.yTarget = goal;
                item.alphaTarget = a;
                item.contentTarget = c;
                if (!item.placed) {
                    item.y = item.yTarget + (top ? -12.f : 12.f) * scale_;
                    item.placed = true;
                }
                ++rank;
            }
        } else {
            stackPos_ = stackVel_ = 0;
            stackGoal_ = -1;
            stackMoving_ = false;
            stackFront_ = 0;
            stackLastPush_ = 0;
        }

    // 自定义位置（custom_pos）：最新卡顶边贴用户拖测试卡设定的 customX/customY。
    // 锚点在工作区下半 → 从下往上弹入、旧卡往上叠；在上半 → 从上往下弹入、旧卡往下叠
    // （用户 2026-12-06 要求，弹入与堆叠方向一起翻）。
    // 没拖过（customX/customY 全 0）时先按 corner 锚点走，拖完才有自己的位置。
    const bool custom = options_.customPos && (options_.customX != 0 || options_.customY != 0);
    const bool customDown = custom && options_.customY < (work.top + work.bottom) / 2;
    const bool top = custom || options_.corner == 0 || options_.corner == 2 || options_.corner == 4;
    // 最新的卡片贴屏幕边（或自定义锚点），旧卡片依次向外叠；每张用自己的尺寸（Win11 / Mac 可同屏共存）。
    // 堆叠模式下位置/透明度已在上面按 stackPos 算好，不能再走这里的普通逐张排列。
    int y = custom ? options_.customY : (top ? work.top + margin : work.bottom - margin);
    for (int i = stacked ? -1 : int(items_.size()) - 1; i >= 0; --i) {
        Item& item = *items_[i];
        if (item.dying)
            continue;
        const int cardW = item.cardW, cardH = item.cardH;
        const int x = custom ? options_.customX
                             : (centerX ? work.left + (work.right - work.left - cardW) / 2
                                        : (left ? work.left + margin : work.right - margin - cardW));
        if (!custom && !top)
            y -= cardH;
        item.x = float(x);
        // 位置变了（新卡把这张顶下去）：模糊底图要按新位置重算。旧位图先留着，
        // 等滑到位再替换，避免滑动过程中背景闪空。
        if (item.yTarget != float(y)) {
            item.yTarget = float(y);
            item.blurTried = false;
        }
        if (!item.placed) {
            // 新卡片从展开方向的反侧 12px 滑入：上半屏自定义/顶部角落从上方，其余从下方。
            const bool fromAbove = (top && !custom) || customDown;
            item.y = item.yTarget + (fromAbove ? -12.0f : 12.0f) * scale_;
            item.placed = true;
        }
        if (custom) {
            if (customDown)
                y += cardH + gap; // 旧卡往锚点下方叠
            else
                y -= cardH + gap; // 旧卡往锚点上方叠
        } else
            y += top ? cardH + gap : -gap;
    }
}

void ToastHost::Tick()
{
    if (!painter_)
        return;

    // GPU 后台自愈：捕获会话中断或设备丢失时会暂时回退 CPU。
    // 每 5s 重探一次，成功则把已显示的卡片窗口从 CPU 的 LAYERED
    // 重建回 GPU 的 NOREDIRECTIONBITMAP，毛玻璃恢复实时。
    // 用户主动关掉「GPU 实时渲染」时跳过，避免违背开关意图。
    bool gpuRecovered = false;
    if (!GpuRenderer::Get().Available() && options_.gpuRealtime) {
        const ULONGLONG now = GetTickCount64();
        if (!lastGpuRetryMs_)
            lastGpuRetryMs_ = now;
        else if (now - lastGpuRetryMs_ >= kGpuRetryIntervalMs) {
            lastGpuRetryMs_ = now;
            if (GpuRenderer::Get().TryRecover()) {
                Log(L"gpu: 后台自愈成功，重建卡片窗口回 GPU 路径");
                gpuRecovered = true;
            }
        }
    }
    // 窗口样式须始终与当前渲染路径一致：GPU 异常降级/恢复都会翻转 ok_，
    // 此时 LAYERED 与 NOREDIRECTIONBITMAP 互斥，必须重建窗口（样式没变则内部直接返回）。
    for (auto& item : items_) {
        RebuildForRenderPath(*item);
        if (gpuRecovered)
            item->needPaint = true;
    }

    // GPU 实时毛玻璃：仅在有卡片且开了模糊时抽 DDA 帧（桌面静止时 DDA 不吐帧，开销近 0）。
    // 拿到新帧要强制重绘：否则卡片静止后 Paint 不再调用，模糊背景会冻结在最后一帧。
    bool gpuFrameNew = false;
    if (GpuRenderer::Get().Available() && options_.blur > 0 && !items_.empty())
        gpuFrameNew = GpuRenderer::Get().RefreshFrame();

    static int themeCheck = 0;
    if (++themeCheck > 60) {
        themeCheck = 0;
        ApplyTheme();
    }

    // 堆叠翻页：先推进物理，再按新 stackPos 重排位置/透明度；翻页期间不自动消失。
    // 「任意位置」+ 堆叠翻页共存：自定义位置下也要推进弹簧物理。
    if (options_.stackPaging) {
        size_t live = 0;
        for (const auto& it : items_)
            if (!it->dying)
                ++live;
        if (live >= 2) {
            if (StepStack(15.f))
                Relayout();
            // Z 序：最前卡在上。rank 0=最新；items_ 从旧到新，先反序取出活卡。
            std::vector<Item*> byRank;
            for (int i = int(items_.size()) - 1; i >= 0; --i)
                if (!items_[i]->dying)
                    byRank.push_back(items_[i].get());
            std::vector<int> order;
            for (size_t k = 0; k < byRank.size(); ++k)
                order.push_back(int(k));
            // Z 序基准：翻页期间锁定到目标卡，避免 stackPos_ 穿过半整数时
            // stable_sort 前后关系翻转（表现为后续卡翻页时「跳动/闪层」）。
            // 静止时用当前 stackPos_（即 stackGoal_ 落点），两者一致。
            const float zFront = (stackGoal_ >= 0.f) ? stackGoal_ : stackPos_;
            // 远的先插入（HWND_TOP），近的后插入 → 目标卡最终在最上。
            std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
                return std::fabs(float(a) - zFront) > std::fabs(float(b) - zFront);
            });
            std::vector<HWND> wantZ;
            wantZ.reserve(order.size());
            for (int rank : order)
                if (byRank[rank]->hwnd)
                    wantZ.push_back(byRank[rank]->hwnd);
            // 仅当顺序真正变化时重排。原来每帧无条件 SetWindowPos(HWND_TOP)
            // 会把所有卡反复提到顶，导致 Z 序每帧抖动（后续卡位置看着在跳）。
            if (wantZ != lastZOrder_) {
                for (HWND h : wantZ)
                    SetWindowPos(h, HWND_TOP, 0, 0, 0, 0,
                                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
                lastZOrder_ = wantZ;
            }
        }
    }

    // 堆叠翻页：所有卡叠在同一锚点，鼠标只能命中 Z 序最前那张，其余卡 hover 永远为 false。
    // 只要整摞里有任一活卡被 hover，就暂停整摞倒计时，否则停在卡片上翻页时其余卡仍会逐张超时消失。
    bool stackHover = false;
    if (options_.stackPaging) {
        for (const auto& it : items_)
            if (!it->dying && it->hover) {
                stackHover = true;
                break;
            }
    }

    for (size_t i = 0; i < items_.size();) {
        Item& item = *items_[i];
        bool moved = false;

        const float dy = item.yTarget - item.y;
        if (std::fabs(dy) > 0.25f) {
            item.y += dy * 0.35f;
            moved = true;
        } else if (item.y != item.yTarget) {
            item.y = item.yTarget;
            moved = true;
        }
        const float da = item.alphaTarget - item.alpha;
        if (std::fabs(da) > 0.004f) {
            item.alpha += da * 0.30f;
            moved = true;
        } else if (item.alpha != item.alphaTarget) {
            item.alpha = item.alphaTarget;
            moved = true;
        }
        const float dc = item.contentTarget - item.content;
        if (std::fabs(dc) > 0.01f) {
            item.content += dc * 0.25f;
            moved = true;
        } else if (item.content != item.contentTarget) {
            item.content = item.contentTarget;
            moved = true;
        }

        if (item.dying && item.alpha <= 0.02f) {
            DestroyItem(item);
            items_.erase(items_.begin() + ptrdiff_t(i));
            continue;
        }

        if (moved || item.needPaint || (gpuFrameNew && item.canvas.useGpu)) {
            item.needPaint = false;
            Paint(item);
        }

        // 「自定义位置」测试卡不自动消失：点击开关就弹出来，用户要慢慢拖/按方向键微调，
        // 超时会自动跑掉就没法定位了；关掉自定义模式后恢复普通超时。
        const bool positioning = item.demoHold || (item.drag && options_.customPos);
        if (!paused_ && !item.dying && !item.hover && !stackHover && !positioning) {
            item.remainingMs -= 15;
            if (item.remainingMs <= 0)
                Dismiss(item);
        }
        ++i;
    }

    // 卡片全清空后把桌面快照作废：下一张卡片进来时屏幕是干净的，那时再截才准
    if (items_.empty())
        deskValid_ = false;
}

void ToastHost::Paint(Item& item)
{
    Painter& p = *painter_;
    if (!p.EnsureFormats(scale_) || !p.d2d)
        return;
    if (!item.canvas.Ensure(p.d2d.Get(), item.pageW, item.pageH, item.hwnd))
        return;

    // GPU 路径：DeviceContext 的 target 是这张卡的 swap chain back buffer。
    if (item.canvas.useGpu && !GpuRenderer::Get().RebindBack(item.canvas.gpu))
        return;
    ID2D1RenderTarget* rt = item.canvas.RT();
    const float s = scale_;
    if (options_.style == 1) {
        PaintMac(item);
        return;
    }
    const float shadow = float(int(std::lround(kShadow * s)));
    const float cardW = float(item.cardW);
    const float cardH = float(item.cardH);
    const D2D1_RECT_F card = D2D1::RectF(shadow, shadow, shadow + cardW, shadow + cardH);
    // 圆角与不透明度来自「样式 → 卡片外观」两个滑块；半径超过卡高一半时按半高算（全角胶囊）
    const float radius =
        std::min(std::clamp(float(options_.radius), 0.0f, 60.0f) * s, std::min(cardW, cardH) / 2.0f);
    const float alpha = std::clamp(options_.opacity, 0, 100) / 100.0f;
    const float pad = kPad * s;

    rt->BeginDraw();
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    ComPtr<ID2D1SolidColorBrush> brush;
    rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0), brush.GetAddressOf());
    if (options_.blur > 0) {
        const float sigma = float(options_.blur) * s;
        const int sx = int(std::lround(item.x)) - int(shadow);
        const int sy = int(std::lround(item.y)) - int(shadow);
        if (item.canvas.useGpu) {
            // GPU 实时路径：每帧从 DDA 帧裁卡片背后那块做 GaussianBlur（背景跟着桌面动）。
            GpuRenderer::Get().DrawBlurredBackdrop(sx, sy, item.pageW, item.pageH, sigma, radius, card);
        } else if (!item.blurTried && std::fabs(item.y - item.yTarget) < 0.6f) {
            // CPU 兜底：桌面快照一次性三趟方框模糊，必须等卡片滑到最终位置再截。
            item.blurTried = true;
            item.bgBlur = CaptureBackdrop(rt, DeskShot{desk_.data(), deskX_, deskY_, deskW_, deskH_, desk_.size()},
                                          sx, int(std::lround(item.yTarget)) - int(shadow),
                                          item.pageW, item.pageH, int(std::lround(sigma)), card, radius);
        }
    }
    if (item.bgBlur)
        rt->DrawBitmap(item.bgBlur.Get(), D2D1::RectF(0, 0, float(item.pageW), float(item.pageH)), 1.0f,
                       D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    DrawCardBackground(rt, card, radius, item.dark, s, alpha, false, ShadowBoost(options_.shadow));

    // 「随背景」：文字颜色按通知的实际背景来定（亮底黑字、暗底白字），其余模式跟卡片主题一致
    const bool inkDark =
        options_.theme == 3
            ? AdaptiveInkDark(desk_, deskX_, deskY_, deskW_, deskH_, int(std::lround(item.x)),
                              int(std::lround(item.y)), item.cardW, item.cardH, item.dark, options_.opacity)
            : !item.dark;
    D2D1_COLOR_F textColor =
        inkDark ? D2D1::ColorF(0x1A / 255.0f, 0x1A / 255.0f, 0x1A / 255.0f, 1.0f)
                : D2D1::ColorF(0xF4 / 255.0f, 0xF4 / 255.0f, 0xF4 / 255.0f, 1.0f);
    D2D1_COLOR_F subColor = inkDark ? D2D1::ColorF(0, 0, 0, 0.58f) : D2D1::ColorF(1, 1, 1, 0.62f);

    // 图标
    const float iconSize = 20 * s;
    const D2D1_RECT_F iconRect = D2D1::RectF(card.left + pad, card.top + pad - 2 * s, card.left + pad + iconSize,
                                             card.top + pad - 2 * s + iconSize);
    if (!item.iconTried) {
        item.iconTried = true;
        // 来源自定义图片优先（「来源」页给多开实例设的图），其次会话头像，
        // 再程序图标，最后微信 exe 图标。
        const std::wstring avatar = AvatarFor(item.n.chat);
        if (!item.n.sourceImage.empty())
            item.icon = p.LoadImageFile(item.n.sourceImage, rt);
        if (!item.icon && !avatar.empty())
            item.icon = p.LoadImageFile(avatar, rt);
        if (!item.icon)
            item.icon = p.LoadOwn(rt);
        if (!item.icon)
            item.icon = p.Load(item.n.exe, rt);
        Log(L"card: 头像 %s", item.icon ? (!item.n.sourceImage.empty() ? L"来源图片"
                                             : (avatar.empty() ? L"程序图标" : L"已关联图片"))
                                       : L"缺失，用占位块");
    }
    if (item.icon) {
        p.DrawRound(rt, item.icon.Get(), iconRect, 4 * s);
    } else if (brush) {
        brush->SetColor(D2D1::ColorF(0.03f, 0.76f, 0.38f, 0.85f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(iconRect, 4 * s, 4 * s), brush.Get());
    }

    // 堆叠翻页：后面卡的正文淡出（只留玻璃边），最前卡 content≈1 正常显示。
    textColor.a *= item.content;
    subColor.a *= item.content;
    ComPtr<ID2D1SolidColorBrush> textBrush;
    rt->CreateSolidColorBrush(textColor, textBrush.GetAddressOf());
    ComPtr<ID2D1SolidColorBrush> subBrush;
    rt->CreateSolidColorBrush(subColor, subBrush.GetAddressOf());

    const float textLeft = card.left + pad + iconSize + 10 * s;
    const float textRight = card.right - pad;
    const float rowTop = card.top + pad - 6 * s;

    if (subBrush && p.fApp) {
        ComPtr<IDWriteTextLayout> layout;
        // 显示位置 = 标题栏：真实消息的顶栏灰字「微信」换成来源标题（通用卡的粗体已换，灰字保持「微信」）
        const bool generic = item.n.chat == L"\u5fae\u4fe1\u901a\u77e5";
        const std::wstring app = (options_.titlePos == 2 && !generic && !item.n.sourceTitle.empty())
                                     ? item.n.sourceTitle
                                     : L"\u5fae\u4fe1";
        p.dwrite->CreateTextLayout(app.c_str(), UINT32(app.size()), p.fApp.Get(), textRight - textLeft - 40 * s, 24 * s,
                                   layout.GetAddressOf());
        if (layout)
            rt->DrawTextLayout(D2D1::Point2F(textLeft, rowTop), layout.Get(), subBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    // 右上角：默认显示时间，悬停时换成 [不再提醒] + 关闭按钮。
    RECT rcClose{}, rcMute{}, rcAvatar{};
    HotZones(item, rcClose, rcMute, rcAvatar);
    const D2D1_RECT_F closeRect =
        D2D1::RectF(float(rcClose.left), float(rcClose.top), float(rcClose.right), float(rcClose.bottom));
    const D2D1_RECT_F muteRect = D2D1::RectF(float(rcMute.left), float(rcMute.top), float(rcMute.right), float(rcMute.bottom));
    if (item.hover) {
        ComPtr<ID2D1SolidColorBrush> mb;
        const D2D1_COLOR_F pillBg =
            inkDark ? (item.muteHover ? D2D1::ColorF(0, 0, 0, 0.10f) : D2D1::ColorF(0, 0, 0, 0.05f))
                    : (item.muteHover ? D2D1::ColorF(1, 1, 1, 0.18f) : D2D1::ColorF(1, 1, 1, 0.10f));
        rt->CreateSolidColorBrush(pillBg, mb.GetAddressOf());
        if (rcAvatar.right > rcAvatar.left) {
            const D2D1_RECT_F avatarRect =
                D2D1::RectF(float(rcAvatar.left), float(rcAvatar.top), float(rcAvatar.right), float(rcAvatar.bottom));
            ComPtr<ID2D1SolidColorBrush> ab;
            rt->CreateSolidColorBrush(inkDark ? D2D1::ColorF(0, 0, 0, 0.05f) : D2D1::ColorF(1, 1, 1, 0.10f),
                                      ab.GetAddressOf());
            if (ab) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(avatarRect, 4 * s, 4 * s), ab.Get());
                ab->SetColor(inkDark ? D2D1::ColorF(0, 0, 0, item.avatarHover ? 0.72f : 0.52f)
                                     : D2D1::ColorF(1, 1, 1, item.avatarHover ? 0.86f : 0.66f));
                ComPtr<IDWriteTextLayout> al;
                p.dwrite->CreateTextLayout(L"获取头像", 4, p.fSmall.Get(),
                                           avatarRect.right - avatarRect.left, avatarRect.bottom - avatarRect.top,
                                           al.GetAddressOf());
                if (al)
                    rt->DrawTextLayout(D2D1::Point2F(avatarRect.left, avatarRect.top), al.Get(), ab.Get(),
                                       D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }
        if (mb && !item.n.chat.empty()) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(muteRect, 4 * s, 4 * s), mb.Get());
            mb->SetColor(inkDark ? D2D1::ColorF(0, 0, 0, 0.72f) : D2D1::ColorF(1, 1, 1, 0.86f));
            const std::wstring label = L"\u4e0d\u518d\u63d0\u9192";
            ComPtr<IDWriteTextLayout> ml;
            p.dwrite->CreateTextLayout(label.c_str(), UINT32(label.size()), p.fSmall.Get(), muteRect.right - muteRect.left,
                                       muteRect.bottom - muteRect.top, ml.GetAddressOf());
            if (ml)
                rt->DrawTextLayout(D2D1::Point2F(muteRect.left, muteRect.top), ml.Get(), mb.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        ComPtr<ID2D1SolidColorBrush> hb;
        rt->CreateSolidColorBrush(inkDark ? D2D1::ColorF(0, 0, 0, 0.06f) : D2D1::ColorF(1, 1, 1, 0.10f), hb.GetAddressOf());
        if (hb) {
            // 只有指到关闭按钮才铺底色，否则和左边的“不再提醒”糊成一条。
            if (item.closeHover)
                rt->FillRoundedRectangle(D2D1::RoundedRect(closeRect, 4 * s, 4 * s), hb.Get());
            hb->SetColor(inkDark ? D2D1::ColorF(0, 0, 0, 0.80f) : D2D1::ColorF(1, 1, 1, 0.92f));
            ComPtr<IDWriteTextLayout> gl;
            p.dwrite->CreateTextLayout(L"\uE711", 1, p.fGlyph.Get(), closeRect.right - closeRect.left, closeRect.bottom - closeRect.top,
                                       gl.GetAddressOf());
            if (gl)
                rt->DrawTextLayout(D2D1::Point2F(closeRect.left, closeRect.top), gl.Get(), hb.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    } else if (subBrush && p.fTime) {
        SYSTEMTIME st{};
        GetLocalTime(&st);
        wchar_t clock[16]{};
        swprintf_s(clock, L"%02u:%02u", st.wHour, st.wMinute);
        ComPtr<IDWriteTextLayout> layout;
        p.dwrite->CreateTextLayout(clock, UINT32(wcslen(clock)), p.fTime.Get(), 48 * s, 24 * s, layout.GetAddressOf());
        float clockW = 0;
        if (layout) {
            DWRITE_TEXT_METRICS tm{};
            layout->GetMetrics(&tm);
            clockW = tm.widthIncludingTrailingWhitespace;
            rt->DrawTextLayout(D2D1::Point2F(card.right - pad - 48 * s, rowTop), layout.Get(), subBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        // 显示位置 = 时间旁：来源标题灰色小字紧贴时间字形左缘（时间右对齐，别按整格宽留大空隙）
        if (options_.titlePos == 3 && !item.n.sourceTitle.empty()) {
            const float timeLeft = card.right - pad - clockW; // 右对齐时间的字形左缘
            const D2D1_RECT_F tagRect = D2D1::RectF(textLeft, rowTop, std::max(textLeft, timeLeft - 6 * s), rowTop + 24 * s);
            ComPtr<IDWriteTextLayout> tl;
            p.dwrite->CreateTextLayout(item.n.sourceTitle.c_str(), UINT32(item.n.sourceTitle.size()), p.fSmall.Get(),
                                       tagRect.right - tagRect.left, tagRect.bottom - tagRect.top, tl.GetAddressOf());
            if (tl) {
                tl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                tl->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                ComPtr<IDWriteInlineObject> sign;
                p.dwrite->CreateEllipsisTrimmingSign(p.fSmall.Get(), sign.GetAddressOf());
                DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                tl->SetTrimming(&trimming, sign.Get());
                rt->DrawTextLayout(D2D1::Point2F(tagRect.left, tagRect.top), tl.Get(), subBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }
    }

    // 标题：显示位置 0=会话前 来源 会话名；1=会话后 会话名 来源（不加方括号）；
    // 2=标题栏：会话名不动，把标题栏里的「微信通知」换成来源标题（通用卡/预览卡的粗体行）；3=时间旁（标题不动）
    const D2D1_RECT_F titleRect = D2D1::RectF(card.left + pad, card.top + 44 * s, card.right - pad, card.top + 66 * s);
    const std::wstring sep = options_.titleSep.empty() ? L" " : options_.titleSep;
    const std::wstring titleText = [&] {
        if (item.n.sourceTitle.empty())
            return item.n.chat;
        if (options_.titlePos == 0)
            return item.n.sourceTitle + sep + item.n.chat;
        if (options_.titlePos == 1)
            return item.n.chat + sep + item.n.sourceTitle;
        if (options_.titlePos == 2 && item.n.chat == L"\u5fae\u4fe1\u901a\u77e5")
            return item.n.sourceTitle; // 通用卡的「微信通知」→ 来源标题
        return item.n.chat;            // 真实消息的会话名不动
    }();
    if (textBrush && p.fTitle && !titleText.empty()) {
        ComPtr<IDWriteTextLayout> layout;
        p.dwrite->CreateTextLayout(titleText.c_str(), UINT32(titleText.size()), p.fTitle.Get(), titleRect.right - titleRect.left,
                                   titleRect.bottom - titleRect.top, layout.GetAddressOf());
        if (layout) {
            ComPtr<IDWriteInlineObject> sign;
            p.dwrite->CreateEllipsisTrimmingSign(p.fTitle.Get(), sign.GetAddressOf());
            DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            layout->SetTrimming(&trimming, sign.Get());
            rt->DrawTextLayout(D2D1::Point2F(titleRect.left, titleRect.top), layout.Get(), textBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }

    // 正文（最多两行，超出省略）
    const D2D1_RECT_F bodyRect = D2D1::RectF(card.left + pad, card.top + 68 * s, card.right - pad, card.top + cardH - 12 * s);
    if (subBrush && p.fBody && !item.n.summary.empty()) {
        ComPtr<IDWriteTextLayout> layout;
        p.dwrite->CreateTextLayout(item.n.summary.c_str(), UINT32(item.n.summary.size()), p.fBody.Get(), bodyRect.right - bodyRect.left,
                                   bodyRect.bottom - bodyRect.top, layout.GetAddressOf());
        if (layout) {
            ComPtr<IDWriteInlineObject> sign;
            p.dwrite->CreateEllipsisTrimmingSign(p.fBody.Get(), sign.GetAddressOf());
            DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            layout->SetTrimming(&trimming, sign.Get());
            rt->DrawTextLayout(D2D1::Point2F(bodyRect.left, bodyRect.top), layout.Get(), subBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }

    const HRESULT hr = rt->EndDraw();
    if (FAILED(hr)) {
        Log(L"card: EndDraw 失败 0x%08X", unsigned(hr));
        item.canvas.Release(); // 失效 target 不重建会一直空白，下一帧 Ensure 重新绑定 surface
        return;
    }
    item.canvas.Fade(item.alpha);
    item.canvas.Present(item.hwnd, int(std::lround(item.x)) - int(shadow), int(std::lround(item.y)) - int(shadow), item.alpha);
    if (!IsWindowVisible(item.hwnd))
        ShowWindow(item.hwnd, SW_SHOWNOACTIVATE);
}

void ToastHost::PaintMac(Item& item)
{
    Painter& p = *painter_;
    if (!p.EnsureFormats(scale_) || !p.d2d)
        return;
    if (!item.canvas.Ensure(p.d2d.Get(), item.pageW, item.pageH, item.hwnd))
        return;

    if (item.canvas.useGpu && !GpuRenderer::Get().RebindBack(item.canvas.gpu))
        return;
    ID2D1RenderTarget* rt = item.canvas.RT();
    const float s = scale_;
    const float shadow = float(int(std::lround(kShadowMac * s)));
    const float cardW = float(item.cardW), cardH = float(item.cardH);
    const D2D1_RECT_F card = D2D1::RectF(shadow, shadow, shadow + cardW, shadow + cardH);
    // 胶囊卡高度只到 68，圆角上限按半高清出来，滑到 60 就是标准胶囊
    const float radius =
        std::min(std::clamp(float(options_.radius), 0.0f, 60.0f) * s, std::min(cardW, cardH) / 2.0f);
    const float alpha = std::clamp(options_.opacity, 0, 100) / 100.0f;

    rt->BeginDraw();
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));

    // 背景：和普通卡片共用一套投影 / 配色 / 描边，四角改连续曲率圆角。
    ComPtr<ID2D1SolidColorBrush> brush;
    rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0), brush.GetAddressOf());
    if (options_.blur > 0) {
        const float sigma = float(options_.blur) * s;
        const int sx = int(std::lround(item.x)) - int(shadow);
        const int sy = int(std::lround(item.y)) - int(shadow);
        if (item.canvas.useGpu) {
            GpuRenderer::Get().DrawBlurredBackdrop(sx, sy, item.pageW, item.pageH, sigma, radius, card);
        } else if (!item.blurTried && std::fabs(item.y - item.yTarget) < 0.6f) {
            item.blurTried = true;
            item.bgBlur = CaptureBackdrop(rt, DeskShot{desk_.data(), deskX_, deskY_, deskW_, deskH_, desk_.size()},
                                          sx, int(std::lround(item.yTarget)) - int(shadow),
                                          item.pageW, item.pageH, int(std::lround(sigma)), card, radius);
        }
    }
    if (item.bgBlur)
        rt->DrawBitmap(item.bgBlur.Get(), D2D1::RectF(0, 0, float(item.pageW), float(item.pageH)), 1.0f,
                       D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    // 胶囊卡与普通卡共用同一个换算：30% = 出厂强度
    DrawCardBackground(rt, card, radius, item.dark, s, alpha, true, ShadowBoost(options_.shadow));

    // 左侧头像：显示 36 DIP（×DPI）；抓取的头像按源尺寸保存（高 DPI 下更大），这里高质量缩小显示
    const float iconSize = 36 * s;
    const float iconLeft = card.left + 16 * s;
    const float iconTop = card.top + (cardH - iconSize) / 2;
    const D2D1_RECT_F iconRect = D2D1::RectF(iconLeft, iconTop, iconLeft + iconSize, iconTop + iconSize);
    if (!item.iconTried) {
        item.iconTried = true;
        // 来源自定义图片优先，其次会话头像，再程序图标，最后微信 exe 图标。
        const std::wstring avatar = AvatarFor(item.n.chat);
        if (!item.n.sourceImage.empty())
            item.icon = p.LoadImageFile(item.n.sourceImage, rt);
        if (!item.icon && !avatar.empty())
            item.icon = p.LoadImageFile(avatar, rt);
        if (!item.icon)
            item.icon = p.LoadOwn(rt);
        if (!item.icon)
            item.icon = p.Load(item.n.exe, rt);
    }
    if (item.icon) {
        p.DrawSmooth(rt, item.icon.Get(), iconRect, 10 * s);
    } else if (brush) {
        // 兜底：绿色圆角方块 + 白色双气泡，仍是微信观感
        brush->SetColor(D2D1::ColorF(0x07 / 255.0f, 0xC1 / 255.0f, 0x60 / 255.0f, 1.0f));
        rt->FillRoundedRectangle(D2D1::RoundedRect(iconRect, 10 * s, 10 * s), brush.Get());
        ComPtr<ID2D1SolidColorBrush> wb;
        rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.96f), wb.GetAddressOf());
        if (wb) {
            const float cx = iconRect.left + iconSize * 0.5f, cy = iconRect.top + iconSize * 0.52f;
            const float rx = iconSize * 0.30f, ry = iconSize * 0.26f;
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - iconSize * 0.12f, cy - iconSize * 0.05f), rx, ry), wb.Get());
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + iconSize * 0.14f, cy + iconSize * 0.09f), rx * 0.86f, ry * 0.86f),
                            wb.Get());
        }
    }

    // 「随背景」：文字颜色按通知的实际背景来定（亮底黑字、暗底白字）
    const bool inkDark =
        options_.theme == 3
            ? AdaptiveInkDark(desk_, deskX_, deskY_, deskW_, deskH_, int(std::lround(item.x)),
                              int(std::lround(item.y)), item.cardW, item.cardH, item.dark, options_.opacity)
            : !item.dark;
    D2D1_COLOR_F textColor =
        inkDark ? D2D1::ColorF(0x1A / 255.0f, 0x1A / 255.0f, 0x1A / 255.0f, 1.0f)
                : D2D1::ColorF(0xF4 / 255.0f, 0xF4 / 255.0f, 0xF4 / 255.0f, 1.0f);
    D2D1_COLOR_F subColor = inkDark ? D2D1::ColorF(0, 0, 0, 0.58f) : D2D1::ColorF(1, 1, 1, 0.62f);
    // 堆叠翻页：后面卡正文淡出，只留玻璃边。
    textColor.a *= item.content;
    subColor.a *= item.content;
    const float textLeft = iconRect.right + 14 * s;
    // 右上角要放时间 / 「不再提醒」，文字不许压到这一格下面。
    RECT rcClose{}, rcMute{}, rcAvatar{};
    HotZones(item, rcClose, rcMute, rcAvatar);
    const D2D1_RECT_F closeRect =
        D2D1::RectF(float(rcClose.left), float(rcClose.top), float(rcClose.right), float(rcClose.bottom));
    const D2D1_RECT_F muteRect = D2D1::RectF(float(rcMute.left), float(rcMute.top), float(rcMute.right), float(rcMute.bottom));
    // 时间/「不再提醒」在中间一列，标题要让开；正文独占整行（见下方 bodyWidth）。
    const float textRight =
        std::min(card.right - 16 * s,
                 (rcAvatar.right > rcAvatar.left ? rcAvatar.left : muteRect.left) - 8 * s);
    const float titleWidth = textRight - textLeft;
    // 右上角那一格（时间 / 不再提醒）统一画法：水平按这一格对齐，垂直与标题同一行。
    // DWrite 顶部有前导（metrics.top），要减掉才是光学居中。
    auto drawCorner = [&](const wchar_t* text, UINT32 len, IDWriteTextFormat* fmt, D2D1_COLOR_F color,
                          DWRITE_TEXT_ALIGNMENT align, float centerY, float left, float width) {
        if (!fmt || !text || len == 0)
            return;
        color.a *= item.content; // 堆叠翻页：后面卡的文字一起淡出
        ComPtr<IDWriteTextLayout> lay;
        p.dwrite->CreateTextLayout(text, len, fmt, width, 26 * s, lay.GetAddressOf());
        if (!lay)
            return;
        lay->SetTextAlignment(align);
        lay->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        lay->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        DWRITE_TEXT_METRICS m{};
        lay->GetMetrics(&m);
        const float y = centerY - m.height / 2 - m.top;
        ComPtr<ID2D1SolidColorBrush> br;
        rt->CreateSolidColorBrush(color, br.GetAddressOf());
        if (br)
            rt->DrawTextLayout(D2D1::Point2F(left, y), lay.Get(), br.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };
    // 两行按实际文本度量垂直居中：不再用写死的偏移，字号一改就会偏。
    // 参与居中的是标题行高 + 行间距 + 正文行高，结果对齐图标中心（= 卡片中心）。
    ComPtr<ID2D1SolidColorBrush> titleBrush, subBrush;
    rt->CreateSolidColorBrush(textColor, titleBrush.GetAddressOf());
    rt->CreateSolidColorBrush(subColor, subBrush.GetAddressOf());

    ComPtr<IDWriteTextLayout> titleLayout, bodyLayout;
    // 显示位置：0=会话前 来源 会话名；1=会话后 会话名 来源（中间用全局分隔符）；2=标题栏（胶囊没有标题栏，不显示）；3=时间旁
    const std::wstring macSep = options_.titleSep.empty() ? L" " : options_.titleSep;
    const std::wstring macTitleText = [&] {
        if (item.n.sourceTitle.empty())
            return item.n.chat;
        if (options_.titlePos == 0)
            return item.n.sourceTitle + macSep + item.n.chat;
        if (options_.titlePos == 1)
            return item.n.chat + macSep + item.n.sourceTitle;
        return item.n.chat;
    }();
    // 显示位置 = 时间旁 时：标题行右侧要给灰字让位，标题布局宽度先收缩
    const bool tagByTime = options_.titlePos == 3 && !item.n.sourceTitle.empty();
    const float titleAvailW =
        tagByTime ? std::max(40 * s, titleWidth - (float(item.n.sourceTitle.size()) * 12 * s + 10 * s)) : titleWidth;
    if (p.fMacTitle && !macTitleText.empty()) {
        p.dwrite->CreateTextLayout(macTitleText.c_str(), UINT32(macTitleText.size()), p.fMacTitle.Get(),
                                   titleAvailW, 30 * s, titleLayout.GetAddressOf());
        if (titleLayout) {
            ComPtr<IDWriteInlineObject> sign;
            p.dwrite->CreateEllipsisTrimmingSign(p.fMacTitle.Get(), sign.GetAddressOf());
            DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            titleLayout->SetTrimming(&trimming, sign.Get());
        }
    }
    if (p.fMacBody && !item.n.summary.empty()) {
        // 正文最多显示 20 个字，超长截断补省略号。
        // 正文独占整行宽（时间/×都在标题行，正文行下方无遮挡），否则 13px 字号只装得下 13 个字。
        const float bodyWidth = card.right - 16 * s - textLeft;
        std::wstring body = item.n.summary;
        if (body.size() > 20)
            body = body.substr(0, 20) + L"\u2026";
        p.dwrite->CreateTextLayout(body.c_str(), UINT32(body.size()), p.fMacBody.Get(),
                                   bodyWidth, 26 * s, bodyLayout.GetAddressOf());
        if (bodyLayout) {
            ComPtr<IDWriteInlineObject> sign;
            p.dwrite->CreateEllipsisTrimmingSign(p.fMacBody.Get(), sign.GetAddressOf());
            DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            bodyLayout->SetTrimming(&trimming, sign.Get());
        }
    }

    float th = 0, bh = 0, tTop = 0, bTop = 0;
    // DWrite 会在布局顶部留一段前导（雅黑约 5.5px），metrics.top 就是它。
    // 居中要用「去掉前导的行高」，画的时候再把前导减掉，否则整块会偏低 5~6px。
    if (titleLayout) {
        DWRITE_TEXT_METRICS m{};
        titleLayout->GetMetrics(&m);
        th = m.height;
        tTop = m.top;
    }
    if (bodyLayout) {
        DWRITE_TEXT_METRICS m{};
        bodyLayout->GetMetrics(&m);
        bh = m.height;
        bTop = m.top;
    }
    const float lineGap = 1 * s;
    const float blockH = th + (th > 0 && bh > 0 ? lineGap : 0) + bh;
    const float textTop = card.top + (cardH - blockH) / 2;
    if (titleLayout && titleBrush)
        rt->DrawTextLayout(D2D1::Point2F(textLeft, textTop - tTop), titleLayout.Get(), titleBrush.Get(),
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
    if (bodyLayout && subBrush)
        rt->DrawTextLayout(D2D1::Point2F(textLeft, textTop + th + lineGap - bTop), bodyLayout.Get(), subBrush.Get(),
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);

    // 右上角：默认时间，悬停换成「不再提醒」+ 关闭。
    // 这一格与标题行同一水平线：取标题行墨迹的光学中心（layout 高含字体前导 tTop，墨迹顶= textTop，
    // 墨迹高 ≈ th - tTop，中心 = textTop + (th - tTop)/2；用全高 th/2 会比标题墨迹中心低 ~2.7px）。
    const float cornerY = textTop + (th - tTop) / 2;
    item.cornerY = cornerY; // HotZones 据此把 × 热区垂直对齐到标题行
    if (item.hover) {
        // 「获取头像」贴着「不再提醒」左边（规则页开关），同款文字按钮。
        if (rcAvatar.right > rcAvatar.left) {
            drawCorner(L"获取头像", 4, p.fSmall.Get(),
                       inkDark ? D2D1::ColorF(0, 0, 0, item.avatarHover ? 0.88f : 0.52f)
                               : D2D1::ColorF(1, 1, 1, item.avatarHover ? 0.95f : 0.66f),
                       DWRITE_TEXT_ALIGNMENT_CENTER, cornerY, float(rcAvatar.left),
                       float(rcAvatar.right - rcAvatar.left));
        }
        // 「不再提醒」只留文字，不再铺灰色胶囊底；悬停这一块时字色加深做反馈。
        if (!item.n.chat.empty()) {
            const std::wstring label = L"\u4e0d\u518d\u63d0\u9192";
            drawCorner(label.c_str(), UINT32(label.size()), p.fSmall.Get(),
                       inkDark ? D2D1::ColorF(0, 0, 0, item.muteHover ? 0.88f : 0.52f)
                               : D2D1::ColorF(1, 1, 1, item.muteHover ? 0.95f : 0.66f),
                       DWRITE_TEXT_ALIGNMENT_CENTER, cornerY, float(muteRect.left),
                       float(muteRect.right - muteRect.left));
        }

        ComPtr<ID2D1SolidColorBrush> hb;
        rt->CreateSolidColorBrush(inkDark ? D2D1::ColorF(0, 0, 0, 0.06f) : D2D1::ColorF(1, 1, 1, 0.10f), hb.GetAddressOf());
        if (hb) {
            if (item.closeHover)
                rt->FillRoundedRectangle(D2D1::RoundedRect(closeRect, 4 * s, 4 * s), hb.Get());
            hb->SetColor(inkDark ? D2D1::ColorF(0, 0, 0, 0.80f) : D2D1::ColorF(1, 1, 1, 0.92f));
            ComPtr<IDWriteTextLayout> gl;
            p.dwrite->CreateTextLayout(L"\uE711", 1, p.fGlyph.Get(), closeRect.right - closeRect.left,
                                       closeRect.bottom - closeRect.top, gl.GetAddressOf());
            if (gl)
                rt->DrawTextLayout(D2D1::Point2F(closeRect.left, closeRect.top), gl.Get(), hb.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    } else if (p.fTime) {
        // 时间右对齐到 × 按钮左边（悬停时 × 出现在同一位置），垂直居中于卡片。
        SYSTEMTIME st{};
        GetLocalTime(&st);
        wchar_t clock[16]{};
        swprintf_s(clock, L"%02u:%02u", st.wHour, st.wMinute);
        float clockW = 0;
        {
            ComPtr<IDWriteTextLayout> cl;
            p.dwrite->CreateTextLayout(clock, UINT32(wcslen(clock)), p.fTime.Get(), 200 * s, 26 * s, cl.GetAddressOf());
            if (cl) {
                DWRITE_TEXT_METRICS tm{};
                cl->GetMetrics(&tm);
                clockW = tm.widthIncludingTrailingWhitespace;
            }
        }
        drawCorner(clock, UINT32(wcslen(clock)), p.fTime.Get(),
                   inkDark ? D2D1::ColorF(0, 0, 0, 0.42f) : D2D1::ColorF(1, 1, 1, 0.55f),
                   DWRITE_TEXT_ALIGNMENT_TRAILING, cornerY, float(muteRect.left),
                   float(closeRect.left - muteRect.left));
        // 显示位置 = 时间旁：来源标题灰色小字紧贴时间字形左缘（时间右对齐到 × 左侧）
        if (tagByTime) {
            const float timeLeft = closeRect.left - clockW;
            drawCorner(item.n.sourceTitle.c_str(), UINT32(item.n.sourceTitle.size()), p.fSmall.Get(), subColor,
                       DWRITE_TEXT_ALIGNMENT_TRAILING, cornerY, textLeft,
                       std::max(30 * s, std::max(0.0f, timeLeft - 6 * s - textLeft)));
        }
    }

    const HRESULT hr = rt->EndDraw();
    if (FAILED(hr)) {
        Log(L"card: Mac EndDraw 失败 0x%08X", unsigned(hr));
        item.canvas.Release(); // 同上：失效 target 下一帧重建，避免静默空白
        return;
    }
    item.canvas.Fade(item.alpha);
    item.canvas.Present(item.hwnd, int(std::lround(item.x)) - int(shadow), int(std::lround(item.y)) - int(shadow), item.alpha);
    if (!IsWindowVisible(item.hwnd))
        ShowWindow(item.hwnd, SW_SHOWNOACTIVATE);
}

LRESULT CALLBACK ToastHost::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto* item = reinterpret_cast<Item*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!item)
        return DefWindowProcW(hwnd, msg, wParam, lParam);

    ToastHost& host = Get();
    switch (msg) {
    case WM_KEYDOWN: {
        // 测试卡自己接收方向键：鼠标点过卡片后焦点从面板转到这里，方向键不能断。
        // 与 Panel::OnKey 同一套步长（Shift = 1px，默认 10px），只认自定义位置的测试卡。
        if (item->drag && host.options_.customPos) {
            const int step = (GetKeyState(VK_SHIFT) < 0) ? 1 : 10;
            int dx = 0, dy = 0;
            switch (wParam) {
            case VK_LEFT: dx = -step; break;
            case VK_RIGHT: dx = step; break;
            case VK_UP: dy = -step; break;
            case VK_DOWN: dy = step; break;
            default: break;
            }
            if (dx || dy) {
                host.MoveTestCardBy(dx, dy);
                return 0;
            }
        }
        break;
    }
    case WM_LBUTTONDOWN: {
        // 「自定义位置」的测试卡：按住左键拖到任意位置，松手记住。×/不再提醒 按钮不参与拖动。
        if (item->drag && host.options_.customPos) {
            // 卡片是 WS_EX_NOACTIVATE，鼠标点击不会自动给它键盘焦点；不抢焦点的话
            // 方向键仍发给设置面板，一旦面板失焦（点了别处）就移动不了。这里显式把焦点设到卡片。
            SetFocus(hwnd);
            RECT close{}, mute{}, avatar{};
            host.HotZones(*item, close, mute, avatar);
            const float px = float(GET_X_LPARAM(lParam)), py = float(GET_Y_LPARAM(lParam));
            const bool inBtn = (px >= close.left && px <= close.right && py >= close.top && py <= close.bottom) ||
                               (px >= mute.left && px <= mute.right && py >= mute.top && py <= mute.bottom) ||
                               (avatar.right > avatar.left && px >= avatar.left && px <= avatar.right &&
                                py >= avatar.top && py <= avatar.bottom);
            if (!inBtn) {
                item->dragging = true;
                item->dragMoved = false;
                // 位移基准用屏幕绝对坐标：窗口会跟着卡片一起动，窗口相对坐标会形成
                // 「窗口追上光标 → dx 塌缩 → 卡片回弹起点」的振荡（拖动跳动根源）。
                GetCursorPos(&item->dragStartCursor);
                item->dragStartX = item->x;
                item->dragStartY = item->y;
                SetCapture(hwnd);
            }
        }
        return 0;
    }
    case WM_MOUSEMOVE: {
        if (item->dragging) {
            POINT cur{};
            float dx = 0, dy = 0;
            if (GetCursorPos(&cur)) {
                dx = float(cur.x - item->dragStartCursor.x);
                dy = float(cur.y - item->dragStartCursor.y);
            }
            if (!item->dragMoved && dx * dx + dy * dy > 16.0f)
                item->dragMoved = true; // 4px 阈值：过了才算拖动，否则松手仍按点击处理
            if (item->dragMoved) {
                // clamp 到光标所在显示器的工作区，卡片完整留在屏幕内
                RECT mw{};
                if (HMONITOR mon = MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST)) {
                    MONITORINFO mi{sizeof(mi)};
                    if (GetMonitorInfoW(mon, &mi))
                        mw = mi.rcWork;
                }
                if (!mw.right && !mw.bottom)
                    host.WorkArea(mw);
                const int pad = int(std::lround(4 * item->s));
                float nx = item->dragStartX + dx;
                float ny = item->dragStartY + dy;
                nx = std::clamp(nx, float(mw.left + pad), float(std::max(mw.left + pad, mw.right - item->cardW - pad)));
                ny = std::clamp(ny, float(mw.top + pad), float(std::max(mw.top + pad, mw.bottom - item->cardH - pad)));
                item->x = nx;
                item->y = ny;
                item->yTarget = ny; // 拖动时冻结滑入动画
                // 卡片位图内容与位置无关：拖动只搬窗口（SetWindowPos），不重绘。
                // 每次移动都全量重绘（毛玻璃采样 + D2D 重画 + UpdateLayeredWindow）会跟不上光标，是卡顿根源。
                const float shadow = float(int(std::lround((host.options_.style == 1 ? kShadowMac : kShadow) * item->s)));
                SetWindowPos(hwnd, nullptr, int(std::lround(nx - shadow)), int(std::lround(ny - shadow)), 0, 0,
                             SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOSIZE | SWP_NOREDRAW);
            }
            host.Tick();
            return 0;
        }
        if (!item->hover) {
            item->hover = true;
            item->needPaint = true;
        }
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        RECT close{}, mute{}, avatar{};
        host.HotZones(*item, close, mute, avatar);
        const float px = float(GET_X_LPARAM(lParam)), py = float(GET_Y_LPARAM(lParam));
        const bool inClose = px >= close.left && px <= close.right && py >= close.top && py <= close.bottom;
        const bool inMute = px >= mute.left && px <= mute.right && py >= mute.top && py <= mute.bottom;
        const bool inAvatar = avatar.right > avatar.left && px >= avatar.left && px <= avatar.right &&
                              py >= avatar.top && py <= avatar.bottom;
        if (inClose != item->closeHover || inMute != item->muteHover || inAvatar != item->avatarHover) {
            item->closeHover = inClose;
            item->muteHover = inMute;
            item->avatarHover = inAvatar;
            item->needPaint = true;
        }
        host.Tick();
        return 0;
    }
    case WM_MOUSELEAVE:
        item->hover = false;
        item->closeHover = false;
        item->muteHover = false;
        item->avatarHover = false;
        item->needPaint = true;
        host.Tick();
        return 0;
    case WM_LBUTTONUP: {
        // 拖动收尾：真拖动过 = 把卡片左上角写回配置（自定义位置）；原地抬起 = 按点击处理
        if (item->dragging) {
            const bool moved = item->dragMoved;
            item->dragging = false;
            item->dragMoved = false;
            ReleaseCapture(); // 会触发 WM_CAPTURECHANGED，标志已清完
            if (moved) {
                const int fx = int(std::lround(item->x)), fy = int(std::lround(item->y));
                Log(L"card: 自定义位置 → (%d,%d)", fx, fy);
                // 松手后再抢一次焦点：ReleaseCapture 可能把焦点交还原窗口，
                // 确保后续方向键仍进卡片自己的 WM_KEYDOWN。
                SetFocus(hwnd);
                item->needPaint = true; // 落点重绘一次：墨色/背景与最终位置同步
                host.Tick();
                // 与方向键微调同理：只更新锚点+写配置，不触发 Relayout 连累正常卡。
                host.options_.customX = fx;
                host.options_.customY = fy;
                if (host.posHandler_)
                    host.posHandler_(fx, fy);
                return 0;
            }
        }
        RECT close{}, mute{}, avatar{};
        host.HotZones(*item, close, mute, avatar);
        const float px = float(GET_X_LPARAM(lParam)), py = float(GET_Y_LPARAM(lParam));
        const bool inClose = px >= close.left && px <= close.right && py >= close.top && py <= close.bottom;
        const bool inMute = px >= mute.left && px <= mute.right && py >= mute.top && py <= mute.bottom;
        const bool inAvatar = avatar.right > avatar.left && px >= avatar.left && px <= avatar.right &&
                              py >= avatar.top && py <= avatar.bottom;
        Log(L"card: 点击 (%d,%d) 关闭=%d 不再提醒=%d 获取头像=%d", int(px), int(py), int(inClose), int(inMute),
            int(inAvatar));
        if (inAvatar) {
            // 抓头像不关卡片：抓完弹一张结果卡，原通知继续按超时消失。
            if (host.avatarHandler_ && !item->n.chat.empty())
                host.avatarHandler_(item->n.chat, item->n.pid);
        } else if (inMute) {
            const std::wstring chat = item->n.chat;
            host.Dismiss(*item);
            if (host.muteHandler_ && !chat.empty())
                host.muteHandler_(chat);
        } else if (inClose) {
            host.Dismiss(*item);
        } else {
            ActivateWeChat(item->n.pid);
            // 「点击通知时」行为（规则页设置）：默认跳转到微信会话窗口；独立窗口 = 双击语义。
            // 两种模式找不到会话行都静默退回「只打开微信」。
            wcn::LocateWeChatSession(item->n.pid, item->n.chat,
                                     host.options_.clickOpen == kClickOpenIndep);
            host.Dismiss(*item);
        }
        return 0;
    }
    case WM_SETCURSOR:
        if (item->dragging) {
            SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
            return TRUE;
        }
        SetCursor(LoadCursorW(nullptr,
                              (item->closeHover || item->muteHover || item->avatarHover) ? IDC_HAND : IDC_ARROW));
        return TRUE;
    case WM_CAPTURECHANGED:
        // 拖动被系统打断（切换窗口等）：放弃这次拖动，位置等下次 Relayout 自然归位
        item->dragging = false;
        item->dragMoved = false;
        return 0;
    case WM_NCHITTEST:
        return HTCLIENT;
    case WM_ERASEBKGND:
        return 1;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK ToastHost::EngineProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    ToastHost& host = Get();

    // explorer 重启 / 睡眠唤醒后任务栏会重建，托盘图标连同任务栏一起消失，必须由程序重新 NIM_ADD。
    // 系统把这个消息「同步广播」给所有顶层窗口的窗口过程（SendMessageTimeout），根本不进 GetMessage 队列，
    // 所以之前写在主循环里的判断永远收不到。必须在这里接住。
    static const UINT taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");
    if (taskbarCreatedMsg && msg == taskbarCreatedMsg) {
        Log(L"card: TaskbarCreated，重新注册托盘图标");
        if (host.taskbarResetHandler_)
            host.taskbarResetHandler_();
        return 0;
    }

    switch (msg) {
    case WM_INPUT: {
        UINT size = 0;
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER)) != 0 ||
            size == 0)
            return 0;
        std::vector<BYTE> buf(size);
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, buf.data(), &size, sizeof(RAWINPUTHEADER)) != size)
            return 0;
        const RAWINPUT* raw = reinterpret_cast<const RAWINPUT*>(buf.data());
        if (raw->header.dwType != RIM_TYPEMOUSE || !(raw->data.mouse.usButtonFlags & RI_MOUSE_WHEEL))
            return 0;
        POINT pt{};
        if (!GetCursorPos(&pt))
            return 0;
        HWND under = WindowFromPoint(pt);
        if (host.IsCardWindow(under))
            host.PushStack(short(raw->data.mouse.usButtonData));
        return 0;
    }
    case WM_TIMER:
        if (wParam == 1)
            host.Tick();
        return 0;
    case WM_APP + 1: {
        std::unique_ptr<Notice> notice(reinterpret_cast<Notice*>(lParam));
        if (notice)
            host.Show(std::move(*notice));
        return 0;
    }
    case WM_SETTINGCHANGE:
        host.ApplyTheme();
        return 0;
    case kTrayCallback: {
        // 这条消息可能是外壳同步发给我们的（在 GetMessage 里就派发到这儿了），
        // 这里立刻返回、另投一条给主循环，避免把外壳的 UI 线程堵在等菜单上。
        // 鼠标移动会刷屏，只有点击类消息才值得转发。
        const UINT ev = LOWORD(lParam);
        if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU || ev == WM_LBUTTONUP || ev == WM_LBUTTONDBLCLK ||
            ev == NIN_SELECT || ev == NIN_KEYSELECT)
            PostMessageW(hwnd, kTrayForward, wParam, lParam);
        return 0;
    }
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace wcn
