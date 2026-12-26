// Win11 风格通知卡片：每个卡片一个分层窗口（WS_EX_LAYERED | WS_EX_NOACTIVATE），
// Direct2D 画进 DIB 后 UpdateLayeredWindow 上屏，逐像素 alpha 保证圆角与投影干净。
#pragma once

#include "wechat_parse.h"

#include <windows.h>

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace wcn {

// 卡片高度下限：Win11 卡片要放得下「顶栏 + 标题」，正文按剩余高度给；胶囊只有一行，可以更矮。
inline constexpr int kMinCardHeightCard = 95;
inline constexpr int kMinCardHeightMac = 44;
// 卡片宽高范围（样式页「卡片外观」的宽度/高度滑块）
inline constexpr int kMinCardWidth = 200, kMaxCardWidth = 500;
inline constexpr int kMaxCardHeight = 130;      // Win11 卡片上限
inline constexpr int kMaxCardHeightMac = 120;   // 胶囊上限（默认 68，保持细长）

// 托盘图标回调（Shell_NotifyIcon 的 uCallbackMessage）。
inline constexpr UINT kTrayCallback = WM_APP + 10;
// 外壳有时是"同步发送"这条消息的（由 GetMessage 内部直接派发到窗口过程），主循环的
// while(GetMessage) 根本看不到它，所以窗口过程收下后再自己转发一条，交给主循环处理。
inline constexpr UINT kTrayForward = WM_APP + 11;

// 点击通知卡片时的行为（规则页「点击通知时」卡，config: click_open）
inline constexpr int kClickOpenLocate = 0; // 跳转到微信会话窗口（打开微信主窗并选中会话行）
inline constexpr int kClickOpenIndep = 1;  // 显示独立会话窗口（双击语义）

struct CardOptions {
    int timeoutSec = 6;
    int maxCards = 4;
    int corner = 1;  // 0 左上 1 右下 2 右上 3 左下 4 中上 5 中下
    int theme = 0;   // 0 跟随系统 1 浅色 2 深色 3 随背景（按通知实际背景定文字黑白）
    int style = 0;   // 0 Win11 风格 1 Mac 胶囊风格
    int radius = 8;   // 卡片圆角（px，0–60）；两种卡片共用
    int opacity = 95; // 卡片背景不透明度（%，0–100）
    int blur = 0;     // 背景模糊（px，0–50，0 = 关；数值即模糊半径）
    int shadow = 50;  // 投影浓淡（%，0–100，50 = 默认）
    int width = 364;  // 卡片宽度（px，200–500）；样式页「卡片外观」里的宽度滑块
    int height = 120; // 卡片高度（px，卡片 95–130 / 胶囊 44–120）；样式页「卡片外观」里的高度滑块
    int titlePos = 0; // 来源标题显示位置：0 会话前 1 会话后 2 标题栏 3 时间旁
    std::wstring titleSep = L" "; // 来源标题和会话名之间的分隔符（全局统一，空 = 空格）
    int clickOpen = 0; // 点击通知时：0 跳转到微信会话窗口（默认）1 显示独立会话窗口
    bool customPos = false; // 自定义位置：通知固定弹在 customX/customY（拖测试卡设定）；关 = 按 corner 六段
    int customX = 0; // 自定义锚点：卡片视觉左上角（物理 px）；全 0 = 未拖过，先用 corner 锚点
    int customY = 0;
    bool pauseOnHover = true;
    bool avatarBtn = false; // 卡片悬停时显示「获取头像」按钮（规则页开关，默认关）
    bool gpuRealtime = true;   // GPU 实时渲染开关（默认开）：开 = GPU z-order 实时模糊；关 = CPU 静态快照
    int renderIntervalMs = 50; // 实时渲染间隔（毫秒，20–200）：GPU 路径重采样背景的间隔
    bool stackPaging = false; // 堆叠翻页：多张卡叠一摞，滚轮翻牌+弹簧吸附（试验功能，默认关）
    bool demoHold = false;    // 演示卡：不自动超时，留着慢慢翻
};

class ToastHost {
public:
    static ToastHost& Get();

    bool Create(HINSTANCE instance);
    HWND Engine() const { return engine_; }

    void SetOptions(const CardOptions& options);
    const CardOptions& Options() const { return options_; }

    // 手动关联的会话头像（会话名 → 图片路径）：微信不提供头像接口，读不到就由用户挑图。
    // 卡片按会话名查表，命中就画这张图，没命中仍画程序图标。只存路径，文件改了下次重载即生效。
    void SetAvatars(std::vector<std::pair<std::wstring, std::wstring>> table);
    // 会话名查头像文件（不区分大小写）；没关联过返回空。
    std::wstring AvatarFor(const std::wstring& chat) const;

    void Show(Notice notice); // UI 线程
    // 「自定义位置」测试卡的方向键微调（屏幕像素偏移），立即写回锚点。
    void MoveTestCardBy(int dx, int dy);
    void DismissAll();
    void Tick();
    void SetPaused(bool paused) { paused_ = paused; }
    bool Paused() const { return paused_; }
    void ApplyTheme();

    // 堆叠翻页：滚轮推一下（正/负为方向），由 Tick 里的弹簧吸附到整卡。
    void PushStack(int wheelDelta);
    bool IsCardWindow(HWND h) const;

    // 卡片上点“不再提醒”时回调（参数是会话名），由主程序写进 mute_chats。
    using MuteHandler = std::function<void(const std::wstring&)>;
    void SetMuteHandler(MuteHandler handler) { muteHandler_ = std::move(handler); }

    // 卡片上点「获取头像」时回调（会话名 + 通知所属微信 pid），由主程序先跳转会话再抓头像。
    using AvatarHandler = std::function<void(const std::wstring&, unsigned long)>;
    void SetAvatarHandler(AvatarHandler handler) { avatarHandler_ = std::move(handler); }

    // 「自定义位置」：拖动测试卡松手时回调（参数是卡片视觉左上角，物理像素），由主程序写进配置。
    using PosHandler = std::function<void(int, int)>;
    void SetPosHandler(PosHandler handler) { posHandler_ = std::move(handler); }

    // explorer 重启 / 睡眠唤醒后任务栏重建，托盘图标会连同任务栏一起消失，
    // 必须由程序重新 NIM_ADD。TaskbarCreated 是同步广播到窗口过程的，主循环收不到。
    using TaskbarResetHandler = std::function<void()>;
    void SetTaskbarResetHandler(TaskbarResetHandler handler) { taskbarResetHandler_ = std::move(handler); }

private:
    struct Item;
    struct Painter;

    void Relayout();
    bool StepStack(float dtMs); // 堆叠翻页物理：true = 还在动
    void Dismiss(Item& item);
    void DestroyItem(Item& item);
    void RebuildForRenderPath(Item& item); // GPU/CPU 渲染模式切换：窗口样式互斥，须重建
    void Paint(Item& item);
    void PaintMac(Item& item);
    void Present(Item& item);
    void HotZones(const Item& item, RECT& close, RECT& mute, RECT& avatar) const;
    bool ShouldShowAvatarButton(const Item& item) const; // 已有头像/来源图片时不再显示抓取按钮
    bool WorkArea(RECT& out) const;
    static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK EngineProc(HWND, UINT, WPARAM, LPARAM);

    HINSTANCE instance_ = nullptr;
    HWND engine_ = nullptr;
    CardOptions options_{};
    std::vector<std::pair<std::wstring, std::wstring>> avatars_;
    std::vector<std::unique_ptr<Item>> items_;
    std::unique_ptr<Painter> painter_;
    MuteHandler muteHandler_;
    AvatarHandler avatarHandler_;
    TaskbarResetHandler taskbarResetHandler_;
    PosHandler posHandler_;
    bool paused_ = false;
    bool dark_ = true;
    float scale_ = 1.0f;

    // 堆叠翻页状态（Atrium 风格）：stackPos 是「最前卡」的浮点下标，滚轮给速度，
    // 摩擦衰减后由临界阻尼弹簧吸附到整数卡；首尾允许少量越界再弹回。
    float stackPos_ = 0, stackVel_ = 0, stackGoal_ = -1;
    int stackFrom_ = 0;
    bool stackMoving_ = false;
    ULONGLONG stackFollow_ = 0; // 触控板细步：跟手结束后吸附
    int stackFront_ = 0;        // 当前最前卡（绘制/命中用）
    std::vector<HWND> lastZOrder_; // 上次已应用的 Z 序，仅在变化时重排（避免每帧 SetWindowPos 抖动）
    ULONGLONG stackLastPush_ = 0;

    // 桌面快照：只在屏幕上没有卡片时截一张，各卡从中裁自己那块做模糊。
    // 若改成每张卡在 Paint 里现截，拍到的会是上一张卡片（新卡正好落在旧卡的位置），
    // 模糊背景就成了一张卡片自己的残影，看起来“怎么调都没效果”。
    std::vector<unsigned char> desk_; // BGRA，自上而下
    int deskX_ = 0, deskY_ = 0, deskW_ = 0, deskH_ = 0;
    bool deskValid_ = false;
    bool GrabDesktop();

    // GPU 后台自愈：启动瞬间 DDA 探测偶发全黑会永久回退 CPU（initTried_ 守卫只试一次）。
    // 每 5s 重试一次 DDA，成功则把已显示卡片重建回 GPU 路径；兼容模式下不重试。
    ULONGLONG lastGpuRetryMs_ = 0;
    static constexpr DWORD kGpuRetryIntervalMs = 5000;
};

} // namespace wcn
