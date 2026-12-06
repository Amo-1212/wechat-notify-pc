// WeChatA11y —— 独立的无障碍读取控件小工具（方案1）
//
// 只做一件事：设置 / 还原系统的 SPI_SETSCREENREADER 标志。
// 微信 4.x 默认只暴露「瘦身 UIA 树」，检测到系统屏幕阅读器标志时才加载
// 完整 Provider（无障碍树）。这里不启动讲述人进程，只设置同一个标志，
// 让 WeChatNotify 等外部 UIA 程序能读到微信控件。
//
// 已知特性：
//   - 标志必须在微信启动之前设置，微信已开着时要重启微信才生效；
//   - 标志不会跨重启保存（讲述人每次开机也是自己再设一遍），
//     所以提供「开机自动开启」：写 HKCU Run 键，登录后静默设置一次。
//
// 用法：
//   WeChatA11y.exe             打开窗口（开关 + 开机自启）
//   WeChatA11y.exe --silent    静默开启标志后退出（给开机自启用）
//   WeChatA11y.exe --on|--off  设置后退出
//   WeChatA11y.exe --status    弹窗显示当前状态

#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <string>

#ifndef SPI_GETSCREENREADER
#define SPI_GETSCREENREADER 0x0046
#endif
#ifndef SPI_SETSCREENREADER
#define SPI_SETSCREENREADER 0x0047
#endif

namespace {

constexpr wchar_t kRunKeyName[] = L"WeChatA11y";
constexpr wchar_t kWindowTitle[] = L"微信无障碍读取助手";

HWND g_status = nullptr;   // 标志状态
HWND g_wechat = nullptr;   // 微信运行状态
HWND g_button = nullptr;   // 开关按钮
HWND g_check = nullptr;    // 开机自启
HWND g_note = nullptr;     // 底部说明（灰字）

HFONT g_font = nullptr;
HFONT g_fontBig = nullptr;
HFONT g_fontSmall = nullptr;

bool ScreenReaderFlag()
{
    BOOL on = FALSE;
    return SystemParametersInfoW(SPI_GETSCREENREADER, 0, &on, 0) && on;
}

bool SetScreenReaderFlag(bool on)
{
    return SystemParametersInfoW(SPI_SETSCREENREADER, on ? TRUE : FALSE, nullptr, SPIF_SENDCHANGE) != 0;
}

std::wstring ExePath()
{
    wchar_t buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return buf;
}

bool WeChatRunning()
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (_wcsicmp(pe.szExeFile, L"WeChat.exe") == 0 ||   // 微信 3.x
            _wcsicmp(pe.szExeFile, L"Weixin.exe") == 0) {   // 微信 4.x
            found = true;
            break;
        }
    }
    CloseHandle(snap);
    return found;
}

bool RunKeyEnabled()
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                      0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
        return false;
    DWORD type = 0, cb = 0;
    const bool on = RegQueryValueExW(key, kRunKeyName, nullptr, &type, nullptr, &cb) == ERROR_SUCCESS;
    RegCloseKey(key);
    return on;
}

void SetRunKey(bool enable)
{
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                        0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
        return;
    if (enable) {
        const std::wstring v = L"\"" + ExePath() + L"\" --silent";
        RegSetValueExW(key, kRunKeyName, 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(v.c_str()), DWORD((v.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(key, kRunKeyName);
    }
    RegCloseKey(key);
}

void RefreshUI()
{
    const bool on = ScreenReaderFlag();
    SetWindowTextW(g_status, ((L"屏幕阅读器标志：") + std::wstring(on ? L"已开启" : L"未开启")).c_str());    SetWindowTextW(g_button, on ? L"关闭标志" : L"开启标志");
    SetWindowTextW(g_wechat, WeChatRunning()
        ? L"微信正在运行 —— 需重启微信才能生效"
        : L"微信未运行 —— 启动微信即生效");
    SendMessageW(g_check, BM_SETCHECK, RunKeyEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);
}

LRESULT CALLBACK WndProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE: {
        const UINT dpi = GetDpiForSystem();
        const int s = dpi / 96;
        const int x = 16 * s, w = 328 * s;
        g_fontBig = CreateFontW(-MulDiv(15, (int)dpi, 72), 0, 0, 0, FW_BOLD, 0, 0, 0,
                                DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
        g_font = CreateFontW(-MulDiv(12, (int)dpi, 72), 0, 0, 0, FW_NORMAL, 0, 0, 0,
                             DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
        g_fontSmall = CreateFontW(-MulDiv(10, (int)dpi, 72), 0, 0, 0, FW_NORMAL, 0, 0, 0,
                                  DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");

        CreateWindowW(L"STATIC", kWindowTitle,
                      WS_CHILD | WS_VISIBLE, x, 14 * s, w, 26 * s, wnd, nullptr, nullptr, nullptr);
        g_status = CreateWindowW(L"STATIC", L"",
                                 WS_CHILD | WS_VISIBLE, x, 48 * s, w, 20 * s, wnd, (HMENU)101, nullptr, nullptr);
        g_wechat = CreateWindowW(L"STATIC", L"",
                                 WS_CHILD | WS_VISIBLE, x, 72 * s, w, 20 * s, wnd, (HMENU)102, nullptr, nullptr);
        g_button = CreateWindowW(L"BUTTON", L"开启标志",
                                 WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                 x, 104 * s, 120 * s, 32 * s, wnd, (HMENU)103, nullptr, nullptr);
        g_check = CreateWindowW(L"BUTTON", L"开机自动开启（登录后静默设置）",
                                WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                x, 148 * s, w, 24 * s, wnd, (HMENU)104, nullptr, nullptr);
        g_note = CreateWindowW(L"STATIC",
                               L"说明：微信 4.x 检测到此标志才加载完整 UIA 树（无障碍树），\r\n"
                               L"标志需在微信启动前设置；重启电脑后会丢失，勾选自启可自动恢复。",
                               WS_CHILD | WS_VISIBLE, x, 182 * s, w, 44 * s, wnd, (HMENU)105, nullptr, nullptr);

        for (HWND h : {g_status, g_wechat, g_button, g_check, g_note})
            SendMessageW(h, WM_SETFONT, (WPARAM)g_font, TRUE);
        SendMessageW(g_status, WM_SETFONT, (WPARAM)g_fontSmall, FALSE); // 灰字说明用小号字
        RefreshUI();
        return 0;
    }
    case WM_COMMAND: {
        const int id = LOWORD(wp);
        if (id == 103) { // 开关按钮
            if (SetScreenReaderFlag(!ScreenReaderFlag()))
                RefreshUI();
            else
                MessageBoxW(wnd, L"设置标志失败，请重试。", kWindowTitle, MB_ICONWARNING);
        } else if (id == 104 && HIWORD(wp) == BN_CLICKED) {
            SetRunKey(SendMessageW(g_check, BM_GETCHECK, 0, 0) == BST_CHECKED);
            RefreshUI();
        }
        return 0;
    }
    case WM_CTLCOLORSTATIC: {
        const HWND from = (HWND)lp;
        // 灰字：微信运行状态、底部说明
        if (from == g_wechat || from == g_note) {
            SetTextColor((HDC)wp, RGB(140, 140, 140));
            SetBkMode((HDC)wp, TRANSPARENT);
            return (LRESULT)GetStockObject(HOLLOW_BRUSH);
        }
        SetBkMode((HDC)wp, TRANSPARENT);
        return (LRESULT)GetStockObject(HOLLOW_BRUSH);
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(wnd, msg, wp, lp);
}

int RunGUI()
{
    if (!SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_SYSTEM_AWARE))
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hbrBackground = (HBRUSH)GetStockObject(WHITE_BRUSH);
    wc.lpszClassName = L"WeChatA11yWnd";
    RegisterClassW(&wc);

    const UINT dpi = GetDpiForSystem();
    const int w = 360 * (dpi / 96), h = 260 * (dpi / 96);
    RECT r{ 0, 0, w, h };
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX), FALSE);
    const int ww = r.right - r.left, wh = r.bottom - r.top;

    HWND wnd = CreateWindowW(wc.lpszClassName, kWindowTitle,
                             (WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX)) | WS_VISIBLE,
                             CW_USEDEFAULT, CW_USEDEFAULT, ww, wh,
                             nullptr, nullptr, wc.hInstance, nullptr);
    (void)wnd;

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    return 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR cmd, int)
{
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(cmd ? cmd : L"", &argc);
    const bool silent = argc >= 2 && wcscmp(argv[1], L"--silent") == 0;
    const bool wantOn = argc >= 2 && wcscmp(argv[1], L"--on") == 0;
    const bool wantOff = argc >= 2 && wcscmp(argv[1], L"--off") == 0;
    const bool wantStatus = argc >= 2 && wcscmp(argv[1], L"--status") == 0;
    if (argv) LocalFree(argv);

    if (silent || wantOn) {
        if (!ScreenReaderFlag())
            SetScreenReaderFlag(true);
        return 0;
    }
    if (wantOff) {
        SetScreenReaderFlag(false);
        return 0;
    }
    if (wantStatus) {
        std::wstring t = std::wstring(L"屏幕阅读器标志：") + (ScreenReaderFlag() ? L"已开启" : L"未开启");
        t += WeChatRunning() ? L"\r\n微信正在运行（改标志后需重启微信）" : L"\r\n微信未运行";
        MessageBoxW(nullptr, t.c_str(), kWindowTitle, MB_ICONINFORMATION);
        return 0;
    }
    return RunGUI();
}
