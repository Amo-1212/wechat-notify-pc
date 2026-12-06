// 调试用：PrintWindow 抓微信窗口内容，验证「微信 4.x 能不能被后台截图」。
// 用法：grab.exe list              列出微信进程的顶层窗口（类名/尺寸/可见）
//      grab.exe save <hwnd十进制> <out.png>   PrintWindow 整窗抓图
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <tlhelp32.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

static bool IsWeixinPid(DWORD pid)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return false;
    PROCESSENTRY32W pe{sizeof(pe)};
    bool hit = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (pe.th32ProcessID == pid) {
            hit = _wcsicmp(pe.szExeFile, L"Weixin.exe") == 0 || _wcsicmp(pe.szExeFile, L"WeChat.exe") == 0;
            break;
        }
    }
    CloseHandle(snap);
    return hit;
}

static void List()
{
    EnumWindows(
        [](HWND h, LPARAM) -> BOOL {
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            if (!IsWeixinPid(pid))
                return TRUE;
            wchar_t cls[128]{}, title[128]{};
            GetClassNameW(h, cls, 128);
            GetWindowTextW(h, title, 128);
            RECT r{};
            GetWindowRect(h, &r);
            printf("hwnd=%llu %dx%d at(%ld,%ld) vis=%d min=%d cls=%ls title=%ls\n",
                   (unsigned long long)(uintptr_t)h, int(r.right - r.left), int(r.bottom - r.top), r.left, r.top,
                   int(IsWindowVisible(h)), int(IsIconic(h)), cls, title);
            return TRUE;
        },
        0);
}

static bool SavePng(HBITMAP bmp, int w, int h, const wchar_t* out)
{
    ComPtr<IWICImagingFactory> wic;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.GetAddressOf()));
    ComPtr<IWICBitmap> wb;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (!wic || FAILED(wic->CreateStream(stream.GetAddressOf())) || FAILED(stream->InitializeFromFilename(out, GENERIC_WRITE)) ||
        FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, enc.GetAddressOf())) ||
        FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(enc->CreateNewFrame(frame.GetAddressOf(), nullptr)) || FAILED(frame->Initialize(nullptr)))
        return false;
    frame->SetSize(UINT(w), UINT(h));
    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
    frame->SetPixelFormat(&fmt);
    if (FAILED(wic->CreateBitmapFromHBITMAP(bmp, nullptr, WICBitmapIgnoreAlpha, wb.GetAddressOf())) || !wb)
        return false;
    frame->WriteSource(wb.Get(), nullptr);
    frame->Commit();
    enc->Commit();
    return true;
}

int main(int argc, char** argv)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (argc < 2) {
        printf("usage: grab.exe list | save <hwnd> <out.png> [x y w h]\n");
        return 1;
    }
    if (strcmp(argv[1], "list") == 0) {
        List();
        return 0;
    }
    if (argc >= 3 && strcmp(argv[1], "restore") == 0) {
        HWND h = (HWND)(uintptr_t)_strtoui64(argv[2], nullptr, 10);
        ShowWindow(h, SW_RESTORE);
        SetForegroundWindow(h);
        RECT r{};
        GetWindowRect(h, &r);
        printf("restored %dx%d at(%ld,%ld) min=%d\n", int(r.right - r.left), int(r.bottom - r.top), r.left, r.top,
               int(IsIconic(h)));
        return 0;
    }
    if (strcmp(argv[1], "listall") == 0) {
        EnumWindows(
            [](HWND h, LPARAM) -> BOOL {
                if (!IsWindowVisible(h))
                    return TRUE;
                wchar_t cls[128]{}, title[160]{};
                GetClassNameW(h, cls, 128);
                GetWindowTextW(h, title, 160);
                DWORD pid = 0;
                GetWindowThreadProcessId(h, &pid);
                if (title[0] == 0)
                    return TRUE;
                printf("hwnd=%llu pid=%lu cls=%ls title=%ls\n", (unsigned long long)(uintptr_t)h, pid, cls, title);
                return TRUE;
            },
            0);
        return 0;
    }
    if (argc >= 3 && strcmp(argv[1], "close") == 0) {
        PostMessageW((HWND)(uintptr_t)_strtoui64(argv[2], nullptr, 10), WM_CLOSE, 0, 0);
        printf("closed\n");
        return 0;
    }
    if (argc >= 3 && (strcmp(argv[1], "top") == 0 || strcmp(argv[1], "normal") == 0)) {
        HWND h = (HWND)(uintptr_t)_strtoui64(argv[2], nullptr, 10);
        SetWindowPos(h, strcmp(argv[1], "top") == 0 ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        printf("%s done\n", argv[1]);
        return 0;
    }
    if (argc >= 3 && strcmp(argv[1], "min") == 0) {
        ShowWindow((HWND)(uintptr_t)_strtoui64(argv[2], nullptr, 10), SW_MINIMIZE);
        printf("minimized\n");
        return 0;
    }
    if (argc >= 4 && strcmp(argv[1], "save") == 0) {
        HWND h = (HWND)(uintptr_t)_strtoui64(argv[2], nullptr, 10);
        RECT r{};
        GetWindowRect(h, &r);
        int w = int(r.right - r.left), ht = int(r.bottom - r.top);
        int cx = 0, cy = 0, cw = w, ch = ht;
        if (argc >= 9) {
            cx = atoi(argv[4]);
            cy = atoi(argv[5]);
            cw = atoi(argv[6]);
            ch = atoi(argv[7]);
        }
        HDC screen = GetDC(nullptr);
        HDC mem = CreateCompatibleDC(screen);
        HBITMAP bmp = CreateCompatibleBitmap(screen, w, ht);
        HGDIOBJ old = SelectObject(mem, bmp);
        const BOOL ok = PrintWindow(h, mem, 2 /*PW_RENDERFULLCONTENT*/);
        SelectObject(mem, old);
        printf("PrintWindow=%d size=%dx%d\n", int(ok), w, ht);

        // 从整窗图里裁出目标区域，再存盘
        HDC mem2 = CreateCompatibleDC(screen);
        HBITMAP out = CreateCompatibleBitmap(screen, cw, ch);
        HGDIOBJ old2 = SelectObject(mem2, out);
        BitBlt(mem2, 0, 0, cw, ch, mem, cx, cy, SRCCOPY);
        SelectObject(mem2, old2);
        wchar_t wide[512]{};
        MultiByteToWideChar(CP_UTF8, 0, argv[3], -1, wide, 512);
        printf("save=%d\n", int(SavePng(out, cw, ch, wide)));
        DeleteObject(bmp);
        DeleteObject(out);
        DeleteDC(mem);
        DeleteDC(mem2);
        ReleaseDC(nullptr, screen);
        return 0;
    }
    return 1;
}
