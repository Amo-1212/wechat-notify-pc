// 调试用：全屏（或指定区域）截图保存为 PNG（GDI BitBlt + WIC）
// 用法：shot.exe out.png [x y w h]
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdlib>

static void Capture(const wchar_t* out, int x, int y, int w, int h)
{
    using Microsoft::WRL::ComPtr;
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateCompatibleBitmap(screen, w, h);
    HGDIOBJ old = SelectObject(mem, bmp);
    BitBlt(mem, 0, 0, w, h, screen, x, y, SRCCOPY | CAPTUREBLT);
    SelectObject(mem, old);

    ComPtr<IWICImagingFactory> wic;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.GetAddressOf()));
    ComPtr<IWICBitmap> wb;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (wic && SUCCEEDED(wic->CreateStream(stream.GetAddressOf())) && SUCCEEDED(stream->InitializeFromFilename(out, GENERIC_WRITE)) &&
        SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, enc.GetAddressOf())) &&
        SUCCEEDED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
        SUCCEEDED(enc->CreateNewFrame(frame.GetAddressOf(), nullptr)) && SUCCEEDED(frame->Initialize(nullptr))) {
        frame->SetSize(UINT(w), UINT(h));
        WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
        frame->SetPixelFormat(&fmt);
        if (SUCCEEDED(wic->CreateBitmapFromHBITMAP(bmp, nullptr, WICBitmapIgnoreAlpha, wb.GetAddressOf())) && wb)
            frame->WriteSource(wb.Get(), nullptr);
        frame->Commit();
        enc->Commit();
    }
    wb.Reset();
    frame.Reset();
    enc.Reset();
    stream.Reset();
    wic.Reset();

    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
}

int wmain(int argc, wchar_t** argv)
{
    const wchar_t* out = argc > 1 ? argv[1] : L"shot.png";
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (argc >= 6) {
        Capture(out, _wtoi(argv[2]), _wtoi(argv[3]), _wtoi(argv[4]), _wtoi(argv[5]));
    } else {
        Capture(out, GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
                GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN));
    }
    CoUninitialize();
    return 0;
}
