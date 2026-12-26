// 设置 / 关于 面板：Win11 风格的自绘卡片窗口（D2D + DWM 圆角）。
#pragma once

#include <windows.h>

#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "card.h"
#include "wechat_parse.h"

namespace wcn {

// 通知模式（render）的取值
inline constexpr int kRenderCard = 0;   // Win11 卡片（外观值用 card_*）
inline constexpr int kRenderToast = 1;  // Windows 系统通知
inline constexpr int kRenderMac = 2;    // 胶囊风格（外观值用 mac_*）
inline constexpr int kRenderCustom = 3; // 自定义（外观值用 custom_*，调滑块时自动切到这里）

// 主题模式（theme）的取值
inline constexpr int kThemeAuto = 0;    // 跟随 Windows 深浅色
inline constexpr int kThemeLight = 1;   // 固定浅色
inline constexpr int kThemeDark = 2;    // 固定深色
inline constexpr int kThemeAdaptive = 3;// 随背景：按通知实际背景深浅决定文字黑白

// 「自定义」那套外观的出厂值（和卡片一致）。用来判断用户是否动过这套值：
// 还没动过就第一次切进「自定义」时从当前那套搬过来，动过之后两套彻底互不干扰。
inline constexpr int kCustomDefRadius = 8;
inline constexpr int kCustomDefOpacity = 95;
inline constexpr int kCustomDefBlur = 0;
inline constexpr int kCustomDefShadow = 30;

// 卡片宽高：样式页「卡片外观」卡里的宽度 / 高度滑块。
// 卡片 / 胶囊 / 自定义各存一套（跟圆角、透明度一样跟着通知模式走）。
inline constexpr int kCardDefWidth = 364, kCardDefHeight = 120;
inline constexpr int kMacDefWidth = 360, kMacDefHeight = 68;
inline constexpr int kCustomDefWidth = 364, kCustomDefHeight = 120;
// 滑块范围：最宽 500px，最高 120px（下限按外观分：卡片 80 / 胶囊 44，见 card.h）

struct AppSettings {
    int render = kRenderCard;   // 通知模式：0 卡片 1 Windows 通知 2 胶囊 3 自定义
    int seconds = 3;  // 通知显示秒数（默认 3）
    int theme = kThemeAuto;    // 主题模式：0 跟随系统 1 浅色 2 深色 3 随背景（按背景定文字色）
    bool autostart = false;
    // 通知显示内容：show_detail 主开关（显示会话名称），下面两个是它的子开关
    bool notifyDetail = true;  // show_detail：显示会话名称（关闭后头像/内容一并失效）
    bool notifyAvatar = true;  // show_avatar：卡片和 Mac 卡显示会话头像
    bool notifyContent = true; // show_content：正文显示消息内容
    int rows = 20;    // 消息获取对话数：每次读取只处理会话列表前 N 行（默认 20）

    // ↓ 「更多设置选项」页：对应 config.ini 里其余可调项
    int maxCards = 4;   // max_cards：同屏最多几张
    bool stackPaging = false; // stack_paging：弹出样式 0 平铺展开 1 堆叠翻页（滚轮翻牌）
    int corner = 1;     // corner：0 左上 1 右下 2 右上 3 左下 4 中上 5 中下
    bool customPos = false; // custom_pos：自定义位置（拖「效果测试」卡片设定，锚点存 custom_x/custom_y）
    // 卡片外观微调：圆角 0–60 px（60 = 全角 / 半圆），背景不透明度 0–100%
    // 默认卡片与胶囊各有一套值，切到哪种就编辑哪套
    int cardRadius = 8;   // card_radius：圆角 px（0–60）
    int cardOpacity = 95; // card_opacity：背景不透明度 %（0–100）
    int cardBlur = 0;     // card_blur：背景模糊（0–50，0 = 不模糊；数值即模糊半径 px）
    int cardShadow = 30;  // card_shadow：投影浓淡 %（0–100，30 = 默认）
    int macRadius = 25;   // mac_radius：胶囊卡圆角 px（0–34，34 = 全角胶囊）
    int macOpacity = 95;  // mac_opacity：胶囊卡不透明度 %
    int macBlur = 0;      // mac_blur：胶囊卡模糊（0–50）
    int macShadow = 30;   // mac_shadow：胶囊卡投影 %（0–100，30 = 默认）
    // 卡片宽高：样式页「卡片外观」卡里的宽度 / 高度滑块（跟圆角一样按外观分套）
    int cardWidth = kCardDefWidth;   // card_width：Win11 卡片宽度 px（200–500）
    int cardHeight = kCardDefHeight; // card_height：Win11 卡片高度 px（95–130）
    int macWidth = kMacDefWidth;     // mac_width：胶囊卡宽度 px（200–500）
    int macHeight = kMacDefHeight;   // mac_height：胶囊卡高度 px（44–120）
    // 「自定义」那套外观值：跟卡片/胶囊各存一套，调样式滑块时自动切到这个模式
    int customStyle = 0;  // custom_style：自定义用哪种形态 0 = Win11 卡片 1 = 胶囊
    int customRadius = 8;    // custom_radius：圆角 px（0–60）
    int customOpacity = 95;  // custom_opacity：背景不透明度 %（0–100）
    int customBlur = 0;      // custom_blur：背景模糊（0–50）
    int customShadow = 30;   // custom_shadow：投影浓淡 %（0–100）
    int customWidth = kCustomDefWidth;   // custom_width：宽度 px（200–500）
    int customHeight = kCustomDefHeight; // custom_height：高度 px（卡片 95–130 / 胶囊 44–120）
    bool pauseOnHover = true;   // pause_on_hover：鼠标停在卡片上时不消失
    bool blockOfficial = false; // block_official：不显示公众号/订阅号消息
    bool readyCard = true;      // ready_card：启动后弹一张“已开始监听”
    bool notifyExisting = true; // notify_existing：启动时把已存在的未读也弹出来
    bool notifyMuted = true;    // notify_muted：静音会话也弹
    bool notifyFocused = false; // notify_when_focused：微信在前台时也弹

    // 规则页「消息获取」卡：定时读取微信会话列表
    bool pollEnabled = true;  // poll_enabled：关闭后不再定时读列表（只剩闪烁秒读这条即时通道）
    int pollSeconds = 2;      // poll_seconds：定时读取间隔（秒，1–60）
    int renderIntervalMs = 50; // render_interval_ms：实时渲染间隔（毫秒，20–200）；CPU 渲染模式下不生效
    bool flashGrab = false;    // flash_grab：任务栏图标闪烁时立刻抢读一轮
    bool cardAvatarBtn = false; // card_avatar_btn：通知卡片上显示「获取头像」按钮（点一下自动抓取并绑定会话头像）
    bool gpuRealtime = true;   // gpu_realtime：GPU 实时渲染（默认开）；关 = CPU 静态快照

    // 勿扰模式：系统进入专注/勿扰、或前台有全屏应用时不弹卡片
    bool dndSystem = false;     // dnd_system
    bool dndFullscreen = false; // dnd_fullscreen
    // at_me_break_dnd：上面两项拦截时，@我 的消息仍然弹（需 notify_at_me=1）
    bool atMeBreakDnd = false;

    // notify_at_me：摘要里有「@我」标记时，即使会话在「不显示的会话」里也提醒
    bool notifyAtMe = true;
    // notify_red_packet：微信红包特别提醒，红包消息破静音和「不显示的会话」
    bool notifyRedPacket = false;

    // watch_only：只弹「超关注名单」命中，其余一律不弹。优先级最高，连 @我 / 红包 / 免打扰都不例外
    bool watchOnly = false;
    // mute_kw_notify：「不显示的会话」页的「触发会话中的内容时会提醒」开关。不显示名单是绝对屏蔽，
    // 这是唯一破例：开启后名单里的会话若消息内容命中关键词仍弹卡
    bool muteKwNotify = false;

    // my_names：我的微信昵称/别名（更多设置选项页可编辑），用来认「@昵称」这种 @我
    std::vector<std::wstring> myNames;

    // mute_chats：点名不显示通知的会话（按会话名匹配）
    std::vector<std::wstring> muteChats;
    // watch_chats：关注的会话/关键词；命中即提醒，能破 mute_chats（不是白名单）
    std::vector<std::wstring> watchChats;
    // content_keywords：会话中的内容关键词（消息摘要包含任一关键词即提醒）
    std::vector<std::wstring> contentKeywords;
    // super_remind：「免打扰会话也提醒」开关（原超级提醒）。开启后内容关键词命中即提醒，微信免打扰也弹；
    // 「不显示的会话」名单不受它影响（那由 mute_kw_notify 单独控制）
    bool superRemind = false;

    // wechat_procs：额外的微信进程名（多开改名的 exe，如 Weixi1/Weixi2），不带 .exe 后缀。
    // 默认的 Weixin.exe / WeChat.exe 永远内置识别，这里只补充改名实例。
    std::vector<std::wstring> wechatProcs;

    // avatars：手动关联的会话头像（会话名 → 图片文件路径）。
    // 微信不提供头像接口，缓存文件名是哈希、和会话对不上，只能由用户在「会话头像」页挑图；
    // 卡片按会话名查这张表，命中就画这张图，没命中仍画程序图标。
    std::vector<std::pair<std::wstring, std::wstring>> avatars;

    // sources：「来源」页维护的多开微信实例标识（见 wechat_parse.h::SourceEntry）。
    // 命中来源时卡片标题加 [标题] 前缀、头像换成自定义图片。存 sources.txt。
    std::vector<SourceEntry> sources;

// 来源标题在通知卡片上的显示位置：0 会话前（标题 会话名）1 会话后 2 标题栏 3 时间旁
int sourceTitlePos = 0;
// 来源标题和会话名之间的分隔符：全局统一，默认一个空格；留空也按空格处理
std::wstring sourceSep = L" ";

// 点击通知卡片时的行为（规则页「点击通知时」卡）：
// 0 跳转到微信会话窗口（默认）：打开微信主窗并把对应会话行选中
// 1 显示独立会话窗口：打开微信后直接弹出该会话的独立聊天窗
int clickOpen = kClickOpenLocate;  // click_open
};

using SettingsChanged = std::function<void(const AppSettings&)>;

// 点“测试”时回调，由主程序弹一条示例通知。
using SettingsPreview = std::function<void()>;
// 「自定义位置」开启时用方向键微调测试卡：参数 dx,dy 为屏幕像素偏移。
using SettingsPreviewMove = std::function<void(int, int)>;
void SetPreviewMove(SettingsPreviewMove fn);

// 取当前微信会话列表（给「不显示的会话」页当候选）。读不到就返回空。
using SettingsChats = std::function<std::vector<std::wstring>()>;

// 点「刷新」时调：主程序在后台滚动微信列表扫一遍全部会话（微信只暴露可见行），
// 读完用 RefreshSettingsChats 把结果送回来。
using SettingsDeepScan = std::function<void()>;

// 「来源」页「识别」按钮：返回当前检测到的微信实例。
// 由主程序注册（进程枚举 + 可见窗口判定都在这里），面板只负责展示和交互。
struct SourceInstance {
    unsigned long pid = 0;
    std::wstring exe;      // exe 完整路径
    bool hasWindow = false; // 有可见主窗口 = UIA 可读、双击能弹前台
};
using SettingsInstances = std::function<std::vector<SourceInstance>()>;
void SetInstancesProvider(SettingsInstances provider);

// 「来源」页「测试识别」：主程序构造一条假消息走完整投递链，卡片能带 [来源标题] 和自定义头像。
using SettingsTestSource = std::function<void(const wcn::SourceEntry&)>;
void SetTestSource(SettingsTestSource fn);

// 打开设置卡片（已打开则只切到前台）。
// onChats 为空时「不显示的会话」页只能显示已屏蔽的名字。
void OpenSettings(HWND owner, const AppSettings& initial, SettingsChanged onChange, SettingsPreview onPreview = {},
                  SettingsChats onChats = {}, SettingsDeepScan onDeepScan = {});

// 设置面板当前是否打开（主程序后台改动 cfg 前用来避开面板持有的旧副本回写）。
bool SettingsPanelOpen();

// 后台扫描读完：把完整会话列表交给面板（任意线程可调，内部 PostMessage 到 UI 线程）。
void RefreshSettingsChats(std::vector<std::wstring> names);

// 外部（卡片上的“不再提醒”）改了屏蔽名单后，把面板里的副本同步过来。
void RefreshSettingsMutes(const std::vector<std::wstring>& names);

// 外部（卡片上的“获取头像”）抓到新头像后，把面板里的头像表同步过来，
// 避免面板里过期的副本在下次 changed 回写时把新绑定冲掉。
void RefreshSettingsAvatars(const std::vector<std::pair<std::wstring, std::wstring>>& avatars);

// 关于页「检查更新」回调：由主程序注册，点击后由主程序异步检查并提示。
using UpdateCheck = std::function<void(HWND)>;
void SetUpdateCheck(UpdateCheck fn);
// 更新结果状态行：显示在关于页三个按钮下方（不是弹窗）。ok=true 用强调色，false 用警示色。
void SetUpdateStatus(const std::wstring& text, bool ok);
// 更新下载进度：任意线程可调用。-1=隐藏，0~100=百分比。
void SetUpdateProgress(int percent);
// 更新决策弹窗：面板内自绘确认框（关于页同款风格）。lines 支持多行；
// cb 在用户点「是 / 否」后于 UI 线程回调，参数是是否确认。
void ShowUpdateConfirm(const std::wstring& title, const std::vector<std::wstring>& lines,
                       const std::wstring& yesText, const std::wstring& noText, std::function<void(bool)> cb);

// 仪表盘：状态 + 统计 + 控制按钮（托盘双击打开）。
struct DashboardState {
    bool running = false;          // 通知是否在监听（false = 已停止）
    unsigned long long totalMsgs = 0;  // 总消息（尝试投递，含被勿扰拦截）
    unsigned long long total = 0;      // 总处理消息（成功弹窗）
    unsigned long long todayMsgs = 0;  // 今日总消息（今日尝试投递）
    unsigned long long today = 0;      // 今日处理消息（今日成功弹窗）
};
using DashboardProvider = std::function<DashboardState()>;
void SetDashboardProvider(DashboardProvider provider);
// 动作回调：id 0=启动通知 1=停止通知 2=启动微信 3=打开设置
using DashboardAction = std::function<void(int id)>;
void SetDashboardAction(DashboardAction action);
void OpenDashboard(HWND owner);
void RefreshDashboard();
// 每日消息统计面板（独立窗口：4 视图按钮切换 柱状/趋势/热力/指标卡）。
void OpenDailyStats(HWND owner);
// 仪表盘内自绘确认框（复用关于页确认弹窗风格）。面板未开时自动打开。
void ShowDashboardConfirm(const std::wstring& title, const std::vector<std::wstring>& lines,
                          const std::wstring& yesText, const std::wstring& noText, std::function<void(bool)> cb);

// 打开关于卡片。
void OpenAbout(HWND owner);
void OpenDonate(HWND owner);
void OpenDonateRank(HWND owner);

// 打开「实现原理」卡片（托盘右键菜单，排在「关于」上面）。
// 纯说明页，只读不交互，只有标题栏和关闭按钮。
void OpenPrinciple(HWND owner);

// 打开「添加微信进程」卡片：上方文本框输入进程名（可带或不带 .exe，保存时统一去掉），
// 下方列出已添加的进程名，点 × 删除。样式与设置面板一致。
// onChange 在增删后回调，主程序负责落盘并同步给读取线程。
void OpenProcs(HWND owner, const std::vector<std::wstring>& initial, SettingsChanged onChange);

// 是否有面板正在显示（用于决定托盘菜单状态）。
bool PanelsOpen();

// 关掉所有面板（退出前调用）。
void CloseAllPanels();

} // namespace wcn
