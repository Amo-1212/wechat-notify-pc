// 调试用：定位面板窗口，按面板内 DIP 坐标点鼠标。
// 用法：
//   panel.exe info                 打印窗口矩形与 DPI 缩放
//   panel.exe click <xDIP> <yDIP>  在面板内 (xDIP, yDIP) 处点一下（真实鼠标）
//   panel.exe move  <xDIP> <yDIP>  只移动指针（触发悬停）
//   panel.exe post  <xDIP> <yDIP> [class]
//                                  直接给窗口投递 WM_MOUSEMOVE/DOWN/UP（不动真实指针，不抢用户鼠标）
#include <windows.h>
#include <cstdio>
#include <cstdlib>

int main(int argc, char** argv)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // 中文参数走宽字符命令行（main 的 argv 是 ACP 编码的，会乱码）
    int wargc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);

    if (wargc >= 2 && lstrcmpW(wargv[1], L"editinfo") == 0) {
        HWND panel = FindWindowW(L"WcnPanel", nullptr);
        HWND edit = panel ? FindWindowExW(panel, nullptr, L"EDIT", nullptr) : nullptr;
        if (!edit) {
            printf("no edit\n");
            return 1;
        }
        RECT r{};
        GetWindowRect(edit, &r);
        wchar_t buf[256]{};
        GetWindowTextW(edit, buf, 256);
        printf("edit rect=%ld,%ld,%ld,%ld vis=%d focus=%d text=[%ls]\n", r.left, r.top, r.right, r.bottom,
               int(IsWindowVisible(edit)), int(GetFocus() == edit), buf);
        return 0;
    }

    // panel.exe front  把面板临时提到前台（面板已不 TOPMOST，真实点击/截图前先 front）
    if (wargc >= 2 && lstrcmpW(wargv[1], L"front") == 0) {
        HWND panel = FindWindowW(L"WcnPanel", nullptr);
        if (!panel) {
            printf("no panel\n");
            return 1;
        }
        SetWindowPos(panel, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        SetWindowPos(panel, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        SetForegroundWindow(panel);
        printf("fronted\n");
        return 0;
    }

    if (wargc >= 3 && lstrcmpW(wargv[1], L"editchars") == 0) {
        // 往面板里的 EDIT 子窗口发 WM_CHAR（真实键盘输入走焦点，PostMessage 走不了这条路）
        HWND panel = FindWindowW(L"WcnPanel", nullptr);
        HWND edit = panel ? FindWindowExW(panel, nullptr, L"EDIT", nullptr) : nullptr;
        if (!edit) {
            printf("no edit\n");
            return 1;
        }
        for (const wchar_t* p = wargv[2]; *p; ++p)
            SendMessageW(edit, WM_CHAR, WPARAM(*p), 0);
        printf("editchars sent\n");
        return 0;
    }

    if (wargc >= 3 && lstrcmpW(wargv[1], L"chars") == 0) {
        // 往面板窗口发 WM_CHAR（自绘数字框走的是这条路，不是 EDIT 子窗口）
        HWND panel = FindWindowW(L"WcnPanel", nullptr);
        if (!panel) {
            printf("no panel\n");
            return 1;
        }
        for (const wchar_t* p = wargv[2]; *p; ++p)
            PostMessageW(panel, WM_CHAR, WPARAM(*p), 0);
        printf("chars sent\n");
        return 0;
    }

    if (wargc >= 3 && lstrcmpW(wargv[1], L"pkey") == 0) {
        // 往面板窗口发按键（自绘输入框用，和 chars 配对）
        HWND panel = FindWindowW(L"WcnPanel", nullptr);
        if (!panel) {
            printf("no panel\n");
            return 1;
        }
        PostMessageW(panel, WM_KEYDOWN, WPARAM(_wtoi(wargv[2])), 0);
        PostMessageW(panel, WM_KEYUP, WPARAM(_wtoi(wargv[2])), 0);
        printf("pkey sent\n");
        return 0;
    }

    if (wargc >= 3 && lstrcmpW(wargv[1], L"key") == 0) {
        HWND panel = FindWindowW(L"WcnPanel", nullptr);
        HWND edit = panel ? FindWindowExW(panel, nullptr, L"EDIT", nullptr) : nullptr;
        if (!edit) {
            printf("no edit\n");
            return 1;
        }
        PostMessageW(edit, WM_KEYDOWN, WPARAM(_wtoi(wargv[2])), 0);
        PostMessageW(edit, WM_KEYUP, WPARAM(_wtoi(wargv[2])), 0);
        printf("key sent\n");
        return 0;
    }

    if (wargc >= 2 && lstrcmpW(wargv[1], L"list") == 0) {
        EnumWindows(
            [](HWND h, LPARAM) -> BOOL {
                wchar_t cls[64]{};
                GetClassNameW(h, cls, 64);
                if (lstrcmpW(cls, L"WcnCard") != 0 && lstrcmpW(cls, L"WcnPanel") != 0)
                    return TRUE;
                RECT rr{};
                GetWindowRect(h, &rr);
                printf("%ls %ld,%ld,%ld,%ld vis=%d\n", cls, rr.left, rr.top, rr.right, rr.bottom,
                       int(IsWindowVisible(h)));
                return TRUE;
            },
            0);
        return 0;
    }

    if (wargc >= 2 && lstrcmpW(wargv[1], L"rect") == 0) {
        HWND h = FindWindowW(wargc >= 3 ? wargv[2] : L"WcnPanel", nullptr);
        if (!h) {
            printf("no window\n");
            return 1;
        }
        RECT rr{};
        GetWindowRect(h, &rr);
        printf("rect=%ld,%ld,%ld,%ld\n", rr.left, rr.top, rr.right, rr.bottom);
        return 0;
    }

    if (wargc >= 3 && lstrcmpW(wargv[1], L"text") == 0) {
        HWND panel = FindWindowW(L"WcnPanel", nullptr);
        HWND edit = panel ? FindWindowExW(panel, nullptr, L"EDIT", nullptr) : nullptr;
        if (!edit) {
            printf("no edit\n");
            return 1;
        }
        SendMessageW(edit, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(wargv[2]));
        printf("text set\n");
        return 0;
    }

    // drag 自带 4 个坐标参数（argc=5），先排除掉，别被下面「argc>=5 → 卡片窗口」的判断误吞
    const bool card = argc >= 5 && lstrcmpA(argv[1], "drag") != 0 && lstrcmpA(argv[1], "wheel") != 0; // 4 参命令除外，否则按卡片窗口找
    HWND hwnd = FindWindowW(card ? L"WcnCard" : L"WcnPanel", nullptr);
    if (!hwnd) {
        printf("no window\n");
        return 1;
    }
    RECT r{};
    GetWindowRect(hwnd, &r);
    const int w = r.right - r.left, h = r.bottom - r.top;
    // DPI 缩放：窗口物理宽 = DIP 宽 × 缩放比。设置页 DIP 宽 310（原来是 340），别写死。
    UINT dpi = 96;
    {
        using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
        if (HMODULE u = GetModuleHandleW(L"user32.dll")) {
            if (auto fn = reinterpret_cast<GetDpiForWindowFn>(
                    reinterpret_cast<void*>(GetProcAddress(u, "GetDpiForWindow"))))
                dpi = fn(hwnd);
        }
    }
    // 本机 100% 缩放：窗口 rect 就是 DIP 尺寸。工具进程的 DPI 感知不可靠（GetDpiForWindow 常返回怪值），
    // 所以直接按 1:1 换算；换到非 100% 的机器上再按 GetWindowRect 与设计宽的比例算。
    const double s = card ? 1.0 : 1.0;
    printf("hwnd=%p rect=%ld,%ld,%ld,%ld size=%dx%d scale=%.2f\n", (void*)hwnd, r.left, r.top, r.right, r.bottom, w, h, s);
    if (argc < 4)
        return 0;

    const char* cmd = argv[1];
    const int cx = int(std::atof(argv[2]) * s);
    const int cy = int(std::atof(argv[3]) * s);

    if (lstrcmpA(cmd, "drag") == 0) {
        // drag <x1> <y1> <x2> <y2>：真实鼠标按住左键拖动（滚动条拖动测试用）
        if (argc < 6) {
            printf("usage: panel.exe drag x1 y1 x2 y2\n");
            return 1;
        }
        const int x1 = r.left + int(std::atof(argv[2]) * s), y1 = r.top + int(std::atof(argv[3]) * s);
        const int x2 = r.left + int(std::atof(argv[4]) * s), y2 = r.top + int(std::atof(argv[5]) * s);
        SetCursorPos(x1, y1);
        Sleep(120);
        mouse_event(MOUSEEVENTF_LEFTDOWN, 0, 0, 0, 0);
        Sleep(120);
        const int steps = 24;
        for (int i = 1; i <= steps; ++i) {
            SetCursorPos(x1 + (x2 - x1) * i / steps, y1 + (y2 - y1) * i / steps);
            Sleep(16);
        }
        Sleep(120);
        mouse_event(MOUSEEVENTF_LEFTUP, 0, 0, 0, 0);
        printf("drag %d,%d -> %d,%d\n", x1, y1, x2, y2);
        return 0;
    }

    if (lstrcmpA(cmd, "wheel") == 0) {
        // wheel <xDIP> <yDIP> <delta> [ctrl]：向面板发 WM_MOUSEWHEEL（lParam 按屏幕坐标）
        const int delta = int(std::atof(argv[4]));
        const bool ctrl = argc >= 6 && lstrcmpA(argv[5], "ctrl") == 0;
        const POINT pt{r.left + cx, r.top + cy};
        const WPARAM wp = MAKEWPARAM(ctrl ? MK_CONTROL : 0, WORD(delta < 0 ? -delta : delta)
                                      | (delta < 0 ? 0x8000u : 0u));
        PostMessageW(hwnd, WM_MOUSEWHEEL, wp, MAKELPARAM(pt.x, pt.y));
        printf("wheel %d,%d delta=%d ctrl=%d\n", cx, cy, delta, int(ctrl));
        return 0;
    }
    if (lstrcmpA(cmd, "post") == 0) {
        const LPARAM at = MAKELPARAM(cx, cy);
        PostMessageW(hwnd, WM_MOUSEMOVE, 0, at);
        PostMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, at);
        PostMessageW(hwnd, WM_LBUTTONUP, 0, at);
        printf("post %d,%d %s\n", cx, cy, card ? "card" : "panel");
        return 0;
    }
    if (lstrcmpA(cmd, "hover") == 0 || lstrcmpA(cmd, "leave") == 0) {
        const bool hov = cmd[0] == 'h';
        PostMessageW(hwnd, hov ? WM_MOUSEMOVE : WM_MOUSELEAVE, 0, MAKELPARAM(cx, cy));
        printf("%s %d,%d %s\n", hov ? "hover" : "leave", cx, cy, card ? "card" : "panel");
        return 0;
    }

    const int x = r.left + cx;
    const int y = r.top + cy;
    SetCursorPos(x, y);
    if (lstrcmpA(cmd, "click") == 0) {
        Sleep(80);
        mouse_event(MOUSEEVENTF_LEFTDOWN, 0, 0, 0, 0);
        Sleep(60);
        mouse_event(MOUSEEVENTF_LEFTUP, 0, 0, 0, 0);
        printf("click %d,%d\n", x, y);
    } else {
        printf("move %d,%d\n", x, y);
    }
    return 0;
}
