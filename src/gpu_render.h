// GPU 渲染器：D3D11 + D2D1 device context + 多窗口 z-order 合成 + GaussianBlurEffect + DComp 透明上屏。
// 用 WGC 逐窗口捕获其他进程的可见顶层窗口，按 z-order 自底向顶合成到全屏帧缓存，
// 再裁 ROI 模糊。卡片自身不进背景，因此不需要 WDA_EXCLUDEFROMCAPTURE，可截图与实时模糊兼得。
// 实时性：每 tick 跟踪各窗口 rect（拖动/缩放即时跟），WGC 有内容新帧即重合成；
// 窗口集合/层级变化增量增删会话（不重建整链）；壁纸层是静态位图，桌面留白区不随系统动画变。
// 无可用窗口会话时 Available()=false，调用方回退 CPU 静态快照。
#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <atomic>
#include <memory>
#include <vector>

#include <d3d11.h>
#include <dxgi1_2.h>
#include <d2d1_1.h>
#include <d2d1effects.h>
#include <dcomp.h>

namespace wcn {

class GpuRenderer {
public:
    // 一张卡片对应一个 DComp surface：swap chain 是内容源，visual 挂到窗口上。
    struct Surface {
        Microsoft::WRL::ComPtr<IDXGISwapChain1> swap;
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> back;   // swap chain back buffer 的 D2D 包装
        Microsoft::WRL::ComPtr<IDCompositionVisual> visual;
        Microsoft::WRL::ComPtr<IDCompositionEffectGroup> effect; // visual 的透明度经它设置
        Microsoft::WRL::ComPtr<IDCompositionTarget> target;      // HWND↔visual 树绑定，须与 visual 同生命周期
        int w = 0, h = 0;
        void Reset()
        {
            target.Reset();
            effect.Reset();
            visual.Reset();
            back.Reset();
            swap.Reset();
            w = h = 0;
        }
    };

    static GpuRenderer& Get();
    ~GpuRenderer(); // WinCap 是不完整类型，析构必须在 .cpp 中实例化

    // 建 D3D/D2D 设备 + z-order 多窗口合成（失败回退 CPU 静态快照）。
    bool Init();
    // 后台重试：会话中断/设备丢失后恢复，成功则 ok_=true。
    // 「GPU 实时渲染」关闭时强制 CPU，不重试。返回 true = 本次从不可用恢复为可用。
    bool TryRecover();
    // 「GPU 实时渲染」关闭时强制走 CPU 渲染（静态毛玻璃、可被截图）。
    // 只切开关，不释放设备——重新打开可立即切回 GPU。
    void SetDisabled(bool disabled) { disabled_ = disabled; }
    // 实时渲染间隔（毫秒）：规则页可调，20–200。默认 50；CPU 路径下不生效。
    void SetRefreshInterval(DWORD ms) { refreshIntervalMs_ = ms; }
    bool Available() const { return ok_ && !disabled_; }
    ID2D1DeviceContext* DC() const { return dc_.Get(); }

    // 非阻塞同步 z-order 窗口集合/位置并收取各路 WGC 内容帧，有新帧就重合成到帧缓存。
    bool RefreshFrame();

    // 给卡片窗口建 swap chain + DComp visual。窗口须用 WS_EX_NOREDIRECTIONBITMAP。
    bool CreateSurface(HWND hwnd, int w, int h, Surface& out);
    void DestroySurface(Surface& s) { s.Reset(); }

    // FLIP 模型 Present 后 back buffer 会轮换，旧的 D2D bitmap 绑在已变成前台的 buffer 上。
    // 每帧绘制前必须重新 GetBuffer(0) 重建 bitmap 并 SetTarget，否则画到前台 buffer，
    // DComp 显示的是另一块空白 buffer → 卡片永远不可见。
    bool RebindBack(Surface& s);

    // 把 back buffer 画到 swap chain 并提交 DComp。opacity 由合成器做，零 CPU。
    void PresentSurface(Surface& s, float opacity);

    // 在当前 target（须已 SetTarget 到卡片 back buffer）上画卡片背后的实时模糊桌面。
    // screenX/screenY/w/h 是卡片页面在屏幕上的像素矩形；radius 是卡片圆角。
    // 返回是否真的画了（false = 帧缓存无效/卡片超出主屏，调用方跳过模糊）。
    bool DrawBlurredBackdrop(int screenX, int screenY, int w, int h, float sigma, float radius,
                             const D2D1_RECT_F& cardRect);

private:
    GpuRenderer() = default;
    GpuRenderer(const GpuRenderer&) = delete;
    GpuRenderer& operator=(const GpuRenderer&) = delete;

    struct ZOrderState; // z-order 合成共用的 IDirect3DDevice（FramePool.Recreate 用）
    struct WinCap;   // 单窗口 WGC 会话

    bool InitZOrder();   // 多窗口 z-order 合成
    void ReleaseZOrder();
    bool ComposeDesktop(); // 把各窗口当前帧按 z-order 合成到 frameCache_
    bool SyncZOrder();   // 增量同步窗口集合/层级/位置（新增即建会话，消失即释放，不重建整链）
    bool StartWinCap(WinCap& c, HWND hwnd, const RECT& rc); // 建单路 WGC 窗口会话 + 帧缓存
    void StopWinCap(WinCap& c); // 停单路会话并注销事件
    bool PrepareResizeCap(WinCap& c, int w, int h); // 窗口改大小：准备新尺寸待切换缓存
    bool ResizeCap(WinCap& c, int w, int h); // 准备待切换缓存并重建该路帧池（旧缓存先保留到新尺寸帧到达）
    bool RebuildCapture(); // 释放旧捕获/帧缓存后重建（待机唤醒、分辨率变化、会话中断）
    bool DeviceLost() const { return !dev_ || FAILED(dev_->GetDeviceRemovedReason()); }
    void ResetDevices(); // D3D 设备丢失时整链释放，供 TryRecover 重建
    bool EnsureRoi(int w, int h);

    Microsoft::WRL::ComPtr<ID3D11Device> dev_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx_;
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev_;
    Microsoft::WRL::ComPtr<ID2D1Device> d2dDev_;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> dc_;
    Microsoft::WRL::ComPtr<IDXGIFactory2> factory_;
    Microsoft::WRL::ComPtr<IDCompositionDesktopDevice> compDev_;

    std::unique_ptr<ZOrderState> zOrderState_;
    std::vector<std::unique_ptr<WinCap>> caps_; // z-order 自底向顶的多窗口会话
    std::vector<HWND> skipCaps_; // CreateForWindow 失败的窗口，避免每轮重试刷屏
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> wallBmp_;
    bool usingZOrder_ = false;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> frameCache_;   // 全屏帧缓存（主屏局部坐标）
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> frameBmp_;
    int outW_ = 0, outH_ = 0, outLeft_ = 0, outTop_ = 0;

    // ROI 裁剪复用：按尺寸缓存，避免每张卡每帧都建纹理。
    Microsoft::WRL::ComPtr<ID3D11Texture2D> roiTex_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> roiBmp_;
    int roiW_ = 0, roiH_ = 0;

    Microsoft::WRL::ComPtr<ID2D1Effect> blur_;

    bool initTried_ = false;
    bool ok_ = false;
    bool disabled_ = false; // GPU 实时渲染开关关闭：强制 CPU 渲染

    // 实时渲染间隔（毫秒）：Tick 每 15ms 调一次 RefreshFrame，按此间隔节流。
    // 默认 50（规则页可调 20–200）：跟随延迟最多为间隔值，开销随间隔增大而降低。
    ULONGLONG lastRefreshMs_ = 0; // GetTickCount64
    ULONGLONG lastProbeMs_ = 0;   // 会话重建节流
    int rebuildFails_ = 0;   // 连续重建失败次数，超阈值降级 CPU 交后台自愈
    DWORD refreshIntervalMs_ = 50;
};

} // namespace wcn
