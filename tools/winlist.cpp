// 列出顶层窗口：无参 = Wcn* 窗口；带参数 = QWindowIcon 窗口（微信主窗/独立聊天窗）
#include <windows.h>
#include <cstdio>
static FILE* f;
static int g_argc = 0;
static void Out(const char* s) { fputs(s, stdout); if (f) fputs(s, f); }
static void OutW(const wchar_t* s) { char b[1024]; WideCharToMultiByte(CP_UTF8, 0, s, -1, b, sizeof b, nullptr, nullptr); Out(b); }
static BOOL CALLBACK cb(HWND h, LPARAM) {
    wchar_t cls[96]{}; GetClassNameW(h, cls, 96);
    if (g_argc > 1 ? !wcsstr(cls, L"QWindowIcon") : !wcsstr(cls, L"Wcn")) return TRUE;
    wchar_t ttl[256]{}; GetWindowTextW(h, ttl, 256);
    RECT rc{}; GetWindowRect(h, &rc);
    wchar_t line[512]; swprintf(line, 512, L"%p vis=%d (%ld,%ld)-(%ld,%ld) %s\n", h, IsWindowVisible(h) ? 1 : 0, rc.left, rc.top, rc.right, rc.bottom, ttl);
    OutW(line);
    return TRUE;
}
int main(int argc, char**) { g_argc = argc; f = _wfopen(L"winlist.txt", L"wb"); EnumWindows(cb, 0); if (f) fclose(f); return 0; }
