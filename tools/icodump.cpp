// 开发用：把 exe 里所有 RT_GROUP_ICON 及各尺寸渲染成 BMP，确认资源管理器会拿到什么图。
// 用法：icodump.exe <exe路径> <输出目录>
#include <windows.h>
#include <cstdio>

#pragma pack(push, 1)
struct GRPICONDIR {
    WORD reserved, type, count;
};
struct GRPICONDIRENTRY {
    BYTE w, h, cc, reserved;
    WORD planes, bitCount;
    DWORD bytes;
    WORD id;
};
#pragma pack(pop)

static bool SaveDib(const wchar_t* path, int size, HICON ic)
{
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = size;
    bi.bmiHeader.biHeight = -size; // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC screen = GetDC(nullptr);
    HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HDC dc = CreateCompatibleDC(screen);
    ReleaseDC(nullptr, screen);
    if (!bmp || !bits || !dc)
        return false;
    // 白底，方便肉眼看清形状
    auto* px = static_cast<DWORD*>(bits);
    for (int i = 0; i < size * size; ++i)
        px[i] = 0xFFFFFFFF;
    HGDIOBJ old = SelectObject(dc, bmp);
    DrawIconEx(dc, 0, 0, ic, size, size, 0, nullptr, DI_NORMAL);
    SelectObject(dc, old);
    DeleteDC(dc);

    BITMAPFILEHEADER fh{};
    const DWORD imgBytes = DWORD(size * size * 4);
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    fh.bfSize = fh.bfOffBits + imgBytes;
    BITMAPINFOHEADER ih = bi.bmiHeader;
    ih.biHeight = size; // bottom-up 存储
    FILE* f = nullptr;
    _wfopen_s(&f, path, L"wb");
    if (!f)
        return false;
    BITMAPINFOHEADER ihOut = ih;
    fwrite(&fh, sizeof(fh), 1, f);
    fwrite(&ihOut, sizeof(ihOut), 1, f);
    // 源是 top-down，BMP 要 bottom-up：逐行倒着写
    const auto* row = static_cast<const BYTE*>(bits);
    const int stride = size * 4;
    for (int y = size - 1; y >= 0; --y)
        fwrite(row + y * stride, stride, 1, f);
    fclose(f);
    DeleteObject(bmp);
    return true;
}

int wmain(int argc, wchar_t** argv)
{
    if (argc < 3) {
        wprintf(L"usage: icodump.exe <exe> <outdir>\n");
        return 1;
    }
    HMODULE mod = LoadLibraryExW(argv[1], nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE | LOAD_LIBRARY_AS_DATAFILE);
    if (!mod) {
        wprintf(L"load failed %lu\n", GetLastError());
        return 1;
    }
    struct Ctx {
        HMODULE mod;
        const wchar_t* dir;
        int n;
    } ctx{mod, argv[2], 0};

    EnumResourceNamesW(
        mod, RT_GROUP_ICON,
        [](HMODULE m, LPCWSTR, LPWSTR name, LONG_PTR p) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(p);
            HRSRC res = FindResourceW(m, name, RT_GROUP_ICON);
            if (!res)
                return TRUE;
            HGLOBAL g = LoadResource(m, res);
            auto* grp = static_cast<const GRPICONDIR*>(LockResource(g));
            if (!grp)
                return TRUE;
            wprintf(L"group id=%lu count=%u\n", DWORD(ULONG_PTR(name)), grp->count);
            auto* e = reinterpret_cast<const GRPICONDIRENTRY*>(grp + 1);
            for (int i = 0; i < grp->count; ++i) {
                const int w = e[i].w ? e[i].w : 256;
                wprintf(L"   %3dx%-3d %2ubpp id=%u %luB\n", w, e[i].h ? e[i].h : 256, e[i].bitCount, e[i].id,
                        e[i].bytes);
                // 按该档真实尺寸加载（LR_DEFAULTCOLOR），渲染出来
                HICON ic = static_cast<HICON>(LoadImageW(m, MAKEINTRESOURCEW(e[i].id), IMAGE_ICON, w, w, 0));
                if (!ic)
                    continue;
                wchar_t path[MAX_PATH];
                swprintf_s(path, L"%s\\exe_%d.bmp", c->dir, w);
                if (SaveDib(path, w, ic))
                    wprintf(L"        -> %s\n", path);
                DestroyIcon(ic);
                ++c->n;
            }
            return TRUE;
        },
        reinterpret_cast<LONG_PTR>(&ctx));

    // 顺手看一眼：LoadImage 用组 id 取 256 会拿到哪一档
    // 数据文件方式拿不到 HICON，改用 PrivateExtractIconsW（Explorer 走的就是这套）
    const int probe[6] = {16, 24, 32, 48, 64, 256};
    for (int k = 0; k < 6; ++k) {
        const int want = probe[k];
        HICON ic = nullptr;
        UINT got = PrivateExtractIconsW(argv[1], 0, want, want, &ic, nullptr, 1, 0);
        wprintf(L"explorer @%dpx -> %s (%u)\n", want, ic ? L"ok" : L"null", got);
        if (!ic)
            continue;
        wchar_t path[MAX_PATH];
        swprintf_s(path, L"%s\\shell_%d.bmp", argv[2], want);
        if (SaveDib(path, want, ic))
            wprintf(L"        -> %s\n", path);
        DestroyIcon(ic);
    }
    wprintf(L"dumped %d\n", ctx.n);
    FreeLibrary(mod);
    return 0;
}
