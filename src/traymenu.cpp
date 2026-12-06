// 自绘托盘右键菜单：D2D 绘制 + DWM 圆角，模态消息循环（同步返回选中项）。
//
// 为什么不用 TrackPopupMenu：系统菜单是经典方角、行高紧凑、分隔线很硬，
// 和 Win11 / 截图里那种「圆角卡片 + 大行高 + 极淡分隔线」差得远，而且字体和
// 内边距完全不可调。这里自己画一个，样式与设置面板保持一套。
#include "traymenu.h"

#include <d2d1.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <windows.h>
#include <windowsx.h>
#include <wrl/client.h>

#include <algorithm>
#include <string>
#include <vector>

#include "log.h"

using Microsoft::WRL::ComPtr;

namespace wcn {
namespace {

constexpr wchar_t kMenuClass[] = L"WcnTrayMenu";

// 尺寸都按 DIP 写，绘制时统一乘 s。
constexpr float kRowH = 34;   // 一项的高度
constexpr float kSepH = 9;    // 分隔线占的高度
constexpr float kPadV = 8;    // 卡片上下内边距
constexpr float kTextX = 20;  // 文字左边距（前面留出勾选标记的位置）
constexpr float kPadR = 40;   // 文字右边到卡片边缘（留白宽一点，别让长项顶到边上）
constexpr float kRadius = 8;  // 卡片圆角（DWM 圆角半径也是 8，两者要对齐）
constexpr float kMinW = 192;
constexpr float kMaxW = 340;
constexpr UINT kDwmCorner = 33;  // DWMWA_WINDOW_CORNER_PREFERENCE
constexpr UINT kDwmDark = 20;    // DWMWA_USE_IMMERSIVE_DARK_MODE
constexpr UINT kDwmBorder = 34;  // DWMWA_BORDER_COLOR

struct Palette {
    D2D1_COLOR_F bg, text, hover, line, accent;
};

bool DarkMode()
{
    DWORD light = 1, size = sizeof(light);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size) == ERROR_SUCCESS)
        return light == 0;
    return false;
}

void ApplyDwm(HWND hwnd, bool dark)
{
    const DWORD corner = 2; // DWMWCP_ROUND
    DwmSetWindowAttribute(hwnd, kDwmCorner, &corner, sizeof(corner));
    BOOL d = dark ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, kDwmDark, &d, sizeof(d));
    const DWORD none = 0xFFFFFFFE; // DWMWA_COLOR_NONE：去掉 DWM 自带的边框线
    DwmSetWindowAttribute(hwnd, kDwmBorder, &none, sizeof(none));
}

class MenuWin {
public:
    bool Create(const std::vector<TrayMenuItem>& items, POINT pt, HWND owner);
    UINT Run();

private:
    static LRESULT CALLBACK Proc(HWND, UINT, WPARAM, LPARAM);
    LRESULT Handle(UINT msg, WPARAM wp, LPARAM lp);
    bool EnsureTarget();
    void Paint();
    void Close(UINT result);
    void Move(int dir);          // 键盘上下：跳到下一个可选项
    int At(float x, float y) const;
    float Measure(const wchar_t* text);

    HWND hwnd_ = nullptr;
    std::vector<TrayMenuItem> items_;
    std::vector<float> tops_; // 每项的顶边（DIP）
    float W_ = 0, H_ = 0;
    float s_ = 1;
    bool dark_ = false;
    int hover_ = -1;
    bool tracking_ = false;
    bool running_ = false;
    UINT result_ = 0;
    ComPtr<ID2D1Factory> d2d_;
    ComPtr<IDWriteFactory> dwrite_;
    ComPtr<ID2D1HwndRenderTarget> rt_;
    ComPtr<IDWriteTextFormat> fmt_;
};

MenuWin* g_menu = nullptr;

bool MenuWin::Create(const std::vector<TrayMenuItem>& items, POINT pt, HWND owner)
{
    items_ = items;
    if (items_.empty())
        return false;

    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_.GetAddressOf());
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf()));
    if (!d2d_ || !dwrite_)
        return false;

    if (FAILED(dwrite_->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                         DWRITE_FONT_STRETCH_NORMAL, 14, L"zh-CN", fmt_.GetAddressOf())) ||
        !fmt_)
        return false;
    fmt_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    fmt_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    fmt_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);

    // 宽度按最长的一项算；高度按行累加
    float maxText = 0;
    for (const auto& it : items_)
        if (!it.separator)
            maxText = std::max(maxText, Measure(it.text));
    W_ = std::clamp(kTextX + maxText + kPadR, kMinW, kMaxW);

    float y = kPadV;
    for (const auto& it : items_) {
        tops_.push_back(y);
        y += it.separator ? kSepH : kRowH;
    }
    H_ = y + kPadV;

    const UINT dpi = GetDpiForWindow(owner ? owner : GetDesktopWindow());
    s_ = (dpi ? dpi : 96) / 96.0f;
    dark_ = DarkMode();

    const int w = int(W_ * s_ + 0.5f), h = int(H_ * s_ + 0.5f);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &mi);
    // 默认光标处向右下展开；右边放不下就左移，下面放不下就改成向上展开（托盘在底部时就是这个分支）
    int x = pt.x, yy = pt.y;
    if (x + w > mi.rcWork.right)
        x = mi.rcWork.right - w;
    if (x < mi.rcWork.left)
        x = mi.rcWork.left;
    if (yy + h > mi.rcWork.bottom)
        yy = pt.y - h;
    if (yy < mi.rcWork.top)
        yy = mi.rcWork.top;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    // CS_DROPSHADOW：给弹出菜单一层系统阴影，否则白卡片贴在白窗口上看不出边界
    wc.style = CS_DROPSHADOW | CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = Proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kMenuClass;
    RegisterClassExW(&wc);

    hwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kMenuClass, L"", WS_POPUP, x, yy, w, h, owner, nullptr,
                            wc.hInstance, this);
    if (!hwnd_)
        return false;
    ApplyDwm(hwnd_, dark_);
    return true;
}

UINT MenuWin::Run()
{
    running_ = true;
    g_menu = this;
    ShowWindow(hwnd_, SW_SHOW);
    SetForegroundWindow(hwnd_);
    SetFocus(hwnd_);
    InvalidateRect(hwnd_, nullptr, FALSE);

    MSG msg;
    while (running_) {
        const BOOL got = GetMessageW(&msg, nullptr, 0, 0);
        if (got <= 0) {
            // 菜单期间收到 WM_QUIT（比如托盘菜单上点了「退出」前的其它路径）要还回去，
            // 不能让主循环漏掉。
            if (got == 0)
                PostQuitMessage(int(msg.wParam));
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (hwnd_ && IsWindow(hwnd_))
        DestroyWindow(hwnd_);
    hwnd_ = nullptr;
    g_menu = nullptr;
    const UINT r = result_;
    delete this;
    return r;
}

bool MenuWin::EnsureTarget()
{
    if (rt_)
        return true;
    const D2D1_SIZE_U px = D2D1::SizeU(UINT(W_ * s_ + 0.5f), UINT(H_ * s_ + 0.5f));
    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_UNKNOWN, D2D1_ALPHA_MODE_UNKNOWN), 96, 96);
    if (FAILED(d2d_->CreateHwndRenderTarget(props, D2D1::HwndRenderTargetProperties(hwnd_, px), rt_.GetAddressOf())) || !rt_)
        return false;
    return true;
}

float MenuWin::Measure(const wchar_t* text)
{
    if (!text || !*text)
        return 0;
    ComPtr<IDWriteTextLayout> layout;
    const UINT len = UINT(wcslen(text));
    if (FAILED(dwrite_->CreateTextLayout(text, len, fmt_.Get(), 600, kRowH, layout.GetAddressOf())) || !layout)
        return 0;
    DWRITE_TEXT_METRICS m{};
    layout->GetMetrics(&m);
    return m.widthIncludingTrailingWhitespace;
}

void MenuWin::Paint()
{
    if (!EnsureTarget())
        return;
    const Palette p = dark_ ? Palette{D2D1::ColorF(0x2B / 255.0f, 0x2B / 255.0f, 0x2B / 255.0f),
                                      D2D1::ColorF(0xF2 / 255.0f, 0xF2 / 255.0f, 0xF2 / 255.0f),
                                      D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f),
                                      D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f),
                                      D2D1::ColorF(0x07 / 255.0f, 0xD6 / 255.0f, 0x6A / 255.0f)}
                                 : Palette{D2D1::ColorF(1.0f, 1.0f, 1.0f),
                                           D2D1::ColorF(0x1B / 255.0f, 0x1B / 255.0f, 0x1B / 255.0f),
                                           D2D1::ColorF(0xF0 / 255.0f, 0xF0 / 255.0f, 0xF0 / 255.0f),
                                           D2D1::ColorF(0xE8 / 255.0f, 0xE8 / 255.0f, 0xE8 / 255.0f),
                                           D2D1::ColorF(0x07 / 255.0f, 0xC1 / 255.0f, 0x60 / 255.0f)};

    rt_->BeginDraw();
    rt_->SetTransform(D2D1::Matrix3x2F::Scale(s_, s_));
    rt_->Clear(p.bg);

    ComPtr<ID2D1SolidColorBrush> text, hover, line, accent;
    rt_->CreateSolidColorBrush(p.text, text.GetAddressOf());
    rt_->CreateSolidColorBrush(p.hover, hover.GetAddressOf());
    rt_->CreateSolidColorBrush(p.line, line.GetAddressOf());
    rt_->CreateSolidColorBrush(p.accent, accent.GetAddressOf());

    for (int i = 0; i < int(items_.size()); ++i) {
        const auto& it = items_[i];
        const float top = tops_[i];
        if (it.separator) {
            const float y = top + kSepH / 2;
            rt_->DrawLine(D2D1::Point2F(12, y), D2D1::Point2F(W_ - 12, y), line.Get(), 1.0f);
            continue;
        }
        if (i == hover_)
            rt_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(6, top + 3, W_ - 6, top + kRowH - 3), 6, 6),
                                      hover.Get());

        if (it.checked) {
            // 左侧勾：两段线，颜色跟随主题的强调色
            const float cx = 12, cy = top + kRowH / 2;
            rt_->DrawLine(D2D1::Point2F(cx - 3, cy + 0.2f), D2D1::Point2F(cx - 1, cy + 2.6f), accent.Get(), 1.6f);
            rt_->DrawLine(D2D1::Point2F(cx - 1, cy + 2.6f), D2D1::Point2F(cx + 3.6f, cy - 2.8f), accent.Get(), 1.6f);
        }

        ComPtr<IDWriteTextLayout> layout;
        const UINT len = UINT(wcslen(it.text));
        if (SUCCEEDED(dwrite_->CreateTextLayout(it.text, len, fmt_.Get(), W_ - kTextX - 8, kRowH, layout.GetAddressOf())) &&
            layout)
            rt_->DrawTextLayout(D2D1::Point2F(kTextX, top), layout.Get(), text.Get());
    }

    const HRESULT hr = rt_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        rt_.Reset();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

int MenuWin::At(float x, float y) const
{
    if (x < 0 || x > W_)
        return -1;
    for (int i = 0; i < int(items_.size()); ++i) {
        if (items_[i].separator)
            continue;
        if (y >= tops_[i] && y < tops_[i] + kRowH)
            return i;
    }
    return -1;
}

void MenuWin::Move(int dir)
{
    const int n = int(items_.size());
    int i = hover_;
    for (int step = 0; step < n; ++step) {
        i = (i + dir + n) % n;
        if (!items_[i].separator) {
            hover_ = i;
            InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
    }
}

void MenuWin::Close(UINT result)
{
    if (!running_)
        return;
    result_ = result;
    running_ = false;
    if (hwnd_ && IsWindow(hwnd_))
        DestroyWindow(hwnd_);
}

LRESULT CALLBACK MenuWin::Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    MenuWin* self = nullptr;
    if (msg == WM_NCCREATE) {
        self = static_cast<MenuWin*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        // CreateWindowExW 还没返回，self->hwnd_ 要在这里补上，否则下面 default 分支拿到的是空句柄
        if (self)
            self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<MenuWin*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (!self)
        return DefWindowProcW(hwnd, msg, wp, lp);
    if (msg == WM_NCCREATE)
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    return self->Handle(msg, wp, lp);
}

LRESULT MenuWin::Handle(UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd_, &ps);
        Paint();
        EndPaint(hwnd_, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_MOUSEMOVE: {
        const float x = float(GET_X_LPARAM(lp)) / s_, y = float(GET_Y_LPARAM(lp)) / s_;
        const int hit = At(x, y);
        if (hit != hover_) {
            hover_ = hit;
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        if (!tracking_) {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd_, 0};
            TrackMouseEvent(&tme);
            tracking_ = true;
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        tracking_ = false;
        if (hover_ != -1) {
            hover_ = -1;
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
    case WM_LBUTTONUP: {
        const float x = float(GET_X_LPARAM(lp)) / s_, y = float(GET_Y_LPARAM(lp)) / s_;
        const int hit = At(x, y);
        Close(hit >= 0 ? items_[hit].id : 0);
        return 0;
    }
    case WM_RBUTTONUP:
        Close(0); // 在菜单上点右键 = 取消
        return 0;
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE)
            Close(0);
        else if (wp == VK_UP)
            Move(-1);
        else if (wp == VK_DOWN)
            Move(1);
        else if (wp == VK_RETURN || wp == VK_SPACE) {
            if (hover_ >= 0 && hover_ < int(items_.size()))
                Close(items_[hover_].id);
        }
        return 0;
    case WM_ACTIVATE:
        // 点到别处就关（和系统菜单一致）。要再核一次前台窗口，否则刚 ShowWindow 时
        // 系统推进来的那次 WA_INACTIVE 会把菜单瞬间关掉。
        if (LOWORD(wp) == WA_INACTIVE && GetForegroundWindow() != hwnd_)
            Close(0);
        return 0;
    case WM_DESTROY:
        rt_.Reset();
        hwnd_ = nullptr;
        running_ = false;
        return 0;
    default:
        return DefWindowProcW(hwnd_, msg, wp, lp);
    }
}

} // namespace

UINT ShowTrayMenu(HWND owner, const std::vector<TrayMenuItem>& items, POINT pt)
{
    auto* w = new MenuWin();
    if (!w->Create(items, pt, owner)) {
        delete w;
        Log(L"menu: 创建失败");
        return 0;
    }
    const UINT id = w->Run(); // Run 内部 delete this
    Log(L"menu: 选择 %u", id);
    return id;
}

} // namespace wcn
