#define INITGUID
#include "gpu_render.h"

#include "log.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <dwmapi.h>
#include <wincodec.h>

#include <winrt/base.h>
#include <winrt/windows.foundation.h>
#include <winrt/windows.graphics.capture.h>
#include <winrt/windows.graphics.directx.direct3d11.h>
#include <Windows.Graphics.Capture.Interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

using Microsoft::WRL::ComPtr;

namespace wcn {

namespace wr = winrt::Windows;
using namespace winrt::Windows::Graphics::Capture;
using namespace winrt::Windows::Graphics::DirectX;
using namespace winrt::Windows::Graphics::DirectX::Direct3D11;

struct GpuRenderer::ZOrderState {
    IDirect3DDevice device{nullptr};
};

struct GpuRenderer::WinCap {
    HWND hwnd = nullptr;
    RECT rc{};
    GraphicsCaptureItem item{nullptr};
    Direct3D11CaptureFramePool pool{nullptr};
    GraphicsCaptureSession session{nullptr};
    winrt::event_token frameToken{}, closedToken{};
    std::atomic<bool> arrived{false};
    std::atomic<bool> closed{false};
    ComPtr<ID3D11Texture2D> cache;
    ComPtr<ID2D1Bitmap1> bmp;
    ComPtr<ID3D11Texture2D> pendCache; // 窗口改大小后的新尺寸缓存：收到新尺寸帧才切换
    ComPtr<ID2D1Bitmap1> pendBmp;
    int pendW = 0, pendH = 0;
    bool hasFrame = false; // 至少收到过一帧，避免首次合成画未初始化的缓存
    int w = 0, h = 0;
    bool ok = false;
};

struct ZEnumCtx {
    RECT screen{};
    DWORD selfPid = 0;
    std::vector<std::pair<HWND, RECT>> wins;
};

// 只采最前面的这些窗口：被压在第 13 层之后的窗口屏幕上本就不可见。
constexpr size_t kZOrderMaxCaps = 12;

static BOOL CALLBACK ZEnumCb(HWND hwnd, LPARAM lp)
{
    auto* ctx = (ZEnumCtx*)lp;
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd))
        return TRUE;
    // DWM cloaked（后台 UWP、虚拟桌面隐藏窗口）：可见样式为真但实际不显示，采了会成黑块。
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked)
        return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == ctx->selfPid) // 排除本进程所有窗口（卡片 + 设置面板），天然防自拍
        return TRUE;
    wchar_t cls[128];
    GetClassNameW(hwnd, cls, 128);
    if (_wcsicmp(cls, L"Progman") == 0 || _wcsicmp(cls, L"WorkerW") == 0)
        return TRUE;
    RECT rc;
    GetWindowRect(hwnd, &rc);
    if (rc.left < -10000 || rc.top < -10000)
        return TRUE;
    if (rc.right - rc.left < 80 || rc.bottom - rc.top < 60)
        return TRUE;
    if (rc.right <= ctx->screen.left || rc.left >= ctx->screen.right ||
        rc.bottom <= ctx->screen.top || rc.top >= ctx->screen.bottom)
        return TRUE;
    ctx->wins.push_back({hwnd, rc});
    return TRUE;
}

static ComPtr<ID2D1Bitmap1> LoadWallpaperBitmap(ID2D1DeviceContext* dc)
{
    ComPtr<ID2D1Bitmap1> out;
    wchar_t path[MAX_PATH]{};
    if (!SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH, path, 0) || !path[0])
        return out;
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(wic.GetAddressOf()))))
        return out;
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(wic->CreateDecoderFromFilename(path, nullptr, GENERIC_READ,
                                              WICDecodeMetadataCacheOnLoad, dec.GetAddressOf())))
        return out;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, frame.GetAddressOf())))
        return out;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(conv.GetAddressOf())) ||
        FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        return out;
    dc->CreateBitmapFromWicBitmap(conv.Get(), nullptr, out.GetAddressOf());
    return out;
}

void GpuRenderer::StopWinCap(WinCap& c)
{
    try {
        if (c.item)
            c.item.Closed(c.closedToken);
        if (c.pool)
            c.pool.FrameArrived(c.frameToken);
        if (c.session)
            c.session.Close();
    } catch (...) {
    }
    c.session = nullptr;
    c.pool = nullptr;
    c.item = nullptr;
    c.cache.Reset();
    c.bmp.Reset();
    c.pendCache.Reset();
    c.pendBmp.Reset();
    c.arrived.store(false);
    c.closed.store(false);
    c.hasFrame = false;
    c.w = c.h = 0;
    c.pendW = c.pendH = 0;
    c.ok = false;
}

bool GpuRenderer::StartWinCap(WinCap& c, HWND hwnd, const RECT& rc)
{
    if (!dev_ || !dc_ || !zOrderState_ || !zOrderState_->device)
        return false;
    c.hwnd = hwnd;
    c.rc = rc;
    try {
        auto interop = winrt::get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        winrt::com_ptr<::IUnknown> unk;
        HRESULT hr = interop->CreateForWindow(hwnd, IID_PPV_ARGS(unk.put()));
        if (FAILED(hr))
            return false;
        c.item = unk.as<GraphicsCaptureItem>();
        const auto sz = c.item.Size();
        if (sz.Width <= 0 || sz.Height <= 0) {
            c.item = nullptr;
            return false;
        }
        c.pool = Direct3D11CaptureFramePool::Create(
            zOrderState_->device, DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, sz);
        WinCap* self = &c;
        c.frameToken = c.pool.FrameArrived([self](auto const&, auto const&) {
            self->arrived.store(true);
        });
        c.session = c.pool.CreateCaptureSession(c.item);
        c.session.IsCursorCaptureEnabled(false);
        try { c.session.IsBorderRequired(false); } catch (...) {}
        c.closedToken = c.item.Closed([self](auto const&, auto const&) {
            self->closed.store(true);
        });
        D3D11_TEXTURE2D_DESC ctd{};
        ctd.Width = UINT(sz.Width); ctd.Height = UINT(sz.Height);
        ctd.MipLevels = 1; ctd.ArraySize = 1;
        ctd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; ctd.SampleDesc.Count = 1;
        ctd.Usage = D3D11_USAGE_DEFAULT; ctd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev_->CreateTexture2D(&ctd, nullptr, c.cache.GetAddressOf()))) {
            StopWinCap(c);
            return false;
        }
        ComPtr<IDXGISurface> csurf;
        if (FAILED(c.cache.As(&csurf)) ||
            FAILED(dc_->CreateBitmapFromDxgiSurface(csurf.Get(), nullptr, c.bmp.GetAddressOf()))) {
            StopWinCap(c);
            return false;
        }
        c.w = sz.Width;
        c.h = sz.Height;
        c.hasFrame = false;
        c.arrived.store(false);
        c.closed.store(false);
        c.ok = true;
        c.session.StartCapture();
        return true;
    } catch (...) {
        StopWinCap(c);
        return false;
    }
}

bool GpuRenderer::PrepareResizeCap(WinCap& c, int w, int h)
{
    if (!dev_ || !dc_ || w <= 0 || h <= 0)
        return false;
    // 已为同一新尺寸备好缓存：复用，不重复建纹理。
    if (c.pendCache && c.pendBmp && c.pendW == w && c.pendH == h)
        return true;
    D3D11_TEXTURE2D_DESC ctd{};
    ctd.Width = UINT(w); ctd.Height = UINT(h);
    ctd.MipLevels = 1; ctd.ArraySize = 1;
    ctd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; ctd.SampleDesc.Count = 1;
    ctd.Usage = D3D11_USAGE_DEFAULT; ctd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> cache;
    if (FAILED(dev_->CreateTexture2D(&ctd, nullptr, cache.GetAddressOf())))
        return false;
    ComPtr<IDXGISurface> csurf;
    if (FAILED(cache.As(&csurf)))
        return false;
    ComPtr<ID2D1Bitmap1> bmp;
    if (FAILED(dc_->CreateBitmapFromDxgiSurface(csurf.Get(), nullptr, bmp.GetAddressOf())))
        return false;
    c.pendCache = cache;
    c.pendBmp = bmp;
    c.pendW = w;
    c.pendH = h;
    return true;
}

bool GpuRenderer::ResizeCap(WinCap& c, int w, int h)
{
    if (!zOrderState_ || !zOrderState_->device || !c.pool)
        return false;
    if (!PrepareResizeCap(c, w, h))
        return false;
    try {
        wr::Graphics::SizeInt32 nsz{};
        nsz.Width = w;
        nsz.Height = h;
        c.pool.Recreate(zOrderState_->device, DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, nsz);
    } catch (...) {
        return false;
    }
    // 注意：故意先不换 c.cache/bmp，旧缓存继续按新 rect 拉伸显示，直到新尺寸帧真正到达，
    // 否则窗口停止重绘（如最大化后静止）时会一直空白。
    return true;
}

void GpuRenderer::ReleaseZOrder()
{
    for (auto& c : caps_)
        if (c) StopWinCap(*c);
    caps_.clear();
    skipCaps_.clear();
    zOrderState_.reset();
    // wallBmp_ 跨会话重建复用：WIC 解码壁纸在 30s 探活时每次重读会阻塞 UI 线程 >2.5s，
    // 只在 D3D 设备重置（ResetDevices）时释放。
    usingZOrder_ = false;
}

bool GpuRenderer::SyncZOrder()
{
    if (!usingZOrder_)
        return false;
    ZEnumCtx ctx{RECT{outLeft_, outTop_, outLeft_ + outW_, outTop_ + outH_}, GetCurrentProcessId(), {}};
    EnumWindows(ZEnumCb, (LPARAM)&ctx); // 自顶向底
    if (ctx.wins.size() > kZOrderMaxCaps)
        ctx.wins.resize(kZOrderMaxCaps); // 只留最前面的 12 个（压在后面的本来也看不见）
    std::reverse(ctx.wins.begin(), ctx.wins.end()); // 合成顺序：自底向顶

    std::vector<HWND> oldOrder;
    oldOrder.reserve(caps_.size());
    for (auto& c : caps_)
        if (c) oldOrder.push_back(c->hwnd);

    // 不在当前可见列表里的失败窗口移出跳过表（句柄可能被复用）
    std::erase_if(skipCaps_, [&](HWND h) {
        return std::ranges::none_of(ctx.wins, [&](const auto& w) { return w.first == h; });
    });

    std::vector<std::unique_ptr<WinCap>> next;
    next.reserve(ctx.wins.size());
    int added = 0, restarted = 0, failed = 0;
    for (auto& [hwnd, rc] : ctx.wins) {
        std::unique_ptr<WinCap> found;
        for (auto& c : caps_) {
            if (c && c->hwnd == hwnd) {
                found = std::move(c);
                break;
            }
        }
        if (found) {
            if (!EqualRect(&found->rc, &rc))
                found->rc = rc;
            if (found->closed.exchange(false) || !found->ok) {
                // 会话被系统结束（窗口重建等）→ 只重建这一路，不动其他窗口会话
                StopWinCap(*found);
                if (StartWinCap(*found, hwnd, rc))
                    ++restarted;
                else
                    continue;
            }
            next.push_back(std::move(found));
            continue;
        }
        if (std::ranges::find(skipCaps_, hwnd) != skipCaps_.end())
            continue;
        auto c = std::make_unique<WinCap>();
        if (StartWinCap(*c, hwnd, rc)) {
            next.push_back(std::move(c));
            ++added;
        } else {
            skipCaps_.push_back(hwnd);
            ++failed;
        }
    }

    std::vector<HWND> newOrder;
    newOrder.reserve(next.size());
    for (auto& c : next) newOrder.push_back(c->hwnd);

    // 没被领走的旧会话 = 已消失/最小化/离屏/被挤出前 12 层
    int removed = 0;
    for (auto& c : caps_) {
        if (c) {
            StopWinCap(*c);
            ++removed;
        }
    }
    const bool changed = added > 0 || removed > 0 || restarted > 0 || oldOrder != newOrder;
    caps_ = std::move(next);
    if (changed) {
        static ULONGLONG lastSyncLogMs = 0;
        const ULONGLONG now = GetTickCount64();
        if (added || removed || restarted || now - lastSyncLogMs > 3000) {
            lastSyncLogMs = now;
            Log(L"zorder: 同步 %zu 路（+%d -%d 重建%d 失败%d）", caps_.size(), added, removed, restarted, failed);
        }
    }
    return changed;
}

bool GpuRenderer::ComposeDesktop()
{
    if (!usingZOrder_ || !frameBmp_)
        return false;
    dc_->SetTarget(frameBmp_.Get());
    dc_->BeginDraw();
    if (wallBmp_)
        dc_->DrawBitmap(wallBmp_.Get(), D2D1::RectF(0.0f, 0.0f, float(outW_), float(outH_)));
    else
        dc_->Clear(D2D1::ColorF(0.12f, 0.14f, 0.18f, 1.0f));
    for (auto& c : caps_) {
        if (!c || !c->ok || !c->bmp || !c->hasFrame)
            continue; // 还没收到首帧的窗口先透出下层，避免画未初始化的黑缓存
        D2D1_RECT_F dst{float(c->rc.left - outLeft_), float(c->rc.top - outTop_),
                        float(c->rc.right - outLeft_), float(c->rc.bottom - outTop_)};
        dc_->DrawBitmap(c->bmp.Get(), dst, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR);
    }
    // ID2D1DeviceContext::EndDraw 返回 void，会吞掉 D2DERR_WRONG_RESOURCE_DOMAIN 等错误，
    // 必须走 ID2D1RenderTarget::EndDraw 拿 HRESULT 才能坐实合成是否真的写入 frameCache_。
    HRESULT hr = static_cast<ID2D1RenderTarget*>(dc_.Get())->EndDraw();
    dc_->Flush();
    static int composeErrLog = 0;
    if (FAILED(hr) && ++composeErrLog <= 5)
        Log(L"zorder: ComposeDesktop EndDraw 失败 0x%08X", unsigned(hr));
    return SUCCEEDED(hr);
}

bool GpuRenderer::InitZOrder()
{
    ReleaseZOrder();
    if (!dev_ || !dc_ || !dxgiDev_)
        return false;
    HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi))
        return false;
    outLeft_ = mi.rcMonitor.left;
    outTop_ = mi.rcMonitor.top;
    outW_ = mi.rcMonitor.right - mi.rcMonitor.left;
    outH_ = mi.rcMonitor.bottom - mi.rcMonitor.top;
    if (outW_ <= 0 || outH_ <= 0)
        return false;

    // 全屏合成缓存：须同时支持 RENDER_TARGET（D2D 往里合成）与 SHADER_RESOURCE（ROI 裁切）
    frameBmp_.Reset();
    frameCache_.Reset();
    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(outW_); td.Height = UINT(outH_);
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(dev_->CreateTexture2D(&td, nullptr, frameCache_.GetAddressOf())))
        return false;
    ComPtr<IDXGISurface> surf;
    if (FAILED(frameCache_.As(&surf)) ||
        FAILED(dc_->CreateBitmapFromDxgiSurface(surf.Get(), nullptr, frameBmp_.GetAddressOf())))
        return false;
    if (!wallBmp_)
        wallBmp_ = LoadWallpaperBitmap(dc_.Get());

    winrt::com_ptr<IInspectable> insp;
    HRESULT hr = CreateDirect3D11DeviceFromDXGIDevice(dxgiDev_.Get(), insp.put());
    if (FAILED(hr)) {
        Log(L"zorder: CreateDirect3D11DeviceFromDXGIDevice 失败 0x%08X", unsigned(hr));
        return false;
    }
    zOrderState_ = std::make_unique<ZOrderState>();
    zOrderState_->device = insp.as<IDirect3DDevice>();

    usingZOrder_ = true;
    SyncZOrder();
    if (caps_.empty()) {
        ReleaseZOrder();
        Log(L"zorder: 无可捕获窗口会话");
        return false;
    }
    lastRefreshMs_ = 0;
    lastProbeMs_ = GetTickCount64();
    ComposeDesktop();
    Log(L"zorder: 就绪 %zu 路窗口会话，主屏 %dx%d @ (%d,%d) wallpaper=%d",
        caps_.size(), outW_, outH_, outLeft_, outTop_, int(wallBmp_ != nullptr));
    return true;
}

GpuRenderer& GpuRenderer::Get()
{
    static GpuRenderer inst;
    return inst;
}

GpuRenderer::~GpuRenderer()
{
    ReleaseZOrder();
}

bool GpuRenderer::Init()
{
    if (initTried_)
        return ok_;
    initTried_ = true;
    HRESULT hr = S_OK;

    hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                           nullptr, 0, D3D11_SDK_VERSION, dev_.GetAddressOf(), nullptr, ctx_.GetAddressOf());
    if (FAILED(hr)) {
        Log(L"gpu: D3D11CreateDevice 失败 0x%08X（回退 CPU 渲染）", unsigned(hr));
        return false;
    }
    hr = dev_.As(&dxgiDev_);
    if (FAILED(hr)) {
        Log(L"gpu: Query IDXGIDevice 失败 0x%08X", unsigned(hr));
        return false;
    }
    hr = D2D1CreateDevice(dxgiDev_.Get(), nullptr, d2dDev_.GetAddressOf());
    if (FAILED(hr)) {
        Log(L"gpu: D2D1CreateDevice 失败 0x%08X", unsigned(hr));
        return false;
    }
    hr = d2dDev_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, dc_.GetAddressOf());
    if (FAILED(hr)) {
        Log(L"gpu: CreateDeviceContext 失败 0x%08X", unsigned(hr));
        return false;
    }
    hr = CreateDXGIFactory1(IID_PPV_ARGS(factory_.GetAddressOf()));
    if (FAILED(hr)) {
        Log(L"gpu: CreateDXGIFactory1 失败 0x%08X", unsigned(hr));
        return false;
    }
    hr = DCompositionCreateDevice2(dxgiDev_.Get(), IID_PPV_ARGS(compDev_.GetAddressOf()));
    if (FAILED(hr)) {
        Log(L"gpu: DCompositionCreateDevice2 失败 0x%08X", unsigned(hr));
        return false;
    }
    hr = dc_->CreateEffect(CLSID_D2D1GaussianBlur, blur_.GetAddressOf());
    if (FAILED(hr)) {
        Log(L"gpu: CreateEffect GaussianBlur 失败 0x%08X", unsigned(hr));
        return false;
    }
    // GaussianBlur 默认 border mode 即 clamp，无需显式设置。

    if (!InitZOrder()) {
        Log(L"zorder: z-order 合成不可用，回退 CPU 渲染");
        return false;
    }

    ok_ = true;
    Log(L"gpu: GPU 渲染器就绪，ZOrder %dx%d @ (%d,%d)", outW_, outH_, outLeft_, outTop_);
    return true;
}

bool GpuRenderer::TryRecover()
{
    if (ok_ || disabled_)
        return false;
    if (DeviceLost()) {
        // 待机唤醒可能连带 D3D 设备移除；此时只重建捕获会话无效，必须整链重来。
        ResetDevices();
        if (!Init()) {
            Log(L"gpu: 后台重试整链重建失败，保持 CPU 渲染");
            return false;
        }
        rebuildFails_ = 0;
        lastProbeMs_ = 0;
        Log(L"gpu: 后台重试设备+GPU 就绪，%dx%d @ (%d,%d)", outW_, outH_, outLeft_, outTop_);
        return true;
    }
    if (!RebuildCapture()) {
        Log(L"gpu: 后台重试捕获仍不可用，保持 CPU 渲染");
        return false;
    }
    ok_ = true;
    rebuildFails_ = 0;
    Log(L"gpu: 后台重试 GPU 就绪，%dx%d @ (%d,%d)", outW_, outH_, outLeft_, outTop_);
    return true;
}

void GpuRenderer::ResetDevices()
{
    ReleaseZOrder();
    wallBmp_.Reset();
    frameCache_.Reset();
    frameBmp_.Reset();
    roiTex_.Reset();
    roiBmp_.Reset();
    blur_.Reset();
    dc_.Reset();
    d2dDev_.Reset();
    compDev_.Reset();
    factory_.Reset();
    dxgiDev_.Reset();
    ctx_.Reset();
    dev_.Reset();
    outW_ = outH_ = outLeft_ = outTop_ = 0;
    roiW_ = roiH_ = 0;
    lastRefreshMs_ = lastProbeMs_ = 0;
    rebuildFails_ = 0;
    ok_ = false;
    initTried_ = false;
}

bool GpuRenderer::RebuildCapture()
{
    // 停旧会话并清掉关联的帧缓存/ROI 纹理，避免用失败探测留下的半初始化资源画卡片。
    ReleaseZOrder();
    frameCache_.Reset();
    frameBmp_.Reset();
    roiTex_.Reset();
    roiBmp_.Reset();
    roiW_ = roiH_ = 0;
    lastRefreshMs_ = 0;
    if (InitZOrder())
        return true;
    Log(L"zorder: 捕获重建失败");
    ok_ = false; // 立即回退 CPU 静态模糊，避免空白 frameCache_ 被当背景；由 TryRecover 5s 后重试
    return false;
}

bool GpuRenderer::RefreshFrame()
{
    if (!ok_ || !usingZOrder_)
        return false;
    const ULONGLONG now = GetTickCount64();
    if (lastRefreshMs_ && now - lastRefreshMs_ < refreshIntervalMs_)
        return false;
    lastRefreshMs_ = now;

    if (usingZOrder_) {
        static int diagTicks = 0, diagArrived = 0, diagFrames = 0, setTicks = 0;
        ++diagTicks;

        // 30s 定期探活：待机唤醒/会话假死时整链重建（含 WGC 会话与帧缓存）。
        const bool periodic = lastProbeMs_ && now - lastProbeMs_ >= 30000;
        if (periodic) {
            if (lastProbeMs_ && now - lastProbeMs_ < 500)
                return false;
            lastProbeMs_ = now;
            Log(L"zorder: 探活重建会话");
            if (RebuildCapture()) {
                rebuildFails_ = 0;
                return true;
            }
            if (++rebuildFails_ >= 3) {
                ok_ = false;
                Log(L"zorder: 连续重建失败，暂时回退 CPU");
            }
            return false;
        }

        // 1) 每 tick 跟踪各窗口 rect：拖动/缩放/贴边立即反映到合成坐标（不等 WGC 内容帧）。
        bool geomChanged = false;
        bool needResync = false;
        for (auto& c : caps_) {
            if (!c || !c->ok) continue;
            if (c->closed.load()) {
                needResync = true;
                break;
            }
            RECT rc{};
            if (!IsWindow(c->hwnd) || !IsWindowVisible(c->hwnd) || IsIconic(c->hwnd) ||
                !GetWindowRect(c->hwnd, &rc)) {
                needResync = true; // 窗口消失/最小化 → 立刻同步窗口集合
                break;
            }
            if (!EqualRect(&rc, &c->rc)) {
                c->rc = rc;
                geomChanged = true;
            }
        }
        // 2) 约每 60ms 比对一次可见窗口集合与层级（新开/关闭/Alt-Tab 切换）；只增量增删会话。
        if (needResync || ++setTicks >= 4) {
            setTicks = 0;
            if (SyncZOrder())
                geomChanged = true;
        }

        // 3) 收 WGC 内容帧：窗口内容变化（视频/滚动/动画）才来帧；每路只留最新一帧。
        auto copyFrameTo = [&](Direct3D11CaptureFrame& fr, ID3D11Texture2D* dst) -> bool {
            try {
                auto surface = fr.Surface();
                winrt::com_ptr<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
                HRESULT hr = reinterpret_cast<::IUnknown*>(winrt::get_abi(surface))
                                 ->QueryInterface(IID_PPV_ARGS(access.put()));
                winrt::com_ptr<IDXGISurface> surf;
                if (SUCCEEDED(hr)) hr = access->GetInterface(IID_PPV_ARGS(surf.put()));
                if (FAILED(hr)) return false;
                ComPtr<ID3D11Texture2D> tex;
                if (FAILED(surf->QueryInterface(IID_PPV_ARGS(tex.GetAddressOf())))) return false;
                D3D11_TEXTURE2D_DESC td{}, dd{};
                tex->GetDesc(&td);
                dst->GetDesc(&dd);
                if (td.Width != dd.Width || td.Height != dd.Height) return false;
                ctx_->CopyResource(dst, tex.Get());
                return true;
            } catch (...) {
                return false;
            }
        };
        auto commitPending = [](WinCap& cc) {
            cc.cache = cc.pendCache;
            cc.bmp = cc.pendBmp;
            cc.w = cc.pendW;
            cc.h = cc.pendH;
            cc.pendCache.Reset();
            cc.pendBmp.Reset();
            cc.pendW = cc.pendH = 0;
            cc.hasFrame = true;
        };
        bool anyNew = false;
        for (auto& c : caps_) {
            if (!c || !c->ok || !c->pool) continue;
            if (!c->arrived.exchange(false)) continue;
            ++diagArrived;
            try {
                Direct3D11CaptureFrame frame{nullptr};
                for (int n = 0; n < 8; ++n) {
                    Direct3D11CaptureFrame f = c->pool.TryGetNextFrame();
                    if (!f) break;
                    if (frame) frame.Close();
                    frame = f;
                }
                if (!frame) continue;
                const auto sz = frame.ContentSize();
                const int fw = sz.Width, fh = sz.Height;

                // 3a) 已备好新尺寸缓存：这一帧到达即切换（旧缓存此前一直拉伸顶着）
                if (c->pendCache && fw == c->pendW && fh == c->pendH) {
                    if (copyFrameTo(frame, c->pendCache.Get())) {
                        commitPending(*c);
                        anyNew = true;
                        ++diagFrames;
                    }
                    frame.Close();
                    continue;
                }
                // 3b) 窗口改大小：旧缓存先留着按新 rect 拉伸；能直接拷贝当前帧就立刻切换
                if (fw != c->w || fh != c->h) {
                    if (!PrepareResizeCap(*c, fw, fh)) {
                        frame.Close();
                        HWND h = c->hwnd;
                        RECT r = c->rc;
                        StopWinCap(*c);
                        if (StartWinCap(*c, h, r)) geomChanged = true;
                        continue;
                    }
                    const bool copiedNow = copyFrameTo(frame, c->pendCache.Get());
                    frame.Close();
                    if (!ResizeCap(*c, fw, fh)) {
                        // 帧池重建失败：单路会话重建，不动其他窗口
                        HWND h = c->hwnd;
                        RECT r = c->rc;
                        StopWinCap(*c);
                        if (StartWinCap(*c, h, r)) geomChanged = true;
                        continue;
                    }
                    if (copiedNow) {
                        commitPending(*c);
                        anyNew = true;
                        ++diagFrames;
                    } else {
                        // 当前帧仍是旧池缓冲（尺寸不匹配）：催目标窗口重绘一次，尽快送来新尺寸帧；
                        // 否则窗口改大小后静止不重绘时，待切换缓存一直等不到首帧。
                        InvalidateRect(c->hwnd, nullptr, FALSE);
                    }
                    geomChanged = true;
                    continue;
                }
                // 3c) 常规同尺寸帧
                if (copyFrameTo(frame, c->cache.Get())) {
                    c->hasFrame = true;
                    anyNew = true;
                    ++diagFrames;
                }
                frame.Close();
            } catch (...) {
                c->closed.store(true);
            }
        }

        if (diagTicks >= 20) {
            if (GetEnvironmentVariableW(L"WCN_ZORDER_DIAG", nullptr, 0))
                Log(L"zorder: diag ticks=%d arrived=%d frames=%d caps=%zu",
                    diagTicks, diagArrived, diagFrames, caps_.size());
            diagTicks = diagArrived = diagFrames = 0;
        }
        // 有内容新帧或几何/层级变化都要重合成并强制重绘：窗口移动没有内容帧，必须用缓存帧按新 rect 重画。
        if (anyNew || geomChanged)
            return ComposeDesktop();
        return false;
    }
    return false;
}

bool GpuRenderer::EnsureRoi(int w, int h)
{
    if (roiTex_ && roiW_ == w && roiH_ == h)
        return true;
    roiBmp_.Reset();
    roiTex_.Reset();
    roiW_ = roiH_ = 0;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(w);
    td.Height = UINT(h);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(dev_->CreateTexture2D(&td, nullptr, roiTex_.GetAddressOf())))
        return false;
    ComPtr<IDXGISurface> surf;
    if (FAILED(roiTex_.As(&surf)))
        return false;
    if (FAILED(dc_->CreateBitmapFromDxgiSurface(surf.Get(), nullptr, roiBmp_.GetAddressOf())))
        return false;
    roiW_ = w;
    roiH_ = h;
    return true;
}

bool GpuRenderer::DrawBlurredBackdrop(int screenX, int screenY, int w, int h, float sigma, float radius,
                                      const D2D1_RECT_F& cardRect)
{
    if (!ok_ || !frameBmp_ || w <= 0 || h <= 0 || sigma <= 0)
        return false;

    // padding：模糊在 ROI 边缘只能 clamp，多取一圈防色带；与 CPU 路径同量级。
    const int pad = std::min(int(std::ceil(sigma * 3.0f)), 260);
    // 屏幕坐标 → 主屏局部坐标。
    const long long sx = (long long)screenX - outLeft_, sy = (long long)screenY - outTop_;
    const long long ax = std::max<long long>(sx - pad, 0), ay = std::max<long long>(sy - pad, 0);
    const long long bx = std::min<long long>(sx + w + pad, outW_), by = std::min<long long>(sy + h + pad, outH_);
    if (bx - ax < w || by - ay < h) // 卡片超出主屏范围，放弃模糊
        return false;
    const int roiW = int(bx - ax), roiH = int(by - ay);
    if (!EnsureRoi(roiW, roiH))
        return false;

    // 从全屏帧缓存裁 ROI。
    D3D11_BOX box{};
    box.left = UINT(ax); box.top = UINT(ay); box.front = 0;
    box.right = UINT(bx); box.bottom = UINT(by); box.back = 1;
    ctx_->CopySubresourceRegion(roiTex_.Get(), 0, 0, 0, 0, frameCache_.Get(), 0, &box);

    blur_->SetInput(0, roiBmp_.Get());
    blur_->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, sigma);

    // ROI 里的卡片区域（扣掉 padding 偏移）作为源矩形，画到当前 target 的 (0,0)。
    const D2D1_RECT_F src{D2D1::RectF(float(sx - ax), float(sy - ay), float(sx - ax + w), float(sy - ay + h))};
    const D2D1_POINT_2F dst{D2D1::Point2F(0.0f, 0.0f)};
    // cardRect 由调用方传入（卡片本体矩形，相对 back buffer 含 shadow 偏移），模糊只裁剪到卡片内，
    // 不留到阴影 margin——否则外框会露出一圈模糊块。

    // 圆角遮罩：用 path geometry 做 layer，模糊背景只留在卡片圆角内。
    ComPtr<ID2D1Factory> factory;
    dc_->GetFactory(factory.GetAddressOf());
    ComPtr<ID2D1RoundedRectangleGeometry> geo;
    ComPtr<ID2D1Layer> layer;
    bool layered = false;
    if (factory && radius > 0 && SUCCEEDED(factory->CreateRoundedRectangleGeometry(
            D2D1::RoundedRect(cardRect, radius, radius), geo.GetAddressOf())) &&
        SUCCEEDED(dc_->CreateLayer(layer.GetAddressOf()))) {
        dc_->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), geo.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE),
                       layer.Get());
        layered = true;
    }
    ComPtr<ID2D1Image> blurImage;
    blur_.As(&blurImage);
    dc_->DrawImage(blurImage.Get(), &dst, &src, D2D1_INTERPOLATION_MODE_LINEAR);
    if (layered)
        dc_->PopLayer();
    return true;
}

bool GpuRenderer::CreateSurface(HWND hwnd, int w, int h, Surface& out)
{
    if (!ok_ || !hwnd || w <= 0 || h <= 0)
        return false;
    out.Reset();
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = UINT(w);
    sd.Height = UINT(h);
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    sd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    HRESULT hr = S_OK;
    if (FAILED(hr = factory_->CreateSwapChainForComposition(dev_.Get(), &sd, nullptr, out.swap.GetAddressOf()))) {
        Log(L"gpu: CreateSurface 失败 CreateSwapChainForComposition 0x%08X hwnd=%p %dx%d", unsigned(hr), hwnd, w, h);
        return false;
    }

    ComPtr<ID3D11Texture2D> back;
    if (FAILED(hr = out.swap->GetBuffer(0, IID_PPV_ARGS(back.GetAddressOf())))) {
        Log(L"gpu: CreateSurface 失败 GetBuffer 0x%08X", unsigned(hr));
        return false;
    }
    ComPtr<IDXGISurface> surf;
    if (FAILED(hr = back.As(&surf))) {
        Log(L"gpu: CreateSurface 失败 QI IDXGISurface 0x%08X", unsigned(hr));
        return false;
    }
    if (FAILED(hr = dc_->CreateBitmapFromDxgiSurface(surf.Get(), nullptr, out.back.GetAddressOf()))) {
        Log(L"gpu: CreateSurface 失败 CreateBitmapFromDxgiSurface 0x%08X", unsigned(hr));
        return false;
    }

    ComPtr<IDCompositionVisual2> visual2;
    if (FAILED(hr = compDev_->CreateVisual(visual2.GetAddressOf()))) {
        Log(L"gpu: CreateSurface 失败 CreateVisual 0x%08X", unsigned(hr));
        return false;
    }
    if (FAILED(hr = visual2.As(&out.visual))) {
        Log(L"gpu: CreateSurface 失败 QI Visual 0x%08X", unsigned(hr));
        return false;
    }
    if (FAILED(hr = out.visual->SetContent(out.swap.Get()))) {
        Log(L"gpu: CreateSurface 失败 SetContent 0x%08X", unsigned(hr));
        return false;
    }
    // DComp visual 没有直接 SetOpacity：挂一个 effect group，透明度经它设置。
    if (FAILED(hr = compDev_->CreateEffectGroup(out.effect.GetAddressOf()))) {
        Log(L"gpu: CreateSurface 失败 CreateEffectGroup 0x%08X", unsigned(hr));
        return false;
    }
    if (FAILED(hr = out.effect->SetOpacity(0.0f))) {
        Log(L"gpu: CreateSurface 失败 SetOpacity 0x%08X", unsigned(hr));
        return false;
    }
    // 不挂 effect group：直接显示 swap content，淡入淡出由 back buffer 自身 alpha 承担。
    // effect group（无 input）在本环境会让整块透明，已验证；opacity 仍走 swap 的 PREMULTIPLIED alpha。
    // target 存成成员：与 visual 同生命周期，避免 HWND↔visual 绑定提前断开。
    if (FAILED(hr = compDev_->CreateTargetForHwnd(hwnd, TRUE, out.target.GetAddressOf()))) {
        Log(L"gpu: CreateSurface 失败 CreateTargetForHwnd 0x%08X hwnd=%p", unsigned(hr), hwnd);
        return false;
    }
    if (FAILED(hr = out.target->SetRoot(out.visual.Get()))) {
        Log(L"gpu: CreateSurface 失败 SetRoot 0x%08X", unsigned(hr));
        return false;
    }
    if (FAILED(hr = compDev_->Commit())) {
        Log(L"gpu: CreateSurface 失败 Commit 0x%08X", unsigned(hr));
        return false;
    }
    Log(L"gpu: CreateSurface 成功 hwnd=%p %dx%d", hwnd, w, h);
    out.w = w;
    out.h = h;
    return true;
}

bool GpuRenderer::RebindBack(Surface& s)
{
    if (!ok_ || !s.swap)
        return false;
    // FLIP_SEQUENTIAL/FLIP_DISCARD 下 GetBuffer(0) 每帧返回当前 back buffer，
    // 必须重建 D2D bitmap（旧 bitmap 绑在前一帧已 Present 的 buffer 上）。
    ComPtr<ID3D11Texture2D> back;
    if (FAILED(s.swap->GetBuffer(0, IID_PPV_ARGS(back.GetAddressOf()))))
        return false;
    ComPtr<IDXGISurface> surf;
    if (FAILED(back.As(&surf)))
        return false;
    s.back.Reset();
    if (FAILED(dc_->CreateBitmapFromDxgiSurface(surf.Get(), nullptr, s.back.GetAddressOf())))
        return false;
    dc_->SetTarget(s.back.Get());
    return true;
}

void GpuRenderer::PresentSurface(Surface& s, float opacity)
{
    if (!ok_ || !s.swap || !s.effect) {
        Log(L"gpu: PresentSurface 跳过 ok=%d swap=%d effect=%d", int(ok_), int(bool(s.swap)), int(bool(s.effect)));
        return;
    }
    HRESULT hr = S_OK;
    const float a = std::clamp(opacity, 0.0f, 1.0f);
    if (FAILED(hr = s.effect->SetOpacity(a))) {
        Log(L"gpu: PresentSurface SetOpacity 失败 0x%08X", unsigned(hr));
        return;
    }
    if (FAILED(hr = s.swap->Present(1, 0))) {
        Log(L"gpu: PresentSurface Present 失败 0x%08X", unsigned(hr));
        return;
    }
    if (FAILED(hr = compDev_->Commit())) {
        Log(L"gpu: PresentSurface Commit 失败 0x%08X", unsigned(hr));
        return;
    }
    static int presentLog = 0;
    if (++presentLog % 60 == 1)
        Log(L"gpu: PresentSurface ok opacity=%.2f swap=%p", a, (void*)s.swap.Get());
}

} // namespace wcn
