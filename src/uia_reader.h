// 微信会话列表读取线程（UI Automation，只读）。
// 微信不发布 Windows 通知；其主窗口的会话列表（mmui::ChatSessionCell）可经 UIA 读到：
// 会话名、未读数 "[N条]"、最新消息摘要、是否静音。名称/结构/窗口事件唤醒读取线程，
// 两秒兜底轮询覆盖不上报事件的 provider。第一次读取只建基线，之后未读数上升才出卡片。
// 窗口收进托盘后，之前持有的行仍可 BuildUpdatedCache 读到，因此卡片继续来。
#pragma once

#include "wechat_parse.h"

#include <windows.h>

#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

namespace wcn {

// 会话列表的一行，供设置面板列出“可指定不显示”的会话。
struct ChatItem {
    std::wstring name;
    int unread = 0;
    bool muted = false;
};

class WeChatSource {
public:
    using NoticeSink = std::function<void(Notice)>;
    using StatusSink = std::function<void(int unread)>;

    WeChatSource(NoticeSink notices, StatusSink status);
    ~WeChatSource();
    WeChatSource(const WeChatSource&) = delete;
    WeChatSource& operator=(const WeChatSource&) = delete;

    void SetBlockOfficial(bool on);
    void SetPostCards(bool on);
    // 首次建立基线时，是否把已存在的未读也弹出来（默认开）。
    void SetNotifyExisting(bool on);
    // 静音（免打扰）会话是否也弹卡片（默认开）。
    void SetNotifyMuted(bool on);
    // notify_muted=0 时，命中 @我 的免打扰会话是否破例（默认关，保持原逻辑）。
    // 微信在前台时是否也弹卡片（默认关：不打扰）。
    void SetNotifyFocused(bool on);
    // 摘要里有「@我」标记时，即使会话在「不显示的会话」里也弹（默认开）。
    void SetNotifyAtMe(bool on);
    // 微信红包特别提醒：红包消息破静音和「不显示的会话」（默认关）。
    void SetNotifyRedPacket(bool on);
    // 只显示「关注的会话」：其它一律不弹，优先级最高（默认关）。
    void SetWatchOnly(bool on);
    // 我的昵称/别名（my_names）：用于识别「@阿阿阿默」这种按名字 @ 的写法。
    void SetMyNames(std::vector<std::wstring> names);
    // 只处理会话列表前 N 行（默认 20）。
    void SetMaxRows(int rows);
    // 定时读取会话列表的间隔（秒，1–60）。改完立刻按新间隔跑。
    void SetPollInterval(int seconds);
    // 定时读取开关：关掉后不再按间隔读列表，只保留事件驱动（任务栏闪烁秒读）那一条路。
    void SetPollEnabled(bool on);
    // 指定会话不显示通知（按会话名匹配，改完立即生效）。
    void SetMuteChats(std::vector<std::wstring> names);
    // 关注的会话/关键词：命中就提醒（可破 SetMuteChats 的拦截），不再当白名单用。
    void SetWatchChats(std::vector<std::wstring> names);
    // 内容关键词：消息摘要包含任一关键词就提醒，优先级与超关注一致（可破静音；破不了不显示名单，
    // 那由 SetMuteKwNotify 单独放行）。开关关闭时传空列表（面板层已合并处理）。
    void SetWatchKeywords(std::vector<std::wstring> keywords);
    // 「触发关键词时提醒」（不显示名单的唯一破例）：开启后名单里的会话内容命中关键词仍弹卡。
    void SetMuteKwNotify(bool on);
    // 来源列表里每条实例的「显示通知」勾选（来源页行内勾选框）。勾掉 = 该实例只识别不弹卡。
    // 键 = (pid, 进程名)：pid 精确匹配优先，进程名兜底（同名多来源任一勾选即通知）；名单外一律通知。
    void SetSourceNotify(std::vector<std::tuple<unsigned long, std::wstring, bool>> notify);
    // 抽取「累计收到的新消息数」（含随后被名单/勿扰/静音屏蔽、不通知的）。取出后清零。
    // 主线程在打开/刷新仪表盘及退出时取一次并入 stats，避免逐条 IO。
    unsigned long long TakeReceived();
    // 最近一次读到的会话列表（还没读到过就是空的）。
    std::vector<ChatItem> Snapshot() const;
    // 滚动微信会话列表，把全部会话名读一遍（不受窗口高度限制）。最多 maxRows 个。
    // 会在微信里真滚动，读完滚回顶部；期间 Run 暂停读取，避免把滚进来的未读当成新消息。
    std::vector<std::wstring> ScanAllChats(int maxRows);
    void Wake();
    // 设置面板取数专用唤醒：关掉定时读取（poll_enabled=0）时，面板候选列表靠它拿到
    // 最新快照。标记 2 秒有效；这一轮照常读列表并 Publish，但不产生通知卡片。
    void WakeForPanel();
    bool Reading() const { return reading_; }
    // 该 pid 最近 30 秒内读到过会话列表。Flash 兜底按实例判断：双开时一个实例正常、
    // 另一个读不到，读不到的那个窗口闪烁仍能出通用卡片；全局 reading 做不到这一点。
    // 30 秒宽限也盖掉「微信前台活跃时某轮读空」的瞬时抖动，避免误发通用卡片。
    bool PidRecentlyRead(unsigned long pid) const;
    bool PidRecentlyReadWithin(unsigned long pid, unsigned long ms) const; // 闪烁兜底延迟判定：可自定义窗口

private:
    void Run();
    void Publish(const std::vector<std::pair<std::wstring, WeChatRow>>& rows);

    NoticeSink notices_;
    StatusSink status_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> reading_{false};
    std::atomic<bool> blockOfficial_{false};
    std::atomic<bool> postCards_{true};
    std::atomic<bool> notifyExisting_{true};
    std::atomic<bool> notifyMuted_{true};
    std::atomic<bool> notifyFocused_{false};
    std::atomic<bool> notifyAtMe_{true};
    std::atomic<bool> notifyRedPacket_{false};
    std::atomic<bool> watchOnly_{false};
    std::atomic<bool> muteKwNotify_{false};
    std::atomic<int> maxRows_{20};
    std::atomic<int> pollSeconds_{2};   // 定时读取间隔（秒）
    std::atomic<bool> pollEnabled_{true}; // 定时读取开关
    std::atomic<bool> wakePending_{false};
    std::atomic<ULONGLONG> panelFetchUntil_{0}; // 面板取数临时唤醒的到期时刻（GetTickCount64）
    std::atomic<bool> scanning_{false}; // 设置面板正在滚动全量扫描：Run 让路
    std::atomic<unsigned long long> received_{0}; // 累计收到新消息（过滤前计数，含被屏蔽的）
    HANDLE wake_ = nullptr;
    void* thread_ = nullptr;

    mutable std::mutex muteMutex_;
    std::vector<std::wstring> mute_;
    std::vector<std::wstring> watch_;
    std::vector<std::wstring> watchKw_; // 内容关键词（摘要包含即提醒）
    std::vector<std::wstring> myNames_; // my_names：我的昵称，用来认「@阿阿阿默」
    mutable std::mutex snapMutex_;
    std::vector<ChatItem> snapshot_;
    mutable std::mutex readMu_;
    std::map<DWORD, ULONGLONG> lastReadByPid_; // pid -> 最近一次读到会话列表的时刻（GetTickCount64）
};

// 一次性读取当前微信会话列表，供 --dump 自检用（在调用线程上完成，需已 CoInitialize）。
std::wstring DumpLiveChats();

// 一键诊断（--diag）：程序/系统/微信版本与权限、窗口类名、UIA 各类名命中数、
// 行数、首几行原文与解析结果、ListItem 类名分布。用来定位「别人那边读不到」。
std::wstring BuildDiagnostics();

// 额外的微信进程名（多开改名的 exe，不带 .exe），动态配置，线程安全。
// 默认的 Weixin.exe / WeChat.exe 始终识别，这里只补充改名实例；改完立即对下轮扫描生效。
void SetExtraWeChatProcs(std::vector<std::wstring> names);

// 正在运行的 Weixin.exe 路径；用于演示/取图标，找不到返回空。
std::wstring FindWeChatExe();

// 「来源」页识别：列出当前所有微信进程 {pid, exe 完整路径, 是否有可见主窗口}。
// 有可见窗口的实例才读得到 UIA 会话树，双击能把它弹到前台。
struct WeChatInstanceInfo {
    unsigned long pid = 0;
    std::wstring exe;
    bool hasWindow = false;
};
std::vector<WeChatInstanceInfo> DetectWeChatInstances();

// 把微信主窗口带到前台。
void ActivateWeChat(unsigned long pid);

// 【定位会话测试】微信已在前台时，按会话名找列表行并用
// LegacyIAccessible.DoDefaultAction() 触发（实测=双击语义，会弹独立会话窗口）。
// 卡片点击后定位微信会话。independent=false：把主窗口会话列表里对应的行选中
// （PostMessage 模拟单击，不挪真实光标）；true：弹独立聊天窗（双击语义）。
// 找不到会话行 / 抢不到前台时静默返回（卡片点击已先 ActivateWeChat，效果退回「只打开微信」）。
void LocateWeChatSession(unsigned long pid, const std::wstring& chat, bool independent = false);

// 窗口所属进程 id。
DWORD WindowPid(HWND h);

// 找当前运行的微信进程并切过去（不依赖调用方知道 pid）。
void ActivateWeChatAny();

// 一次 UIA 遍历，找出目标会话的头像屏幕矩形（优先微信里选中变绿的行；同名只记第一个）。
// 用来做「面板是否挡住截图区域」的预判：没挡住就不必隐藏面板（避免闪一下）。
// 返回 false 表示一个都没找到（微信没开 / 窗口不可见或最小化 / 名字没匹配上）。
struct AvatarRect
{
    std::wstring chat;
    HWND hwnd = nullptr;
    RECT rect{};
    bool selected = false;
};
bool FindAvatarRects(const std::vector<std::wstring>& chats, std::vector<AvatarRect>& out);

// 把微信会话行左侧的头像截下来，存成程序自己的 PNG（<程序数据目录>\avatars\<hash>.png），
// 成功时 outPath 是文件路径。只在微信窗口可见、且没被别的窗口盖住时才成功；
// 微信 4.x 不提供头像接口（好友头像只存在加密库 head_image.db），所以失败就交给手动选图。
// 必须在有 COM 的线程调用（面板 UI 线程可以，内部会自己 CoInitialize）。
// redDot 非空时带回抓到的头像右上角是否带未读红点角标（建议用户先清理红点后再抓取）。
// failReason 非空时带回失败原因（GrabFail*），给面板提示文案区分「微信不可见」和「被挡住」。
// prefound 非空时先在里面按名字找现成矩形（预扫描结果），找不到再自己做 UIA 查找。
enum { GrabFailNone = 0, GrabFailNoWindow = 1, GrabFailCovered = 2, GrabFailProtected = 3 };
bool GrabChatAvatar(const std::wstring& chat, std::wstring& outPath, bool* redDot = nullptr,
                    int* failReason = nullptr, const std::vector<AvatarRect>* prefound = nullptr);

// 微信主窗口里当前选中的会话名（用户在微信里点过、列表里变绿的那行）；读不到返回空。
std::wstring SelectedWeChatChat();

} // namespace wcn
