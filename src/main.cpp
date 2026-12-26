// WeChatNotify：把微信新消息显示为 Win11 风格的桌面卡片。
// 读取走 UI Automation（只读，不改微信、不注入），渲染走 Direct2D + 分层窗口。
#include "card.h"
#include "log.h"
#include "resource.h"
#include "settings.h"
#include "stats.h"
#include "toast.h"
#include "traymenu.h"
#include "uia_reader.h"
#include "a11y_panel.h"
#include "update.h"

#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <hstring.h>
#include <roapi.h>
#include <winstring.h>
#include <windows.foundation.h>
#include <windows.ui.shell.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cwchar>
#include <map>
#include <thread>
#include <string>
#include <tuple>
#include <vector>

namespace {

constexpr UINT kTrayMessage = wcn::kTrayCallback;
constexpr UINT kMenuPause = 1, kMenuSettings = 2, kMenuExit = 4, kMenuTest = 5, kMenuAbout = 6,
               kMenuConfig = 7, kMenuDiag = 8, kMenuProcs = 9, kMenuA11yPatch = 10, kMenuPrinciple = 11,
               kMenuDonate = 12, kMenuStackPaging = 13, kMenuStackDemo = 14,
               kMenuDailyStats = 15;
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValue[] = L"WeChatNotify";

// Flash 兜底：微信主窗口在任务栏闪烁 = 有新消息。仅当 UIA 会话列表从未读到时启用；
// 一旦列表可读，就完全交给原来的读取线程，避免重复弹卡。
constexpr DWORD kFlashCardGapMs = 5000; // 闪烁连续发，5 秒内只出一张卡

// 关于页「检查更新」：后台线程把结果 PostMessage 回 UI 线程（WM_APP+4 检查 / +5 下载 / +6 进度），
// 堆对象由 UI 分支 unique_ptr 接管；检查/下载都不阻塞面板。
constexpr UINT kUpdateCheckedMsg = WM_APP + 4;
constexpr UINT kUpdateDownloadedMsg = WM_APP + 5;
constexpr UINT kUpdateProgressMsg = WM_APP + 6; // wParam = 百分比 0~100
struct UpdateResult {
    wcn::ReleaseInfo info;  // 检查阶段用
    std::wstring path;      // 下载阶段用
    std::wstring error;
    bool ok = false;
    bool newer = false;
};

// HSHELL_FLASH / HSHELL_REDRAW 的 lParam 是窗口句柄（RegisterShellHookWindow 投递到窗口过程）。
bool IsWeChatFlashWindow(HWND h, const std::vector<std::wstring>& extraProcs)
{
    if (!IsWindow(h) || GetAncestor(h, GA_ROOT) != h)
        return false;
    wchar_t cls[128]{};
    GetClassNameW(h, cls, 128);
    if (!wcsstr(cls, L"QWindowIcon") && !wcsstr(cls, L"mmui::MainWindow"))
        return false;
    wchar_t title[128]{};
    GetWindowTextW(h, title, 128);
    if (!wcsstr(title, L"微信") && !wcsstr(title, L"Weixin") && !wcsstr(title, L"WeChat"))
        return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (!pid)
        return false;
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc)
        return false;
    wchar_t path[MAX_PATH]{};
    DWORD len = MAX_PATH;
    const BOOL ok = QueryFullProcessImageNameW(proc, 0, path, &len);
    CloseHandle(proc);
    if (!ok)
        return false;
    const wchar_t* file = wcsrchr(path, L'\\');
    file = file ? file + 1 : path;
    if (_wcsicmp(file, L"Weixin.exe") == 0 || _wcsicmp(file, L"WeChat.exe") == 0)
        return true;
    for (const auto& name : extraProcs) {
        if (name.empty())
            continue;
        std::wstring exe = name;
        if (exe.size() < 4 || _wcsicmp(exe.substr(exe.size() - 4).c_str(), L".exe") != 0)
            exe += L".exe";
        if (_wcsicmp(file, exe.c_str()) == 0)
            return true;
    }
    return false;
}

struct Config {
    int timeout = 3;
    int rows = 20;   // 消息获取对话数：每次只处理会话列表前 N 行（默认 20）
    int maxCards = 4;
    int corner = 1;
    bool customPos = false; // custom_pos：自定义位置（拖效果测试卡设定的任意位置）；关 = 按 corner 六段
    int customX = 0;        // custom_x / custom_y：自定义锚点，卡片视觉左上角（物理 px），全 0 = 未拖过
    int customY = 0;
    int cardRadius = 8;   // card_radius：卡片圆角 px（0–60，60 = 全角）
    int cardOpacity = 95; // card_opacity：卡片背景不透明度 %（0–100）
    int cardBlur = 0;     // card_blur：背景模糊（0–50，数值即模糊半径 px）
    int cardShadow = 30;  // card_shadow：投影浓淡 %（0–100）
    int macRadius = 25;   // mac_radius：胶囊卡圆角 px（0–34，34 = 全角胶囊）
    int macOpacity = 95;  // mac_opacity：胶囊卡不透明度 %（0–100）
    int macBlur = 0;      // mac_blur：胶囊卡模糊（0–50）
    int macShadow = 30;   // mac_shadow：胶囊卡投影 %（0–100）
    // 卡片宽高：样式页「卡片外观」卡里的宽度 / 高度滑块（跟圆角一样按外观分套）
    int cardWidth = 364;  // card_width：Win11 卡片宽度 px（200–500）
    int cardHeight = 120; // card_height：Win11 卡片高度 px（95–130）
    int macWidth = 360;   // mac_width：胶囊卡宽度 px（200–500）
    int macHeight = 68;   // mac_height：胶囊卡高度 px（44–120）
    // 「自定义」那套外观值：跟卡片、胶囊各存一份，调样式滑块时自动切到这一档
    int customStyle = 0;    // custom_style：自定义用哪种形态 0 = Win11 卡片 1 = 胶囊
    int customRadius = 8;   // custom_radius：自定义圆角 px（0–60）
    int customOpacity = 95; // custom_opacity：自定义不透明度 %
    int customBlur = 0;     // custom_blur：自定义模糊（0–50）
    int customShadow = 30;  // custom_shadow：自定义投影 %（0–100，30 = 默认）
    int customWidth = 364;  // custom_width：自定义宽度 px（200–500）
    int customHeight = 120; // custom_height：自定义高度 px（卡片 95–130 / 胶囊 44–120）
    int theme = 0;   // 0 跟随系统 1 浅色 2 深色 3 随背景（按通知实际背景定文字黑白）
    int render = 0;  // 0 默认通知（自绘卡片） 1 Windows 通知 2 胶囊 3 自定义
    bool blockOfficial = false;
    bool pauseOnHover = true;
    bool notifyExisting = true;
    bool notifyMuted = true;
    bool readyCard = true;
    bool notifyFocused = false;
    bool autostart = false;
    bool notifyDetail = true;  // show_detail：通知显示会话名称（关闭后不带会话名，子开关一并失效）
    bool notifyAvatar = true;  // show_avatar：卡片和 Mac 卡显示会话头像
    int sourceTitlePos = 0;    // 来源标题显示位置：0 会话前 1 会话后 2 标题栏 3 时间旁
    std::wstring sourceSep = L" "; // 来源标题与会话名之间的分隔符（全局，空 = 空格）
    int clickOpen = 0;         // click_open：点击通知时 0 跳转到微信会话窗口（默认）1 显示独立会话窗口
    bool notifyContent = true; // show_content：正文显示消息内容
    bool dndSystem = false;     // 1 = 系统进入专注/勿扰时不弹
    bool dndFullscreen = false; // 1 = 前台有全屏应用时不弹
    bool atMeBreakDnd = false;  // 1 = 上面两项拦截时，@我 的消息仍然弹（需 notify_at_me=1）
    bool notifyAtMe = true;     // 1 = 摘要里有「@我」时，即使会话在「不显示的会话」里也弹
    bool notifyRedPacket = false; // 1 = 微信红包特别提醒，红包破静音和「不显示的会话」
    bool watchOnly = false;     // 1 = 只弹超关注名单，其余一律不弹（优先级最高，@我/红包也不破例）
    bool muteKwNotify = false;  // mute_kw_notify：「触发会话中的内容时会提醒」。不显示名单绝对屏蔽的唯一破例：
                                // 开启后名单里的会话若消息内容命中 watch_keywords 仍弹卡
    bool flashGrab = false;     // 1 = 收到任务栏闪烁立即抢读（聊天窗开着时抢在微信清零未读之前），默认关
    bool cardAvatarBtn = false; // card_avatar_btn：通知卡片悬停时显示「获取头像」按钮（在「不再提醒」左边）
    bool gpuRealtime = true;    // gpu_realtime：GPU 实时渲染（默认开）；关 = CPU 静态快照
    bool stackPaging = false;   // stack_paging：堆叠翻页（试验）；关 = 普通逐张排列
    bool pollEnabled = true;    // poll_enabled：1 = 定时读微信会话列表；0 = 只留闪烁秒读
    int pollSeconds = 2;        // poll_seconds：定时读取间隔（秒，1–60）
    int renderIntervalMs = 50;  // render_interval_ms：实时渲染间隔（毫秒，20–200）
    std::vector<std::wstring> muteChats;  // 指定不显示通知的会话（按会话名匹配）
    std::vector<std::wstring> watchChats; // 超关注名单：会话名/发送者名整名相等才提醒（可破静音；破不了不显示名单），不是白名单
    std::vector<std::wstring> watchKeywords; // watch_keywords：消息内容关键词（摘要包含即提醒，配合 super_remind / mute_kw_notify）
    bool superRemind = false;                // super_remind：免打扰会话也提醒开关（内容关键词生效的总开关）
    std::vector<std::wstring> myNames;    // my_names：我的昵称/别名，用来认「@昵称」这种 @我
    std::vector<std::wstring> wechatProcs; // wechat_procs：额外的微信进程名（多开改名），不带 .exe
    // 「显示通知」勾选已移到来源列表（SourceEntry::notify），旧配置 wechat_procs 的 ! 后缀读到即剥掉
    // 会话头像：会话名 → 图片路径。单独存在 avatars.txt 里（名字里可能有空格、| 和 =，
    // 塞进 ini 的 key/value 会坏格式），由「会话头像」页维护。
    std::vector<std::pair<std::wstring, std::wstring>> avatars;
    // 多开来源标识：由「来源」页维护，存 sources.txt（字段含空格/路径，同样不进 ini）。
    std::vector<wcn::SourceEntry> sources;
};

std::wstring ConfigPath() { return wcn::AppDataDir() + L"\\config.ini"; }

int ReadInt(const std::wstring& text, const wchar_t* key, int fallback)
{
    const std::wstring k = std::wstring(key) + L"=";
    const size_t at = text.find(L"\n" + k);
    const size_t start = at != std::wstring::npos ? at + 1 : (text.starts_with(k) ? 0 : std::wstring::npos);
    if (start == std::wstring::npos)
        return fallback;
    return _wtoi(text.c_str() + start + k.size());
}

std::wstring ReadStr(const std::wstring& text, const wchar_t* key)
{
    const std::wstring k = std::wstring(key) + L"=";
    size_t start = std::wstring::npos;
    if (text.starts_with(k))
        start = 0;
    else {
        const size_t at = text.find(L"\n" + k);
        if (at != std::wstring::npos)
            start = at + 1;
    }
    if (start == std::wstring::npos)
        return {};
    start += k.size();
    size_t end = text.find_first_of(L"\r\n", start);
    std::wstring v = text.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
    while (!v.empty() && (v.back() == L' ' || v.back() == L'\t'))
        v.pop_back();
    return v;
}

int CornerFromString(const std::wstring& corner)
{
    if (corner == L"top-right")
        return 2;
    if (corner == L"bottom-left")
        return 3;
    if (corner == L"top-left")
        return 0;
    if (corner == L"center-top")
        return 4;
    if (corner == L"center-bottom")
        return 5;
    return 1; // bottom-right
}

Config LoadConfig()
{
    Config cfg;
    const std::wstring path = ConfigPath();
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        const std::wstring defaults =
            L"# WeChatNotify 配置（改动后下次启动生效）\r\n"
            L"# render: card = Win11 卡片，toast = Windows 通知，mac = 胶囊风格，custom = 自定义（独立一套外观值）\r\n"
            L"render=card\r\n"
            L"# timeout: 通知显示秒数\r\n"
            L"timeout=3\r\n"
            L"# rows: 消息获取对话数（只处理会话列表的前 N 行）\r\n"
            L"rows=20\r\n"
            L"# stack_paging: 1 = 堆叠翻页（滚轮翻牌，试验功能）\r\n"
            L"stack_paging=0\r\n"
            L"# max_cards: 同屏最多几张\r\n"
            L"max_cards=4\r\n"
            L"# corner: bottom-right / top-right / bottom-left / top-left / center-top / center-bottom\r\n"
            L"corner=bottom-right\r\n"
            L"# theme: auto / light / dark / adaptive（adaptive = 按通知实际背景定文字黑白）\r\n"
            L"theme=auto\r\n"
            L"# block_official: 1 = 不显示公众号/订阅号的消息\r\n"
            L"block_official=0\r\n"
            L"# pause_on_hover: 1 = 鼠标停在卡片上时不自动消失\r\n"
            L"pause_on_hover=1\r\n"
            L"# custom_pos: 1 = 自定义位置（点开关即弹测试卡，鼠标拖动或方向键移动，Shift+方向键 1px 微调）\r\n"
            L"custom_pos=0\r\n"
            L"# custom_x / custom_y: 自定义位置锚点（拖动后自动写入，一般不用手改）\r\n"
            L"custom_x=0\r\n"
            L"custom_y=0\r\n"
            L"# notify_existing: 1 = 启动时把已经存在的前几条未读也弹出来\r\n"
            L"notify_existing=1\r\n"
            L"# notify_muted: 1 = 免打扰（静音）会话也弹；0 = 静音会话默认不弹，超关注名单仍弹\r\n"
            L"notify_muted=1\r\n"
            L"# ready_card: 1 = 启动后弹一张“已开始监听”的卡片\r\n"
            L"ready_card=1\r\n"
            L"# notify_when_focused: 1 = 微信窗口在前台时也弹卡片\r\n"
            L"notify_when_focused=0\r\n"
            L"# show_detail: 1 = 通知显示会话名称（关闭后，显示头像/显示详情两个子开关一并失效）\r\n"
            L"show_detail=1\r\n"
            L"# show_avatar: 1 = 卡片和胶囊显示会话头像\r\n"
            L"show_avatar=1\r\n"
            L"# show_content: 1 = 正文显示消息内容；0 = 只提示「收到一条新消息」\r\n"
            L"show_content=1\r\n"
            L"# dnd_system: 1 = 系统进入专注/勿扰时不弹卡片\r\n"
            L"dnd_system=0\r\n"
            L"# dnd_fullscreen: 1 = 前台有全屏应用时不弹卡片\r\n"
            L"dnd_fullscreen=0\r\n"
            L"# at_me_break_dnd: 1 = 上面两项拦截时，@我 的消息仍然弹（需 notify_at_me=1）\r\n"
            L"at_me_break_dnd=0\r\n"
            L"# notify_at_me: 1 = 摘要里出现「@我」时一律提醒：破 mute_chats 名单，也破微信消息免打扰\r\n"
            L"notify_at_me=1\r\n"
            L"# notify_red_packet: 1 = 微信红包特别提醒：红包消息破免打扰和「不显示的会话」\r\n"
            L"notify_red_packet=0\r\n"
            L"# my_names: 我的微信昵称/别名，用 | 分隔。填了才能认出「@昵称」这种 @我 的写法\r\n"
            L"my_names=\r\n"
            L"# mute_chats: 指定不显示通知的会话，用 | 分隔（也可在 设置→名单→不显示的会话 里勾选）\r\n"
            L"mute_chats=\r\n"
            L"# watch_chats: 超关注名单，用 | 分隔；会话名或群发送者名必须整名相等才提醒（可破静音；破不了 mute_chats）\r\n"
            L"watch_chats=\r\n"
            L"# watch_keywords: 消息内容关键词，用 | 分隔；消息摘要包含任一关键词就提醒（super_remind=1 时生效）\r\n"
            L"watch_keywords=\r\n"
            L"# super_remind: 免打扰会话也提醒，1 = 消息内容命中 watch_keywords 就提醒（微信免打扰也弹；不影响 mute_chats）\r\n"
            L"super_remind=0\r\n"
            L"# mute_kw_notify: 触发会话中的内容时会提醒，1 = mute_chats 里的会话若消息命中关键词仍弹卡（不显示名单的唯一破例）\r\n"
            L"mute_kw_notify=0\r\n"
            L"# wechat_procs: 额外的微信进程名，用 | 分隔，不带 .exe；多开把微信复制改名后填这里（设置→来源）\r\n"
            L"wechat_procs=\r\n";
        HANDLE w = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (w != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            const int bytes = WideCharToMultiByte(CP_UTF8, 0, defaults.c_str(), int(defaults.size()), nullptr, 0, nullptr, nullptr);
            std::string utf8(size_t(bytes), '\0');
            WideCharToMultiByte(CP_UTF8, 0, defaults.c_str(), int(defaults.size()), utf8.data(), bytes, nullptr, nullptr);
            WriteFile(w, utf8.data(), DWORD(utf8.size()), &written, nullptr);
            CloseHandle(w);
        }
        return cfg;
    }
    std::string raw;
    char buf[4096];
    DWORD read = 0;
    while (ReadFile(f, buf, sizeof(buf), &read, nullptr) && read > 0)
        raw.append(buf, read);
    CloseHandle(f);
    const int bytes = MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), int(raw.size()), nullptr, 0);
    std::wstring text(size_t(bytes), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), int(raw.size()), text.data(), bytes);

    cfg.timeout = std::clamp(ReadInt(text, L"timeout", cfg.timeout), 1, 120);
    cfg.rows = std::clamp(ReadInt(text, L"rows", cfg.rows), 1, 100);
    const std::wstring renderStr = ReadStr(text, L"render");
    cfg.render = renderStr == L"toast"   ? 1
                 : renderStr == L"mac"   ? 2
                 : renderStr == L"custom" ? 3
                                         : (ReadInt(text, L"render", 0) != 0 ? 1 : 0);
    cfg.maxCards = std::clamp(ReadInt(text, L"max_cards", cfg.maxCards), 1, 20);
    cfg.blockOfficial = ReadInt(text, L"block_official", 0) != 0;
    cfg.pauseOnHover = ReadInt(text, L"pause_on_hover", 1) != 0;
    cfg.customPos = ReadInt(text, L"custom_pos", 0) != 0;
    cfg.customX = ReadInt(text, L"custom_x", 0);
    cfg.customY = ReadInt(text, L"custom_y", 0);
    cfg.notifyExisting = ReadInt(text, L"notify_existing", 1) != 0;
    cfg.notifyMuted = ReadInt(text, L"notify_muted", 1) != 0;
    // 两个开关互斥：配置里若同时为 1，以「@我例外」为准
    cfg.readyCard = ReadInt(text, L"ready_card", 1) != 0;
    cfg.notifyFocused = ReadInt(text, L"notify_when_focused", 0) != 0;
    // 通知显示内容：show_detail/show_avatar/show_content。
    // 兼容旧 hide_content 隐私开关：没写过 show_detail 时，hide_content=1 等价于详情+内容全关。
    const int detail = ReadInt(text, L"show_detail", -1);
    cfg.notifyDetail = (detail >= 0 ? detail : (ReadInt(text, L"hide_content", 0) == 0)) != 0;
    cfg.notifyAvatar = ReadInt(text, L"show_avatar", 1) != 0;
    cfg.sourceTitlePos = std::clamp(ReadInt(text, L"source_title_pos", 0), 0, 3);
    cfg.clickOpen = std::clamp(ReadInt(text, L"click_open", 0), 0, 1);
    cfg.sourceSep = ReadStr(text, L"source_sep");
    if (cfg.sourceSep.empty())
        cfg.sourceSep = L" "; // 没写/写空都当空格（ReadStr 会把行尾空格吃掉，所以空格分隔符读回来是空）
    cfg.notifyContent = ReadInt(text, L"show_content", 1) != 0;
    cfg.dndSystem = ReadInt(text, L"dnd_system", 0) != 0;
    cfg.dndFullscreen = ReadInt(text, L"dnd_fullscreen", 0) != 0;
    cfg.atMeBreakDnd = ReadInt(text, L"at_me_break_dnd", 0) != 0;
    cfg.notifyAtMe = ReadInt(text, L"notify_at_me", 1) != 0;
    cfg.notifyRedPacket = ReadInt(text, L"notify_red_packet", 0) != 0;
    cfg.watchOnly = ReadInt(text, L"watch_only", 0) != 0;
    cfg.muteKwNotify = ReadInt(text, L"mute_kw_notify", 0) != 0;
    cfg.flashGrab = ReadInt(text, L"flash_grab", 0) != 0;
    cfg.cardAvatarBtn = ReadInt(text, L"card_avatar_btn", 0) != 0;
    // 旧版 remote_compat=1 → GPU 实时渲染关；无旧键则默认开
    const int gpuRt = ReadInt(text, L"gpu_realtime", -1);
    cfg.gpuRealtime = gpuRt >= 0 ? (gpuRt != 0) : (ReadInt(text, L"remote_compat", 0) == 0);
    cfg.stackPaging = ReadInt(text, L"stack_paging", 0) != 0;
    cfg.pollEnabled = ReadInt(text, L"poll_enabled", 1) != 0;
    cfg.pollSeconds = std::clamp(ReadInt(text, L"poll_seconds", cfg.pollSeconds), 1, 60);
    cfg.renderIntervalMs = std::clamp(ReadInt(text, L"render_interval_ms", cfg.renderIntervalMs), 20, 200);
    cfg.myNames = wcn::SplitChatNames(ReadStr(text, L"my_names"));
    cfg.muteChats = wcn::SplitChatNames(ReadStr(text, L"mute_chats"));
    cfg.watchChats = wcn::SplitChatNames(ReadStr(text, L"watch_chats"));
    cfg.watchKeywords = wcn::SplitChatNames(ReadStr(text, L"watch_keywords"));
    cfg.superRemind = ReadInt(text, L"super_remind", 0) != 0;
    // wechat_procs：旧版未勾「显示通知」的名字带 ! 后缀，读到就剥掉（勾选现存在来源列表里）
    cfg.wechatProcs.clear();
    for (std::wstring& n : wcn::SplitChatNames(ReadStr(text, L"wechat_procs"))) {
        if (!n.empty() && n.back() == L'!')
            n.pop_back();
        if (!n.empty())
            cfg.wechatProcs.push_back(n);
    }
    cfg.corner = CornerFromString(ReadStr(text, L"corner"));
    cfg.cardRadius = std::clamp(ReadInt(text, L"card_radius", cfg.cardRadius), 0, 60);
    cfg.cardOpacity = std::clamp(ReadInt(text, L"card_opacity", cfg.cardOpacity), 0, 100);
    cfg.cardBlur = std::clamp(ReadInt(text, L"card_blur", cfg.cardBlur), 0, 50);
    cfg.cardShadow = std::clamp(ReadInt(text, L"card_shadow", cfg.cardShadow), 0, 100);
    cfg.macRadius = std::clamp(ReadInt(text, L"mac_radius", cfg.macRadius), 0, 34);
    cfg.macOpacity = std::clamp(ReadInt(text, L"mac_opacity", cfg.macOpacity), 0, 100);
    cfg.macBlur = std::clamp(ReadInt(text, L"mac_blur", cfg.macBlur), 0, 50);
    cfg.macShadow = std::clamp(ReadInt(text, L"mac_shadow", cfg.macShadow), 0, 100);
    cfg.customStyle = std::clamp(ReadInt(text, L"custom_style", cfg.customStyle), 0, 1);
    cfg.customRadius = std::clamp(ReadInt(text, L"custom_radius", cfg.customRadius), 0, 60);
    cfg.customOpacity = std::clamp(ReadInt(text, L"custom_opacity", cfg.customOpacity), 0, 100);
    cfg.customBlur = std::clamp(ReadInt(text, L"custom_blur", cfg.customBlur), 0, 50);
    cfg.customShadow = std::clamp(ReadInt(text, L"custom_shadow", cfg.customShadow), 0, 100);
    cfg.cardWidth = std::clamp(ReadInt(text, L"card_width", cfg.cardWidth), wcn::kMinCardWidth, wcn::kMaxCardWidth);
    cfg.cardHeight = std::clamp(ReadInt(text, L"card_height", cfg.cardHeight), wcn::kMinCardHeightCard,
                                wcn::kMaxCardHeight);
    cfg.macWidth = std::clamp(ReadInt(text, L"mac_width", cfg.macWidth), wcn::kMinCardWidth, wcn::kMaxCardWidth);
    cfg.macHeight = std::clamp(ReadInt(text, L"mac_height", cfg.macHeight), wcn::kMinCardHeightMac, wcn::kMaxCardHeightMac);
    cfg.customWidth = std::clamp(ReadInt(text, L"custom_width", cfg.customWidth), wcn::kMinCardWidth, wcn::kMaxCardWidth);
    cfg.customHeight = std::clamp(ReadInt(text, L"custom_height", cfg.customHeight),
                                  cfg.customStyle == 1 ? wcn::kMinCardHeightMac : wcn::kMinCardHeightCard,
                                  cfg.customStyle == 1 ? wcn::kMaxCardHeightMac : wcn::kMaxCardHeight);
    const std::wstring theme = ReadStr(text, L"theme");
    if (theme == L"light")
        cfg.theme = 1;
    else if (theme == L"dark")
        cfg.theme = 2;
    else if (theme == L"adaptive")
        cfg.theme = 3;
    else
        cfg.theme = 0;
    return cfg;
}

std::string ToUtf8(const std::wstring& text)
{
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), int(text.size()), nullptr, 0, nullptr, nullptr);
    std::string out(size_t(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), int(text.size()), out.data(), bytes, nullptr, nullptr);
    return out;
}

std::wstring FromUtf8(const std::string& raw)
{
    const int chars = MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), int(raw.size()), nullptr, 0);
    std::wstring out(size_t(chars), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), int(raw.size()), out.data(), chars);
    return out;
}

// 统一写 UTF-8 文本（dump.txt / diag.txt / selftest.txt 都走它）。
bool WriteUtf8File(const std::wstring& path, const std::wstring& text)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return false;
    const std::string utf8 = ToUtf8(text);
    DWORD written = 0;
    const BOOL ok = WriteFile(f, utf8.data(), DWORD(utf8.size()), &written, nullptr);
    CloseHandle(f);
    return ok != 0;
}

// 读整个文本文件（UTF-8，去 BOM）。文件不存在就返回空。
std::wstring ReadTextFile(const std::wstring& path)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return {};
    std::string raw;
    char buf[4096];
    DWORD read = 0;
    while (ReadFile(f, buf, sizeof(buf), &read, nullptr) && read > 0)
        raw.append(buf, read);
    CloseHandle(f);
    std::wstring text = FromUtf8(raw);
    if (!text.empty() && text[0] == L'\uFEFF')
        text.erase(0, 1);
    return text;
}

// ---------- 会话头像：avatars.txt ----------
// 一行一个「会话名<TAB>图片路径」。用 TAB 而不是 = ：会话名里常有空格、|、等号，
// 塞进 config.ini 的 key=value 会直接坏格式；这里只认第一个 TAB 左边的会话名。
std::wstring AvatarsPath() { return wcn::AppDataDir() + L"\\avatars.txt"; }

void LoadAvatars(Config& cfg)
{
    cfg.avatars.clear();
    const std::wstring text = ReadTextFile(AvatarsPath());
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t end = text.find_first_of(L"\r\n", pos);
        const std::wstring line = text.substr(pos, end == std::wstring::npos ? std::wstring::npos : end - pos);
        pos = end == std::wstring::npos ? text.size() : end + 1;
        if (line.empty() || line[0] == L'#')
            continue;
        const size_t tab = line.find(L'\t');
        if (tab == std::wstring::npos)
            continue;
        const std::wstring name = wcn::Trim(line.substr(0, tab));
        const std::wstring path = wcn::Trim(line.substr(tab + 1));
        if (!name.empty() && !path.empty())
            cfg.avatars.emplace_back(name, path);
    }
    // 图片文件已被手动删掉的绑定当未绑定处理：一键抓取才会重抓，卡片自然回退默认图标
    const size_t loaded = cfg.avatars.size();
    std::erase_if(cfg.avatars, [](const auto& kv) {
        return GetFileAttributesW(kv.second.c_str()) == INVALID_FILE_ATTRIBUTES;
    });
    if (const size_t gone = loaded - cfg.avatars.size())
        wcn::Log(L"avatars: %zu 个绑定的图片文件已不存在，按未绑定处理", gone);
    if (!cfg.avatars.empty())
        wcn::Log(L"avatars: 载入 %zu 个会话头像", cfg.avatars.size());
}

bool SaveAvatars(const Config& cfg)
{
    std::wstring text =
        L"# 会话头像：会话名<TAB>图片路径，一行一个。由「设置 → 会话头像」维护，一般不用手改。\r\n";
    for (const auto& [name, path] : cfg.avatars)
        text += name + L"\t" + path + L"\r\n";
    const bool ok = WriteUtf8File(AvatarsPath(), text);
    wcn::Log(L"avatars: 保存 %zu 个（%s）", cfg.avatars.size(), ok ? L"ok" : L"失败");
    return ok;
}

// ---------- 多开来源：sources.txt ----------
// 一行一个来源，字段用 TAB 分隔：pid<TAB>exe名<TAB>锚点会话名<TAB>标题<TAB>图片路径<TAB>notify。
// 标题/锚点可能含空格，路径也可能含空格，所以必须用 TAB 且只按前 5 个 TAB 切。
// 第 6 段 notify：0 = 不弹通知卡；旧文件没有这一段按 1（通知）处理。
std::wstring SourcesPath() { return wcn::AppDataDir() + L"\\sources.txt"; }

void LoadSources(Config& cfg)
{
    cfg.sources.clear();
    const std::wstring text = ReadTextFile(SourcesPath());
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t end = text.find_first_of(L"\r\n", pos);
        const std::wstring line = text.substr(pos, end == std::wstring::npos ? std::wstring::npos : end - pos);
        pos = end == std::wstring::npos ? text.size() : end + 1;
        if (line.empty() || line[0] == L'#')
            continue;
        wcn::SourceEntry s;
        size_t from = 0;
        std::wstring field[6];
        for (int i = 0; i < 6; ++i) {
            const size_t tab = line.find(L'\t', from);
            field[i] = wcn::Trim(line.substr(from, tab == std::wstring::npos ? std::wstring::npos : tab - from));
            if (tab == std::wstring::npos) {
                from = std::wstring::npos;
                break;
            }
            from = tab + 1;
        }
        s.pid = wcstoul(field[0].c_str(), nullptr, 10);
        s.exe = field[1];
        s.anchor = field[2];
        s.title = field[3];
        s.image = field[4];
        s.notify = field[5] != L"0"; // 缺段/1/其他 = 通知
        if (s.pid || !s.exe.empty() || !s.title.empty())
            cfg.sources.push_back(std::move(s));
    }
    if (!cfg.sources.empty())
        wcn::Log(L"sources: 载入 %zu 个来源标识", cfg.sources.size());
}

bool SaveSources(const Config& cfg)
{
    std::wstring text =
        L"# 多开来源标识：pid<TAB>exe名<TAB>锚点会话名<TAB>标题<TAB>图片路径<TAB>notify(0=不弹卡)。由「设置 → 来源」维护。\r\n";
    for (const auto& s : cfg.sources)
        text += std::to_wstring(s.pid) + L"\t" + s.exe + L"\t" + s.anchor + L"\t" + s.title + L"\t" + s.image +
                L"\t" + (s.notify ? L"1" : L"0") + L"\r\n";
    const bool ok = WriteUtf8File(SourcesPath(), text);
    wcn::Log(L"sources: 保存 %zu 个（%s）", cfg.sources.size(), ok ? L"ok" : L"失败");
    return ok;
}

// 日志尾部若干行：诊断包里带上一段，能看出「有没有在跑、卡在哪」。
std::wstring TailLines(const std::wstring& path, size_t maxLines)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return L"（没有日志文件）\r\n";
    LARGE_INTEGER size{};
    GetFileSizeEx(f, &size);
    constexpr LONGLONG kCap = 256 * 1024;
    LARGE_INTEGER pos{};
    pos.QuadPart = size.QuadPart > kCap ? size.QuadPart - kCap : 0;
    SetFilePointerEx(f, pos, nullptr, FILE_BEGIN);
    std::string raw(size_t(size.QuadPart - pos.QuadPart), '\0');
    DWORD read = 0;
    if (!ReadFile(f, raw.data(), DWORD(raw.size()), &read, nullptr))
        read = 0;
    CloseHandle(f);
    raw.resize(read);
    const std::wstring text = FromUtf8(raw);
    std::vector<size_t> starts;
    for (size_t i = 0; i < text.size(); ++i)
        if (text[i] == L'\n')
            starts.push_back(i + 1);
    if (starts.size() <= maxLines)
        return text;
    return text.substr(starts[starts.size() - maxLines]);
}

// 任务栏闪烁兜底是否已挂上 shell hook（曾被上面那段无障碍代码一起带走，单独留在这里）
bool g_flashHooked = false;

// 生成诊断包并摊在记事本里：对方不会敲命令行，托盘菜单点一下就能把结果发回来。
std::wstring DndReport(); // 定义在后面，诊断报告先声明

bool WriteDiagnosticsAndOpen()
{
    std::wstring text = wcn::BuildDiagnostics();
    text += DndReport();
    text += L"\r\n---- Flash 兜底 ----\r\n";
    text += L"shell hook=" + std::to_wstring(g_flashHooked ? 1 : 0) +
            L"（1=已监听任务栏闪烁；仅当会话列表一次都没读到时出通用卡片）\r\n";
    text += L"\r\n---- 最近日志（尾部 120 行）----\r\n";
    text += TailLines(wcn::AppDataDir() + L"\\log.txt", 120);
    const std::wstring path = wcn::AppDataDir() + L"\\diag.txt";
    if (!WriteUtf8File(path, text)) {
        MessageBoxW(nullptr, (L"写不了诊断文件：\r\n" + path).c_str(), L"WeChatNotify", MB_ICONERROR);
        return false;
    }
    wcn::Log(L"diag: 已生成 %s", path.c_str());
    ShellExecuteW(nullptr, L"open", L"notepad.exe", (L"\"" + path + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
    return true;
}

// 只改目标键的值，保留文件里的注释和未知键。
std::wstring Upsert(const std::wstring& text, const wchar_t* key, const std::wstring& value)
{
    const std::wstring k = std::wstring(key) + L"=";
    const std::wstring line = k + value;
    std::wstring out = text;
    size_t start = std::wstring::npos;
    if (out.starts_with(k))
        start = 0;
    else if (const size_t at = out.find(L"\n" + k); at != std::wstring::npos)
        start = at + 1;
    if (start == std::wstring::npos)
        return out.empty() ? line + L"\r\n" : out + (out.ends_with(L"\n") ? L"" : L"\r\n") + line + L"\r\n";
    const size_t end = out.find_first_of(L"\r\n", start);
    out.replace(start, (end == std::wstring::npos ? out.size() : end) - start, line);
    return out;
}

void SaveConfig(const Config& cfg)
{
    const std::wstring path = ConfigPath();
    std::wstring text;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        std::string raw;
        char buf[4096];
        DWORD read = 0;
        while (ReadFile(f, buf, sizeof(buf), &read, nullptr) && read > 0)
            raw.append(buf, read);
        CloseHandle(f);
        text = FromUtf8(raw);
    }
    text = Upsert(text, L"render", cfg.render == 1   ? L"toast"
                                : cfg.render == 2 ? L"mac"
                                : cfg.render == 3 ? L"custom"
                                                 : L"card");
    text = Upsert(text, L"timeout", std::to_wstring(cfg.timeout));
    text = Upsert(text, L"rows", std::to_wstring(cfg.rows));
    text = Upsert(text, L"theme", cfg.theme == 1   ? L"light"
                               : cfg.theme == 2 ? L"dark"
                               : cfg.theme == 3 ? L"adaptive"
                                                : L"auto");
    text = Upsert(text, L"autostart", cfg.autostart ? L"1" : L"0");
    // 更多设置选项里的项也要落盘，否则面板改完重启就丢。
    text = Upsert(text, L"max_cards", std::to_wstring(cfg.maxCards));
    text = Upsert(text, L"source_title_pos", std::to_wstring(cfg.sourceTitlePos));
    text = Upsert(text, L"click_open", std::to_wstring(cfg.clickOpen));
    // 分隔符可能就是一个空格：照原样写入，读回来时被 Trim 掉再回退成空格，语义一致
    text = Upsert(text, L"source_sep", cfg.sourceSep.empty() ? L" " : cfg.sourceSep);
    const wchar_t* corner = cfg.corner == 0   ? L"top-left"
                            : cfg.corner == 2 ? L"top-right"
                            : cfg.corner == 3 ? L"bottom-left"
                            : cfg.corner == 4 ? L"center-top"
                            : cfg.corner == 5 ? L"center-bottom"
                                              : L"bottom-right";
    text = Upsert(text, L"corner", corner);
    text = Upsert(text, L"card_radius", std::to_wstring(cfg.cardRadius));
    text = Upsert(text, L"card_opacity", std::to_wstring(cfg.cardOpacity));
    text = Upsert(text, L"card_blur", std::to_wstring(cfg.cardBlur));
    text = Upsert(text, L"card_shadow", std::to_wstring(cfg.cardShadow));
    text = Upsert(text, L"mac_radius", std::to_wstring(cfg.macRadius));
    text = Upsert(text, L"mac_opacity", std::to_wstring(cfg.macOpacity));
    text = Upsert(text, L"mac_blur", std::to_wstring(cfg.macBlur));
    text = Upsert(text, L"mac_shadow", std::to_wstring(cfg.macShadow));
    text = Upsert(text, L"custom_style", std::to_wstring(cfg.customStyle));
    text = Upsert(text, L"custom_radius", std::to_wstring(cfg.customRadius));
    text = Upsert(text, L"custom_opacity", std::to_wstring(cfg.customOpacity));
    text = Upsert(text, L"custom_blur", std::to_wstring(cfg.customBlur));
    text = Upsert(text, L"custom_shadow", std::to_wstring(cfg.customShadow));
    text = Upsert(text, L"card_width", std::to_wstring(cfg.cardWidth));
    text = Upsert(text, L"card_height", std::to_wstring(cfg.cardHeight));
    text = Upsert(text, L"mac_width", std::to_wstring(cfg.macWidth));
    text = Upsert(text, L"mac_height", std::to_wstring(cfg.macHeight));
    text = Upsert(text, L"custom_width", std::to_wstring(cfg.customWidth));
    text = Upsert(text, L"custom_height", std::to_wstring(cfg.customHeight));
    text = Upsert(text, L"block_official", cfg.blockOfficial ? L"1" : L"0");
    text = Upsert(text, L"pause_on_hover", cfg.pauseOnHover ? L"1" : L"0");
    text = Upsert(text, L"custom_pos", cfg.customPos ? L"1" : L"0");
    text = Upsert(text, L"custom_x", std::to_wstring(cfg.customX));
    text = Upsert(text, L"custom_y", std::to_wstring(cfg.customY));
    text = Upsert(text, L"notify_existing", cfg.notifyExisting ? L"1" : L"0");
    text = Upsert(text, L"notify_muted", cfg.notifyMuted ? L"1" : L"0");
    text = Upsert(text, L"at_me_break_dnd", cfg.atMeBreakDnd ? L"1" : L"0");
    text = Upsert(text, L"ready_card", cfg.readyCard ? L"1" : L"0");
    text = Upsert(text, L"notify_when_focused", cfg.notifyFocused ? L"1" : L"0");
    text = Upsert(text, L"show_detail", cfg.notifyDetail ? L"1" : L"0");
    text = Upsert(text, L"show_avatar", cfg.notifyAvatar ? L"1" : L"0");
    text = Upsert(text, L"show_content", cfg.notifyContent ? L"1" : L"0");
    text = Upsert(text, L"dnd_system", cfg.dndSystem ? L"1" : L"0");
    text = Upsert(text, L"dnd_fullscreen", cfg.dndFullscreen ? L"1" : L"0");
    text = Upsert(text, L"notify_at_me", cfg.notifyAtMe ? L"1" : L"0");
    text = Upsert(text, L"notify_red_packet", cfg.notifyRedPacket ? L"1" : L"0");
    text = Upsert(text, L"watch_only", cfg.watchOnly ? L"1" : L"0");
    text = Upsert(text, L"mute_kw_notify", cfg.muteKwNotify ? L"1" : L"0");
    text = Upsert(text, L"flash_grab", cfg.flashGrab ? L"1" : L"0");
    text = Upsert(text, L"card_avatar_btn", cfg.cardAvatarBtn ? L"1" : L"0");
    text = Upsert(text, L"gpu_realtime", cfg.gpuRealtime ? L"1" : L"0");
    text = Upsert(text, L"stack_paging", cfg.stackPaging ? L"1" : L"0");
    text = Upsert(text, L"poll_enabled", cfg.pollEnabled ? L"1" : L"0");
    text = Upsert(text, L"poll_seconds", std::to_wstring(cfg.pollSeconds));
    text = Upsert(text, L"render_interval_ms", std::to_wstring(cfg.renderIntervalMs));
    text = Upsert(text, L"my_names", wcn::JoinChatNames(cfg.myNames));
    text = Upsert(text, L"mute_chats", wcn::JoinChatNames(cfg.muteChats));
    text = Upsert(text, L"watch_chats", wcn::JoinChatNames(cfg.watchChats));
    text = Upsert(text, L"watch_keywords", wcn::JoinChatNames(cfg.watchKeywords));
    text = Upsert(text, L"super_remind", cfg.superRemind ? L"1" : L"0");
    {
        // wechat_procs 回写：只存进程名（显示通知勾选在来源列表，不再用 ! 后缀）
        std::wstring procsJoined;
        for (size_t i = 0; i < cfg.wechatProcs.size(); ++i) {
            if (i)
                procsJoined += L"|";
            procsJoined += cfg.wechatProcs[i];
        }
        text = Upsert(text, L"wechat_procs", procsJoined);
    }

    HANDLE w = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (w == INVALID_HANDLE_VALUE)
        return;
    const std::string utf8 = ToUtf8(text);
    DWORD written = 0;
    WriteFile(w, utf8.data(), DWORD(utf8.size()), &written, nullptr);
    CloseHandle(w);
}

// 勿扰判定：一次覆盖两种口径。
// SHQueryUserNotificationState: QUNS_QUIET_TIME = 系统在专注/勿扰时段；
// QUNS_BUSY / QUNS_RUNNING_D3D_FULL_SCREEN / QUNS_PRESENTATION_MODE / QUNS_APP = 前台是全屏应用。
// Win11 的专注助手不一定落到 QUIET_TIME 上，再补一条「通知横幅被关」的注册表判断。
struct DndHit {
    bool system = false;
    bool fullscreen = false;
    bool focus = false; // 专注会话进行中（WinRT FocusSessionManager）
    int quiet = -1;     // WNF 勿扰档位：0 关 / 1 仅优先 / 2 仅闹钟（诊断用）
    int state = -1;     // SHQueryUserNotificationState 原始值（诊断用）
    int toasts = -1; // NOC_GLOBAL_SETTING_TOASTS_ENABLED（诊断用）
    int cloud = -1;  // CloudStore 勿扰设置尾部的 dword（诊断用）
};

// Win11 的专注会话（时钟/通知中心里的「专注」）：走 WinRT FocusSessionManager。
// 它和「勿扰」不是一回事——专注会默认开勿扰，但勿扰可以单独开、也可以在专注结束后继续开着。
// 这个类在未打包的 Win32 程序里也能用（实测可激活），失败就返回 false。
bool FocusSessionActive()
{
    using namespace ABI::Windows::UI::Shell;
    RoInitialize(RO_INIT_MULTITHREADED); // 已初始化会返回 RPC_E_CHANGED_MODE，忽略即可
    HSTRING_HEADER hh{};
    HSTRING cls = nullptr;
    const wchar_t* name = RuntimeClass_Windows_UI_Shell_FocusSessionManager;
    if (FAILED(WindowsCreateStringReference(name, UINT32(wcslen(name)), &hh, &cls)))
        return false;
    Microsoft::WRL::ComPtr<IFocusSessionManagerStatics> statics;
    if (FAILED(RoGetActivationFactory(cls, __uuidof(IFocusSessionManagerStatics),
                                     reinterpret_cast<void**>(statics.GetAddressOf()))) ||
        !statics)
        return false;
    boolean supported = 0;
    if (FAILED(statics->get_IsSupported(&supported)) || !supported)
        return false;
    Microsoft::WRL::ComPtr<IFocusSessionManager> mgr;
    if (FAILED(statics->GetDefault(mgr.GetAddressOf())) || !mgr)
        return false;
    boolean active = 0;
    if (FAILED(mgr->get_IsFocusActive(&active)))
        return false;
    return active != 0;
}

// Win11 的「勿扰」（任务栏通知中心的月亮）不落注册表、也不在 SHQueryUserNotificationState 里，
// 只能读未文档化的 WNF：WNF_SHEL_QUIETHOURS_ACTIVE_PROFILE_CHANGED = {0xA3BF1C75, 0x0D83063E}。
// 值：0 = 关，1 = 仅优先通知，2 = 仅闹钟。读不到返回 -1。
int WnfQuietProfile()
{
    using Fn = LONG(NTAPI*)(const void*, const void*, const void*, ULONG*, void*, ULONG*);
    static Fn fn = [] {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"); // ntdll 一定已加载
        return ntdll ? reinterpret_cast<Fn>(GetProcAddress(ntdll, "NtQueryWnfStateData")) : Fn{};
    }();
    if (!fn)
        return -1;
    struct WnfName {
        ULONG data[2];
    } name{{0xA3BF1C75u, 0x0D83063Eu}};
    ULONG stamp = 0, size = sizeof(DWORD);
    DWORD value = 0;
    if (fn(&name, nullptr, nullptr, &stamp, &value, &size) < 0)
        return -1;
    return int(value);
}

// Win11 的勿扰/专注状态存在 CloudStore 里：Data 尾部是 "ca 28 <dword LE>"。
// 读不到就返回 -1，只做诊断参考，不参与拦截判定。
int CloudDndFlag()
{
    const wchar_t* kPath =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\CloudStore\\Store\\DefaultAccount\\Current\\"
        L"default$windows.data.donotdisturb.quiethourssettings\\windows.data.donotdisturb.quiethourssettings";
    HKEY key{};
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kPath, 0, KEY_READ, &key) != ERROR_SUCCESS)
        return -2; // 键不存在 = 这台机器没有 CloudStore 勿扰设置
    BYTE data[512]{};
    DWORD bytes = sizeof(data), type = 0;
    const LSTATUS st = RegQueryValueExW(key, L"Data", nullptr, &type, data, &bytes);
    RegCloseKey(key);
    if (st != ERROR_SUCCESS || bytes < 6)
        return -3; // 有键没值
    for (int i = int(bytes) - 6; i >= 0; --i) {
        if (data[i] == 0xCA && data[i + 1] == 0x28)
            return int(data[i + 2] | (data[i + 3] << 8) | (data[i + 4] << 16) | (data[i + 5] << 24));
    }
    return -1; // 没找到标记
}

DndHit QueryDnd()
{
    DndHit hit;
    QUERY_USER_NOTIFICATION_STATE q = QUNS_ACCEPTS_NOTIFICATIONS;
    if (SUCCEEDED(SHQueryUserNotificationState(&q))) {
        hit.state = int(q);
        if (q == QUNS_QUIET_TIME)
            hit.system = true;
        if (q == QUNS_BUSY || q == QUNS_RUNNING_D3D_FULL_SCREEN || q == QUNS_PRESENTATION_MODE || q == QUNS_APP)
            hit.fullscreen = true;
    }
    DWORD toasts = 1, cb = sizeof(toasts);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Notifications\\Settings",
                     L"NOC_GLOBAL_SETTING_TOASTS_ENABLED", RRF_RT_REG_DWORD, nullptr, &toasts, &cb) == ERROR_SUCCESS) {
        hit.toasts = int(toasts);
        if (toasts == 0)
            hit.system = true;
    }
    // 专注会话：SHQueryUserNotificationState 在 Win11 上即使专注开着也可能返回「可以打扰」，
    // 所以单独问 FocusSessionManager。
    hit.focus = FocusSessionActive();
    if (hit.focus)
        hit.system = true;
    // 独立的「勿扰」（月亮）：1/2 都算在拦。
    hit.quiet = WnfQuietProfile();
    if (hit.quiet == 1 || hit.quiet == 2)
        hit.system = true;
    return hit;
}

bool DndBlocked(const Config& cfg, const wchar_t** reason)
{
    if (!cfg.dndSystem && !cfg.dndFullscreen)
        return false;
    const DndHit hit = QueryDnd();
    {
        static ULONGLONG lastProbe = 0;
        const ULONGLONG now = GetTickCount64();
        if (now - lastProbe >= 15000) {
            lastProbe = now;
            wcn::Log(L"dnd: state=%d toasts=%d quiet=%d focus=%d -> system=%d fullscreen=%d", hit.state, hit.toasts,
                     hit.quiet, int(hit.focus), int(hit.system), int(hit.fullscreen));
        }
    }
    if (cfg.dndSystem && hit.system) {
        *reason = L"系统专注/勿扰";
        return true;
    }
    if (cfg.dndFullscreen && hit.fullscreen) {
        *reason = L"全屏应用";
        return true;
    }
    return false;
}

// 勿扰/专注的现场状态，写进 diag.txt。开一次专注、开一次勿扰各存一份，就能确定该认哪个值。
std::wstring DndReport()
{
    const DndHit hit = QueryDnd();
    const wchar_t* name = L"未知";
    switch (hit.state) {
    case QUNS_NOT_PRESENT: name = L"NOT_PRESENT 锁屏/不在电脑前"; break;
    case QUNS_BUSY: name = L"BUSY 忙或全屏"; break;
    case QUNS_RUNNING_D3D_FULL_SCREEN: name = L"D3D 全屏"; break;
    case QUNS_PRESENTATION_MODE: name = L"演示模式"; break;
    case QUNS_ACCEPTS_NOTIFICATIONS: name = L"正常，可以打扰"; break;
    case QUNS_QUIET_TIME: name = L"安静时间（勿扰/专注）"; break;
    case QUNS_APP: name = L"APP 独占"; break;
    default: break;
    }
    std::wstring out = L"\r\n---- 勿扰状态 ----\r\n";
    out += L"SHQueryUserNotificationState = " + std::to_wstring(hit.state) + L"（" + name + L"）\r\n";
    out += L"通知横幅总开关 NOC_GLOBAL_SETTING_TOASTS_ENABLED = " + std::to_wstring(hit.toasts) + L"\r\n";
    out += L"勿扰档位 WNF(0 关 / 1 仅优先 / 2 仅闹钟 / -1 读不到) = " + std::to_wstring(hit.quiet) + L"\r\n";
    out += L"专注会话 FocusSessionManager.IsFocusActive = " + std::wstring(hit.focus ? L"1（进行中）" : L"0") + L"\r\n";
    out += L"CloudStore 勿扰设置尾部 dword = " + std::to_wstring(CloudDndFlag()) +
           L"（-1 没标记 / -2 键不存在 / -3 无值）\r\n";
    out += L"按当前代码判定：system=" + std::to_wstring(int(hit.system)) +
           L" fullscreen=" + std::to_wstring(int(hit.fullscreen)) + L"\r\n";
    out += L"提示：把「随系统不显示通知」打开后，在专注/勿扰开着的时候再生成一次本报告，"
           L"对比上面三个值就能确认该认哪个。\r\n";
    return out;
}

std::wstring ExePath()
{
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return buf;
}

bool AutostartOn()
{
    HKEY key{};
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_READ, &key) != ERROR_SUCCESS)
        return false;
    wchar_t buf[1024]{};
    DWORD bytes = sizeof(buf);
    const LSTATUS st = RegQueryValueExW(key, kRunValue, nullptr, nullptr, reinterpret_cast<LPBYTE>(buf), &bytes);
    RegCloseKey(key);
    return st == ERROR_SUCCESS;
}

void SetAutostart(bool on)
{
    HKEY key{};
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS)
        return;
    if (on) {
        const std::wstring cmd = L"\"" + ExePath() + L"\"";
        RegSetValueExW(key, kRunValue, 0, REG_SZ, reinterpret_cast<const BYTE*>(cmd.c_str()),
                       DWORD((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(key, kRunValue);
    }
    RegCloseKey(key);
}

// 解析/判定逻辑的自检：不依赖微信，跑一遍真实格式的样本。
int RunSelfTest()
{
    using namespace wcn;
    int failed = 0;
    std::wstring report;

    auto check = [&](const wchar_t* name, bool ok) {
        report += std::wstring(ok ? L"PASS  " : L"FAIL  ") + name + L"\r\n";
        if (!ok)
            ++failed;
    };

    const WeChatRow r1 = ParseWeChatRow(L"\u8fbe\u64ad\u5356\u547d\u5c0f\u961f\n[3\u6761] \u7ef4\u8fbe-\u4fca\u5f6a: \u597d\n10:21");
    check(L"未读数与摘要", r1.chat == L"\u8fbe\u64ad\u5356\u547d\u5c0f\u961f" && r1.unread == 3 &&
                               r1.summary == L"\u7ef4\u8fbe-\u4fca\u5f6a: \u597d" && !r1.muted);

    const WeChatRow r2 = ParseWeChatRow(L"\u8fd0\u8425\u95f2\u804a\u7fa4\n[2\u6761] \u65c1\u8fb9\u7684\u5c0f\u77ed\u817f\u662f\u8c01\n\u6d88\u606f\u514d\u6253\u6270");
    check(L"静音识别", r2.unread == 2 && r2.muted);

    const WeChatRow r3 = ParseWeChatRow(L"\u6298\u53e0\u7684\u7fa4\u804a\n[5\u6761] x");
    check(L"折叠会话", r3.collapsed && r3.muted);

    const WeChatRow r4 = ParseWeChatRow(L"\u516c\u4f17\u53f7\n[5\u6761] IT\u4e4b\u5bb6: \u65b0\u95fb");
    check(L"公众号识别", r4.official && r4.unread == 5);

    const WeChatRow r5 = ParseWeChatRow(L"\u66f9\u9896\u2716\u5f97\u5b9d\n[\u56fe\u7247]\n\u6628\u5929");
    check(L"已读会话无未读", r5.unread == 0 && r5.summary == L"[\u56fe\u7247]");

    check(L"时间格式", IsWeChatTime(L"\u6628\u5929") && IsWeChatTime(L"10:21") && IsWeChatTime(L"\u661f\u671f\u4e09") &&
                          !IsWeChatTime(L"\u4f60\u597d"));

    // 基线 → 未读上升出卡 → 读掉撤回
    std::map<std::wstring, ChatState> states;
    std::vector<std::pair<std::wstring, WeChatRow>> rows{{L"a", WeChatRow{L"A", L"hi", 0, false, false, false}}};
    check(L"首读只建基线", DiffWeChatRows(rows, false, false, states).empty());
    rows[0].second = WeChatRow{L"A", L"new", 2, false, false, false};
    auto risen = DiffWeChatRows(rows, true, false, states);
    check(L"未读上升出卡", risen.size() == 1 && risen[0].rose && risen[0].chat == L"A" && risen[0].summary == L"new");
    rows[0].second = WeChatRow{L"A", L"new", 0, false, false, false};
    auto read = DiffWeChatRows(rows, true, false, states);
    check(L"读掉后是撤回而非新消息", read.size() == 1 && !read[0].rose);

    // 自己发的消息：预览变了、未读没变。微信刚在前台时（allowSummaryOnly=0）不许弹。
    std::map<std::wstring, ChatState> selfStates;
    DiffWeChatRows({{L"s", WeChatRow{L"S", L"old", 0, false, false, false}}}, false, false, selfStates);
    auto selfEcho = DiffWeChatRows({{L"s", WeChatRow{L"S", L"mine", 0, false, false, false}}}, true, false, selfStates,
                                   true, false, false, false);
    check(L"自己发的消息不出卡", selfEcho.empty());
    // 关键：就算宽限期已过（allowSummaryOnly=1），"预览变了、未读没变"也不再当成新消息——
    // 它和自我发送无法区分，误报代价太大（用户开着"微信前台也会提醒"时尤其明显）。
    auto selfEcho2 = DiffWeChatRows({{L"s", WeChatRow{L"S", L"mine2", 0, false, false, false}}}, true, false, selfStates,
                                    true, false, false, true);
    check(L"预览变未读不变永不弹", selfEcho2.empty());
    // 99+ 的群未读不再涨，预览变化是唯一信号：宽限期内必须抑制（否则自己在百人大群说话也会弹）
    std::map<std::wstring, ChatState> big;
    DiffWeChatRows({{L"b", WeChatRow{L"B", L"x", 120, false, false, false}}}, false, false, big);
    auto bigQuiet = DiffWeChatRows({{L"b", WeChatRow{L"B", L"y", 120, false, false, false}}}, true, false, big, true,
                                   false, false, false);
    check(L"99+群自己在说话不弹", bigQuiet.empty());
    // 99+ 免打扰群：切到别的会话后未读卡住不涨，@我 只能靠摘要变化识别——
    // 就算微信在前台（allowSummaryOnly=false），摘要变成 [有人@我] 也要出候选，否则例外永远不生效。
    std::map<std::wstring, ChatState> bigAt;
    DiffWeChatRows({{L"b", WeChatRow{L"B", L"x", 120, true, false, false}}}, false, false, bigAt);
    auto atPlain = DiffWeChatRows({{L"b", WeChatRow{L"B", L"y", 120, true, false, false}}}, true, false, bigAt,
                                  true, false, false, false, true, {L"阿默"});
    std::map<std::wstring, ChatState> bigAt2;
    DiffWeChatRows({{L"b", WeChatRow{L"B", L"x", 120, true, false, false}}}, false, false, bigAt2);
    auto atMarked = DiffWeChatRows({{L"b", WeChatRow{L"B", L"[有人@我] 看下", 120, true, false, false}}}, true, false,
                                   bigAt2, true, false, false, false, true, {L"阿默"});
    check(L"99+免打扰群@我仍出候选", atMarked.size() == 1 && atMarked[0].rose && atMarked[0].muted);
    check(L"99+免打扰群普通消息不弹", atPlain.empty());
    // 用户正开着被@的群：未读始终 0、摘要固定 [有人@我]，只有消息时间变化——
    // 这是连续 @我 时唯一能识别的信号，必须出候选（否则弹一次后就不弹了）。
    std::map<std::wstring, ChatState> timeAt;
    DiffWeChatRows({{L"t", WeChatRow{L"T", L"[有人@我]\n14:34", 0, true, false, false, L"14:34"}}}, false, false, timeAt);
    auto timeChanged = DiffWeChatRows({{L"t", WeChatRow{L"T", L"[有人@我]\n14:35", 0, true, false, false, L"14:35"}}},
                                      true, false, timeAt, true, false, false, false, true, {L"阿默"});
    check(L"摘要未读都不变仅时间更新的@我仍出卡", timeChanged.size() == 1 && timeChanged[0].rose && timeChanged[0].muted);
    auto timeSame = DiffWeChatRows({{L"t", WeChatRow{L"T", L"[有人@我]\n14:35", 0, true, false, false, L"14:35"}}},
                                   true, false, timeAt, true, false, false, false, true, {L"阿默"});
    check(L"时间也没变就不重复弹", timeSame.empty());

    // 微信免打扰（notify_muted=0）：默认全拦；超关注名单可破，或打开「@我时会提醒」让 @我 破例
    std::map<std::wstring, ChatState> muted;
    DiffWeChatRows({{L"m", WeChatRow{L"M", L"x", 0, true, false, false}}}, false, true, muted);
    auto quiet = DiffWeChatRows({{L"m", WeChatRow{L"M", L"y", 4, true, false, false}}}, true, true, muted);
    check(L"静音候选带标记", quiet.size() == 1 && quiet[0].rose && quiet[0].muted);
    check(L"静音普通消息拦掉", DecideNotifyGate(L"M", L"你好", {}, {}, true, {}, false, true) == NotifyGate::SkipQuiet);
    check(L"静音@我放行", DecideNotifyGate(L"M", L"[有人@我] 看下", {}, {}, true, {}, false, true) == NotifyGate::Notify);
    check(L"关掉@我按静音拦", DecideNotifyGate(L"M", L"[有人@我] 看下", {}, {}, false, {}, false, true) ==
                                 NotifyGate::SkipQuiet);
    check(L"超关注能破静音", DecideNotifyGate(L"M", L"勿念: 你好", {L"勿念"}, {}, true, {}, false, true) ==
                                 NotifyGate::Notify);
    check(L"超关注破静音不依赖@我", DecideNotifyGate(L"M", L"勿念: 你好", {L"勿念"}, {}, false, {}, false, true) ==
                                 NotifyGate::Notify);
    check(L"静音群未命中超关注仍拦", DecideNotifyGate(L"M", L"无关: 你好", {L"勿念"}, {}, true, {}, false, true) ==
                                 NotifyGate::SkipQuiet);
    check(L"超关注必须整名相等", DecideNotifyGate(L"M", L"电商-一板超人: 你好", {L"超人"}, {}, true, {}, false, true) ==
                                 NotifyGate::SkipQuiet);
    check(L"超关注整名可破静音",
          DecideNotifyGate(L"M", L"电商-一板超人: 你好", {L"电商-一板超人"}, {}, true, {}, false, true) ==
              NotifyGate::Notify);

    // 微信红包特别提醒：红包破静音和「不显示」，普通文本不误命中；白名单模式仍拦。
    check(L"红包识别微信红包标记", SummaryLooksRedPacket(L"阿默: [微信红包] 恭喜发财"));
    check(L"红包识别短标记", SummaryLooksRedPacket(L"[红包]"));
    check(L"红包不误判普通文本", !SummaryLooksRedPacket(L"[图片] 你好"));
    check(L"红包破静音",
          DecideNotifyGate(L"M", L"阿默: [微信红包] 恭喜发财", {}, {}, true, {}, false, true, true) ==
              NotifyGate::Notify);
    check(L"红包关闭仍被静音拦",
          DecideNotifyGate(L"M", L"阿默: [微信红包] 恭喜发财", {}, {}, true, {}, false, true, false) ==
              NotifyGate::SkipQuiet);
    check(L"红包被不显示名单拦",
          DecideNotifyGate(L"M", L"阿默: [微信红包]", {}, {L"M"}, true, {}, false, false, true) ==
              NotifyGate::SkipMuted);
    check(L"红包在白名单模式仍拦",
          DecideNotifyGate(L"M", L"阿默: [微信红包]", {}, {}, true, {}, true, false, true) ==
              NotifyGate::SkipWatchOnly);

    // 免打扰会话也提醒（内容关键词）：消息摘要包含任一关键词就提醒（破静音、白名单放行）；
    // 不显示名单是绝对屏蔽 —— 关键词破不了，除非开「触发关键词时提醒」（muteKwNotify）
    check(L"内容关键词命中放行",
          DecideNotifyGate(L"M", L"张三: 服务器挂了快看", {}, {}, true, {}, false, false, false, {L"服务器挂"}) ==
              NotifyGate::Notify);
    check(L"内容关键词破静音",
          DecideNotifyGate(L"M", L"张三: 服务器挂了快看", {}, {}, true, {}, false, true, false, {L"服务器挂"}) ==
              NotifyGate::Notify);
    check(L"内容关键词被不显示名单拦",
          DecideNotifyGate(L"M", L"张三: 服务器挂了快看", {}, {L"M"}, true, {}, false, false, false, {L"服务器挂"}) ==
              NotifyGate::SkipMuted);
    check(L"触发关键词时提醒破不显示名单",
          DecideNotifyGate(L"M", L"张三: 服务器挂了快看", {}, {L"M"}, true, {}, false, false, false, {L"服务器挂"},
                           true) == NotifyGate::Notify);
    check(L"触发关键词时提醒开着但没命中仍拦",
          DecideNotifyGate(L"M", L"张三: 今天天气不错", {}, {L"M"}, true, {}, false, false, false, {L"服务器挂"},
                           true) == NotifyGate::SkipMuted);
    check(L"内容关键词白名单模式放行",
          DecideNotifyGate(L"M", L"张三: 服务器挂了快看", {}, {}, true, {}, true, false, false, {L"服务器挂"}) ==
              NotifyGate::Notify);
    check(L"内容关键词未命中照常拦（静音）",
          DecideNotifyGate(L"M", L"张三: 今天天气不错", {}, {}, true, {}, false, true, false, {L"服务器挂"}) ==
              NotifyGate::SkipQuiet);
    check(L"大小写不敏感命中",
          DecideNotifyGate(L"M", L"Tom: urgent deploy NOW", {}, {}, true, {}, false, true, false, {L"deploy"}) ==
              NotifyGate::Notify);
    // 发红包不会让未读涨：摘要变成红包也要算新消息。
    std::map<std::wstring, ChatState> rp;
    DiffWeChatRows({{L"rp", WeChatRow{L"RP", L"x", 0, true, false, false}}}, false, true, rp);
    auto rpRose = DiffWeChatRows({{L"rp", WeChatRow{L"RP", L"阿默: [微信红包]", 0, true, false, false}}}, true, true, rp,
                                 true, false, true, true, false, {}, true);
    check(L"红包摘要变化出候选", rpRose.size() == 1 && rpRose[0].rose && rpRose[0].muted);
    auto rpOff = DiffWeChatRows({{L"rp2", WeChatRow{L"RP2", L"x", 0, true, false, false}}}, false, true, rp);
    auto rpNo = DiffWeChatRows({{L"rp2", WeChatRow{L"RP2", L"阿默: [微信红包]", 0, true, false, false}}}, true, true, rp,
                               true, false, true, true, false, {}, false);
    check(L"红包关闭不出候选", rpNo.empty());

    std::map<std::wstring, ChatState> muted2;
    DiffWeChatRows({{L"m", WeChatRow{L"M", L"x", 0, true, false, false}}}, false, true, muted2, true, false, true);
    auto loud = DiffWeChatRows({{L"m", WeChatRow{L"M", L"y", 4, true, false, false}}}, true, true, muted2, true, false, true);
    check(L"静音可放行", loud.size() == 1 && loud[0].rose);

    // 首读把已存在的未读当新消息
    std::map<std::wstring, ChatState> existing;
    auto first = DiffWeChatRows({{L"e", WeChatRow{L"E", L"z", 3, false, false, false}}}, false, false, existing, true, true, false);
    check(L"首读可弹已存在未读", first.size() == 1 && first[0].rose && first[0].unread == 3);

    // 公众号过滤开关
    std::map<std::wstring, ChatState> official;
    DiffWeChatRows({{L"o", WeChatRow{L"O", L"x", 0, false, false, true}}}, false, true, official);
    auto blocked = DiffWeChatRows({{L"o", WeChatRow{L"O", L"y", 3, false, false, true}}}, true, true, official);
    check(L"公众号可过滤", blocked.empty());

    std::map<std::wstring, ChatState> official2;
    DiffWeChatRows({{L"o", WeChatRow{L"O", L"x", 0, false, false, true}}}, false, false, official2);
    auto allowed = DiffWeChatRows({{L"o", WeChatRow{L"O", L"y", 3, false, false, true}}}, true, false, official2);
    check(L"公众号可放行", allowed.size() == 1 && allowed[0].rose);

    // 指定会话不显示：按名字匹配（含大小写/空白），配置串可来回读写
    const std::vector<std::wstring> mutedNames{L"\u8fd0\u8425\u95f2\u804a\u7fa4", L" DingTalk "};
    check(L"指定会话匹配", ChatNameMuted(mutedNames, L"\u8fd0\u8425\u95f2\u804a\u7fa4") &&
                               ChatNameMuted(mutedNames, L"dingtalk") && !ChatNameMuted(mutedNames, L"\u8fd0\u8425\u95f2\u804a"));
    check(L"关键词按包含匹配", ChatNameMuted({L"\u5f97\u5b9d"}, L"\u5f97\u5b9d\u274c\u884c\u9500") &&
                                  !ChatNameMuted({L"\u5f97\u5b9d"}, L"\u674e\u4f73\u7426"));
    // 「有人@我」：各版本写法都要认，普通正文不许误判
    check(L"@我识别", SummaryLooksAtMe(L"[有人@我] 群公告") && SummaryLooksAtMe(L"张三: @我 看一下") &&
                          SummaryLooksAtMe(L"@所有人 十点开会") && SummaryLooksAtMe(L"[@我]") &&
                          !SummaryLooksAtMe(L"今晚一起吃饭") && !SummaryLooksAtMe(L""));

    // 卡片位置配置：6 个值（含新增中上/中下）要能正确往返解析
    check(L"卡片位置解析", CornerFromString(L"top-left") == 0 && CornerFromString(L"bottom-right") == 1 &&
                           CornerFromString(L"top-right") == 2 && CornerFromString(L"bottom-left") == 3 &&
                           CornerFromString(L"center-top") == 4 && CornerFromString(L"center-bottom") == 5 &&
                           CornerFromString(L"未知") == 1);

    // 群里「关注某个人」：关键词要能命中摘要里的发送者名（用户实测的原始需求）
    check(L"发送者解析", SenderOf(L"勿念: 测试2") == L"勿念" && SenderOf(L"阿默福利社：测试") == L"阿默福利社" &&
                             SenderOf(L"[图片]").empty() && SenderOf(L"今晚一起吃饭").empty());

    // 关注 = 放行名单（不再是白名单）：小群(4) 在 mute_chats，关注里只有「勿念」
    {
        const std::vector<std::wstring> watch{L"勿念"};
        const std::vector<std::wstring> mute{L"小群(4)"};
        // 不显示名单是绝对屏蔽：超关注命中也被拦（v2.9 新语义）
        check(L"不显示名单压过超关注",
              DecideNotifyGate(L"小群(4)", L"勿念: 测试2", watch, mute, true) == NotifyGate::SkipMuted);
        check(L"关注的人没说话就按不显示拦",
              DecideNotifyGate(L"小群(4)", L"阿默福利社: 测试", watch, mute, true) == NotifyGate::SkipMuted);
        check(L"没有关注名单时按不显示拦", DecideNotifyGate(L"小群(4)", L"勿念: 测试2", {}, mute, true) == NotifyGate::SkipMuted);
        check(L"会话名整名命中关注名单",
              DecideNotifyGate(L"得宝✖行销", L"随便: 说点什么", {L"得宝✖行销"}, mute, true) == NotifyGate::Notify);
        check(L"会话名短名不再命中",
              DecideNotifyGate(L"得宝✖行销", L"随便: 说点什么", {L"得宝"}, {L"得宝✖行销"}, true) ==
                  NotifyGate::SkipMuted);
        check(L"摘要没带发送者前缀不再命中",
              DecideNotifyGate(L"小群(4)", L"勿念 说了句测试2", watch, mute, true) == NotifyGate::SkipMuted);
        // 关注名单不再是白名单：没命中的普通会话照常提醒（这次的核心改动）
        check(L"不在关注也不在不显示的照常提醒",
              DecideNotifyGate(L"维达群", L"某人: 早上好", watch, mute, true) == NotifyGate::Notify);
        // @我 破不了不显示名单（绝对屏蔽）；按昵称 @ 需要 my_names
        check(L"@我破不了不显示名单",
              DecideNotifyGate(L"小群(4)", L"勿念: @阿阿阿默 看下", {L"别人"}, mute, true, {L"阿阿阿默"}) ==
                  NotifyGate::SkipMuted);
        check(L"@我没填昵称就按不显示拦", DecideNotifyGate(L"小群(4)", L"勿念: @某某 看下", {L"别人"}, mute, true) ==
                                            NotifyGate::SkipMuted);
        check(L"关掉@我则按不显示拦", DecideNotifyGate(L"小群(4)", L"[有人@我] 看下", {L"别人"}, mute, false) ==
                                        NotifyGate::SkipMuted);
        // 只显示关注的会话（白名单模式）：不显示名单优先于白名单；没命中一律拦，@我 也不放行
        check(L"白名单模式仍被不显示名单拦",
              DecideNotifyGate(L"小群(4)", L"勿念: 测试2", watch, mute, true, {}, true) == NotifyGate::SkipMuted);
        check(L"白名单模式没命中就拦", DecideNotifyGate(L"维达群", L"某人: 早上好", watch, mute, true, {}, true) ==
                                          NotifyGate::SkipWatchOnly);
        check(L"白名单模式压过@我", DecideNotifyGate(L"M", L"[有人@我] 看下", {L"别人"}, {}, true, {L"阿阿阿默"}, true) ==
                                        NotifyGate::SkipWatchOnly);
        check(L"白名单模式压过静音@我", DecideNotifyGate(L"M", L"[有人@我] 看下", {L"别人"}, {}, true, {}, true, true) ==
                                          NotifyGate::SkipWatchOnly);
        check(L"白名单模式关掉就照常", DecideNotifyGate(L"维达群", L"某人: 早上好", watch, mute, true, {}, false) ==
                                          NotifyGate::Notify);
        // 触发关键词时提醒：不显示名单唯一破例
        check(L"触发关键词破不显示名单",
              DecideNotifyGate(L"小群(4)", L"勿念: 服务器挂了", watch, mute, true, {}, false, false, false,
                               {L"服务器挂"}, true) == NotifyGate::Notify);
    }
    const std::vector<std::wstring> parsed =
        SplitChatNames(L" \u7532 | \u4e59 |  | \u7532 ");
    check(L"mute_chats 解析", parsed.size() == 2 && parsed[0] == L"\u7532" && parsed[1] == L"\u4e59");
    check(L"mute_chats 回写", JoinChatNames(parsed) == L"\u7532|\u4e59" && JoinChatNames({}).empty());

    check(L"未读合计含静音",
          SumWeChatUnread({{L"a", WeChatRow{L"A", L"", 2, false, false, false}}, {L"b", WeChatRow{L"B", L"", 5, true, false, false}}}, false) == 7);

    report += failed == 0 ? L"\r\n全部通过\r\n" : L"\r\n失败项：" + std::to_wstring(failed) + L"\r\n";
    const std::wstring path = wcn::AppDataDir() + L"\\selftest.txt";
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        const int bytes = WideCharToMultiByte(CP_UTF8, 0, report.c_str(), int(report.size()), nullptr, 0, nullptr, nullptr);
        std::string utf8(size_t(bytes), '\0');
        WideCharToMultiByte(CP_UTF8, 0, report.c_str(), int(report.size()), utf8.data(), bytes, nullptr, nullptr);
        DWORD written = 0;
        WriteFile(f, utf8.data(), DWORD(utf8.size()), &written, nullptr);
        CloseHandle(f);
    }
    return failed == 0 ? 0 : 1;
}

// 托盘弹出菜单前必须让本窗口成为前台窗口，否则 TrackPopupMenu 会立刻被关掉（表现为“点了没反应”）。
// 用户是在 explorer 里点的图标，前台锁常常让 SetForegroundWindow 失败，所以临时挂到前台线程输入队列上。
void ForceForeground(HWND hwnd)
{
    const HWND fg = GetForegroundWindow();
    const DWORD fgThread = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    const DWORD myThread = GetCurrentThreadId();
    const bool attached = fgThread && fgThread != myThread && AttachThreadInput(myThread, fgThread, TRUE);
    SetForegroundWindow(hwnd);
    BringWindowToTop(hwnd);
    if (attached)
        AttachThreadInput(myThread, fgThread, FALSE);
    wcn::Log(L"tray: 菜单前台 fg=%p ok=%d err=%lu", fg, int(GetForegroundWindow() == hwnd), GetLastError());
}

struct Tray {
    HWND hwnd = nullptr;
    NOTIFYICONDATAW data{};
    HICON icon_ = nullptr;

    void Add(const std::wstring& exe, const std::wstring& tip)
    {
        data.cbSize = sizeof(data);
        data.hWnd = hwnd;
        data.uID = 1;
        data.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        data.uCallbackMessage = kTrayMessage;
        // 托盘图标：用程序自带的图标（和 exe、卡片同一个）。取不到才退回微信图标。
        HICON icon = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON,
                                       GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
        if (!icon && !exe.empty()) {
            SHFILEINFOW sfi{};
            if (SHGetFileInfoW(exe.c_str(), FILE_ATTRIBUTE_NORMAL, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON))
                icon = sfi.hIcon;
        }
        data.hIcon = icon ? icon : LoadIconW(nullptr, IDI_APPLICATION);
        icon_ = icon;
        wcn::Log(L"tray: 图标 %s", icon_ ? L"ok" : L"缺失，用系统默认");
        wcsncpy_s(data.szTip, tip.c_str(), _TRUNCATE);
        // 先删再加：任务栏重建后 Shell 可能仍记着旧图标，直接 NIM_ADD 会因已存在而失败，图标不刷新。
        Shell_NotifyIconW(NIM_DELETE, &data);
        const BOOL added = Shell_NotifyIconW(NIM_ADD, &data);
        wcn::Log(L"tray: NIM_ADD=%d hwnd=%p err=%lu", int(added), data.hWnd, GetLastError());
        // 新版外壳（Win11）要求声明版本，否则部分构建不会把鼠标消息转发给图标宿主。
        data.uVersion = NOTIFYICON_VERSION_4;
        wcn::Log(L"tray: NIM_SETVERSION=%d err=%lu", int(Shell_NotifyIconW(NIM_SETVERSION, &data)), GetLastError());
        // 诊断：问一下外壳我们的图标现在到底画在屏幕哪个矩形里（找不到就说明还在折叠区里）。
        NOTIFYICONIDENTIFIER id{};
        id.cbSize = sizeof(id);
        id.hWnd = data.hWnd;
        id.uID = data.uID;
        RECT rc{};
        const HRESULT hr = Shell_NotifyIconGetRect(&id, &rc);
        wcn::Log(L"tray: GetRect hr=0x%08lX rect=(%ld,%ld)-(%ld,%ld)", long(hr), rc.left, rc.top, rc.right, rc.bottom);
    }

    ~Tray()
    {
        if (icon_)
            DestroyIcon(icon_);
    }
    void SetTip(const std::wstring& tip)
    {
        wcsncpy_s(data.szTip, tip.c_str(), _TRUNCATE);
        data.uFlags = NIF_TIP;
        Shell_NotifyIconW(NIM_MODIFY, &data);
    }
    void Remove() { Shell_NotifyIconW(NIM_DELETE, &data); }
};

} // namespace

// 托盘图标的鼠标消息是 explorer（中等完整性）投递过来的。程序一旦以管理员身份运行，
// UIPI 会直接把这条自定义消息挡在门外 —— 表现就是"图标在、鼠标悬停有反应，右键却什么都不弹"。
// 所以发现自己被提权时，借用资源管理器的令牌重新拉起一个普通权限实例，然后自己退出。
static bool IsElevated()
{
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok))
        return false;
    TOKEN_ELEVATION e{};
    DWORD n = 0;
    const bool on = GetTokenInformation(tok, TokenElevation, &e, sizeof(e), &n) && e.TokenIsElevated;
    CloseHandle(tok);
    return on;
}

static bool RelaunchAsUser()
{
    const HWND shell = GetShellWindow();
    if (!shell)
        return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(shell, &pid);
    if (!pid)
        return false;

    bool ok = false;
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    HANDLE tok = nullptr;
    if (proc && OpenProcessToken(proc, TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_QUERY, &tok)) {
        // 外壳自己也是提权的（UAC 关掉的机器），那就不存在 UIPI 拦截，没必要重启一份。
        TOKEN_ELEVATION se{};
        DWORD sn = 0;
        if (GetTokenInformation(tok, TokenElevation, &se, sizeof(se), &sn) && se.TokenIsElevated) {
            CloseHandle(tok);
            CloseHandle(proc);
            return false;
        }
        HANDLE dup = nullptr;
        if (DuplicateTokenEx(tok, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation, TokenPrimary, &dup)) {
            STARTUPINFOW si{sizeof(si)};
            si.lpDesktop = const_cast<LPWSTR>(L"winsta0\\default");
            PROCESS_INFORMATION pi{};
            std::wstring cmd = L"\"" + ExePath() + L"\" --as-user";
            // CreateProcessWithTokenW 需要 SeImpersonatePrivilege —— 管理员令牌默认就有。
            ok = CreateProcessWithTokenW(dup, LOGON_WITH_PROFILE, nullptr, cmd.data(), CREATE_UNICODE_ENVIRONMENT, nullptr,
                                         nullptr, &si, &pi) != FALSE;
            if (ok) {
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            }
            CloseHandle(dup);
        }
    }
    if (tok)
        CloseHandle(tok);
    if (proc)
        CloseHandle(proc);
    return ok;
}

// 自动更新：新 exe 以 --apply-update=<旧进程 pid> --apply-target=<目标 exe 路径> 启动，
// 等旧进程退出 → 备份旧 exe → 覆盖目标 → 重启。整个流程在单实例检测之前跑。
int RunApplyUpdate(const std::vector<std::wstring>& args)
{
    DWORD oldPid = 0;
    std::wstring target;
    for (const auto& a : args) {
        if (a.rfind(L"--apply-update=", 0) == 0)
            oldPid = wcstoul(a.c_str() + 15, nullptr, 10);
        else if (a.rfind(L"--apply-target=", 0) == 0) {
            target = a.substr(15);
            if (target.size() >= 2 && target.front() == L'"' && target.back() == L'"')
                target = target.substr(1, target.size() - 2);
        }
    }
    const std::wstring self = wcn::CurrentExePath();
    wcn::Log(L"update: apply pid=%lu target=%s self=%s", oldPid, target.c_str(), self.c_str());
    if (!oldPid || target.empty() || self.empty())
        return 1;

    // 等旧进程退出（最多 15 秒），否则目标 exe 被占用无法覆盖。
    if (HANDLE proc = OpenProcess(SYNCHRONIZE, FALSE, oldPid)) {
        WaitForSingleObject(proc, 15000);
        CloseHandle(proc);
    }
    Sleep(500);

    // 新 exe 在 update 目录里，先把它复制到目标同目录的 .new 临时文件，
    // 再备份旧 exe、覆盖。失败时把备份拷回去。
    const std::wstring dir = target.substr(0, target.rfind(L'\\'));
    const std::wstring staging = dir + L"\\WeChatNotify.staging.exe";
    const std::wstring backup = dir + L"\\WeChatNotify.backup.exe";
    CopyFileW(self.c_str(), staging.c_str(), FALSE);
    if (GetFileAttributesW(staging.c_str()) == INVALID_FILE_ATTRIBUTES) {
        wcn::Log(L"update: 暂存失败");
        return 1;
    }
    DeleteFileW(backup.c_str());
    CopyFileW(target.c_str(), backup.c_str(), FALSE); // 备份失败也继续：旧 exe 可能已不在
    if (!CopyFileW(staging.c_str(), target.c_str(), FALSE)) {
        wcn::Log(L"update: 覆盖失败 %lu，尝试回滚", GetLastError());
        if (GetFileAttributesW(backup.c_str()) != INVALID_FILE_ATTRIBUTES)
            CopyFileW(backup.c_str(), target.c_str(), FALSE);
        return 1;
    }
    wcn::Log(L"update: 覆盖成功，重启 %s", target.c_str());
    DeleteFileW(staging.c_str());
    ShellExecuteW(nullptr, L"open", target.c_str(), nullptr, dir.c_str(), SW_SHOWNORMAL);
    return 0;
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // UI 线程用 STA：Direct2D / WIC / 托盘都在这条线程上。
    const HRESULT comInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    (void)comInit;

    std::vector<std::wstring> args;
    for (int i = 1; i < __argc; ++i)
        args.emplace_back(__wargv[i]);
    const bool demo = std::ranges::find(args, L"--demo") != args.end();
    const bool demoStack = std::ranges::find(args, L"--stack-demo") != args.end();
    const bool dump = std::ranges::find(args, L"--dump") != args.end();
    const bool debug = std::ranges::find(args, L"--debug") != args.end();

    if (std::ranges::find(args, L"--apply-update") != args.end())
        return RunApplyUpdate(args);

    if (std::ranges::find(args, L"--selftest") != args.end())
        return RunSelfTest();

    if (debug)
        wcn::SetLogEnabled(true);

    if (dump) {
        // 主线程已是 STA，这次 MTA 初始化只会失败（RPC_E_CHANGED_MODE）；失败时不能 CoUninitialize
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const std::wstring text = wcn::DumpLiveChats();
        WriteUtf8File(wcn::AppDataDir() + L"\\dump.txt", text);
        if (hr == S_OK)
            CoUninitialize();
        return 0;
    }

    // 一键诊断：把版本/权限/窗口类名/UIA 命中情况写进 diag.txt 并打开，别人发回来就能定位。
    if (std::ranges::find(args, L"--diag") != args.end()) {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        WriteDiagnosticsAndOpen();
        if (hr == S_OK)
            CoUninitialize();
        return 0;
    }

    // 点了 Windows 通知：shell 用协议唤醒本程序，这里把请求转给已在运行的实例。
    if (std::ranges::find(args, L"--activate") != args.end()) {
        if (HWND engine = FindWindowW(L"WcnEngine", nullptr))
            PostMessageW(engine, WM_APP + 3, 0, 0);
        return 0;
    }

    // 补丁面板的提权子进程（B）：--a11y-elevated patch|restore [路径] --a11y-out=<文件>
    // 面板撞 err=5 时用 UAC 拉起的管理员实例：只跑补丁操作、写结果文件、立即退出。
    // 必须放在自动降权 / 单实例 / 托盘创建之前，否则降权后照样写不了受保护目录。
    if (std::ranges::find(args, L"--a11y-elevated") != args.end()) {
        std::wstring outFile;
        std::vector<std::wstring> a11yArgs;
        for (auto& a : args) {
            if (a == L"--a11y-elevated")
                continue;
            if (a.rfind(L"--a11y-out=", 0) == 0) {
                outFile = a.substr(11);
                continue;
            }
            a11yArgs.push_back(a);
        }
        return A11yElevatedMain(a11yArgs, outFile);
    }

    // 提权实例收不到托盘点击（UIPI），先自动降回普通权限再跑。
    const bool asUser = std::ranges::find(args, L"--as-user") != args.end();
    if (!asUser && !demo && !dump && IsElevated()) {
        if (RelaunchAsUser()) {
            wcn::Log(L"start: 当前是管理员权限，已用普通权限重新拉起后退出");
            return 0;
        }
        wcn::Log(L"start: 警告——管理员权限运行，托盘右键点击会被 UIPI 拦掉");
    }

    HANDLE mutex = nullptr;
    if (!demo) {
        mutex = CreateMutexW(nullptr, TRUE, L"Local\\WeChatNotify.SingleInstance");
        if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
            CloseHandle(mutex);
            return 0;
        }
    }

    wcn::ToastHost& host = wcn::ToastHost::Get();
    if (!host.Create(instance))
        return 1;

    Config cfg = LoadConfig();
    LoadAvatars(cfg);
    LoadSources(cfg);
    cfg.autostart = AutostartOn();

    // 「来源」页识别：把 uia_reader 的实例枚举适配给面板。
    wcn::SetInstancesProvider([]() {
        std::vector<wcn::SourceInstance> out;
        for (const auto& info : wcn::DetectWeChatInstances()) {
            wcn::SourceInstance si;
            si.pid = info.pid;
            si.exe = info.exe;
            si.hasWindow = info.hasWindow;
            out.push_back(std::move(si));
        }
        return out;
    });

    auto applyOptions = [&] {
        wcn::CardOptions o;
        o.timeoutSec = cfg.timeout;
        o.maxCards = cfg.maxCards;
        o.corner = cfg.corner;
        o.theme = cfg.theme;
        // 胶囊（render==2）和「自定义」里形态为胶囊的（custom_style==1）都走自绘胶囊卡
        const bool custom = (cfg.render == 3);
        const bool mac = (cfg.render == 2) || (custom && cfg.customStyle == 1);
        o.style = mac ? 1 : 0;
        // 高度有下限：Win11 卡片要放得下「顶栏 + 标题 + 一行正文」，胶囊只要一行
        const int minH = mac ? wcn::kMinCardHeightMac : wcn::kMinCardHeightCard;
        const int maxH = mac ? wcn::kMaxCardHeightMac : wcn::kMaxCardHeight;
        if (custom) {
            o.radius = cfg.customRadius;
            o.opacity = cfg.customOpacity;
            o.blur = cfg.customBlur;
            o.shadow = cfg.customShadow;
            o.width = std::clamp(cfg.customWidth, wcn::kMinCardWidth, wcn::kMaxCardWidth);
            o.height = std::clamp(cfg.customHeight, minH, maxH);
        } else {
            o.radius = mac ? cfg.macRadius : cfg.cardRadius;
            o.opacity = mac ? cfg.macOpacity : cfg.cardOpacity;
            o.blur = mac ? cfg.macBlur : cfg.cardBlur;
            o.shadow = mac ? cfg.macShadow : cfg.cardShadow;
            o.width = std::clamp(mac ? cfg.macWidth : cfg.cardWidth, wcn::kMinCardWidth, wcn::kMaxCardWidth);
            o.height = std::clamp(mac ? cfg.macHeight : cfg.cardHeight, minH, maxH);
        }
        o.titlePos = cfg.sourceTitlePos;
        o.titleSep = cfg.sourceSep;
        o.clickOpen = cfg.clickOpen;
        o.avatarBtn = cfg.cardAvatarBtn;
        o.gpuRealtime = cfg.gpuRealtime;
        o.renderIntervalMs = cfg.renderIntervalMs;
        o.stackPaging = cfg.stackPaging;
        o.customPos = cfg.customPos;
        o.customX = cfg.customX;
        o.customY = cfg.customY;
        o.pauseOnHover = cfg.pauseOnHover;
        host.SetOptions(o);
        host.SetAvatars(cfg.notifyAvatar ? cfg.avatars : std::vector<std::pair<std::wstring, std::wstring>>());
    };
    applyOptions();

    // 「自定义位置」：拖测试卡 / 方向键微调 → 锚点写进配置。
    // 注意这里不能调 applyOptions()：它会 SetOptions→Relayout，把屏幕上正在显示的正常消息卡
    // 也按新锚点重排（表现为一按方向键正常卡就往上跳）。锚点已在卡片宿主侧直接更新，
    // 下一张新卡自然会用新位置；已显示的卡保持原位。
    host.SetPosHandler([&](int x, int y) {
        cfg.customX = x;
        cfg.customY = y;
        SaveConfig(cfg);
        wcn::Log(L"card: 自定义位置已保存 (%d,%d)", x, y);
    });
    // 面板方向键微调：与鼠标拖动共用同一条「只写锚点、不重排」路径。
    wcn::SetPreviewMove([&](int dx, int dy) { host.MoveTestCardBy(dx, dy); });

    // Flash 兜底用 shell hook 监听任务栏闪烁；引擎窗口是顶层窗口，可注册。
    const UINT shellHookMsg = RegisterWindowMessageW(L"SHELLHOOK");
    const BOOL shellHooked = shellHookMsg && RegisterShellHookWindow(host.Engine());
    g_flashHooked = shellHooked != FALSE;
    if (shellHooked)
        wcn::Log(L"flash: shell hook 已注册（msg=%u，仅 UIA 空树时兜底）", shellHookMsg);
    else
        wcn::Log(L"flash: shell hook 注册失败 err=%lu", GetLastError());

    // Windows 通知后端：先注册 AUMID 与协议，否则 Show() 会静默失败。
    wcn::ToastInit(ExePath());
    wcn::ToastRegisterProtocol(ExePath());

    bool paused = false;
    // v2.6 仪表盘统计：累计/今日处理消息、送达成功率（落盘 stats.ini）
    wcn::StatsData stats = wcn::LoadStats();
    Tray tray;
    tray.hwnd = host.Engine();
    tray.Add(wcn::FindWeChatExe(), L"微信通知 · 已启动");
    if (!demo)
        tray.SetTip(L"微信通知 · 正在监听");

    // explorer 重启 / 睡眠唤醒后任务栏重建，托盘图标会消失。引擎窗口过程收到 TaskbarCreated
    // 广播时回调这里，重新注册图标并恢复当前暂停状态的提示文字。
    host.SetTaskbarResetHandler([&]() {
        tray.Add(wcn::FindWeChatExe(), paused ? L"微信通知 · 已暂停" : L"微信通知 · 正在监听");
    });

    // 统一出口：按设置决定弹自绘卡片还是 Windows 通知。
    // 取 exe 完整路径里的文件名（不带目录），用于来源的 exe 名匹配。
    auto exeBase = [](const std::wstring& path) {
        const wchar_t* p = wcsrchr(path.c_str(), L'\\');
        if (!p)
            p = wcsrchr(path.c_str(), L'/');
        return std::wstring(p ? p + 1 : path.c_str());
    };
    // 「来源」匹配：全局三轮 —— ① pid 精确 → ② 锚点会话名（仅登记 pid 已不在线的旧记录）
    // → ③ exe 名唯一兜底（同样仅登记 pid 已不在线）。没命中返回 nullptr。
    // 注意三轮必须全局扫描，不能逐条记录内部比：否则排在前面的旧记录会用锚点
    // 抢走新微信（pid 未登记）的消息，导致新实例复用旧名称（v2.3.2 实测 bug）。
    auto matchSource = [&](const wcn::Notice& n) -> const wcn::SourceEntry* {
        if (cfg.sources.empty())
            return nullptr;
        // ① pid 精确：最可靠，全局优先。该 pid 已被任何条目登记就直接认，
        //    后面的锚点/exe 兜底绝不再看（新识别的实例永远走自己的条目）。
        if (n.pid) {
            for (const auto& s : cfg.sources)
                if (s.pid && n.pid == s.pid)
                    return &s;
        }
        // ② ③ 收集兜底候选；「登记 pid 是否在线」要在有候选时才枚举一次微信进程。
        const wcn::SourceEntry* byAnchor = nullptr;
        const wcn::SourceEntry* byExe = nullptr;
        int exeMatches = 0;
        const std::wstring base = exeBase(n.exe);
        for (const auto& s : cfg.sources) {
            if (!byAnchor && !s.anchor.empty() && !n.chat.empty() && n.chat == s.anchor)
                byAnchor = &s; // 锚点会话名命中：重启后 pid 变了也认得
            if (!s.exe.empty() && !base.empty() && _wcsicmp(base.c_str(), s.exe.c_str()) == 0) {
                if (!byExe)
                    byExe = &s;
                ++exeMatches;
            }
        }
        if (!byAnchor && (!byExe || exeMatches != 1))
            return nullptr; // exe 名多处登记时不敢认，避免串号
        std::vector<DWORD> alivePids;
        bool aliveReady = false;
        auto pidAlive = [&](DWORD pid) -> bool {
            if (!aliveReady) {
                aliveReady = true;
                for (const auto& info : wcn::DetectWeChatInstances())
                    if (info.pid)
                        alivePids.push_back(info.pid);
            }
            return std::find(alivePids.begin(), alivePids.end(), pid) != alivePids.end();
        };
        // ② 锚点：只认「登记的 pid 已经不在线」的旧记录（微信重启后认回标题）。
        //    旧 pid 还活着时不认 —— 多开的新微信收到同名会话不再继承旧名称。
        if (byAnchor && !pidAlive(byAnchor->pid))
            return byAnchor;
        // ③ exe 兜底：同样只认登记 pid 已不在线的旧记录。
        //    登记的 pid 还活着 → 来消息的是后来多开的新微信，不该继承用户给它起的名称；
        //    新实例点「识别微信」会补一条默认 PID + 进程名的记录。
        if (byExe && exeMatches == 1 && !pidAlive(byExe->pid))
            return byExe;
        return nullptr;
    };

    auto Deliver = [&](const wcn::Notice& n, bool force = false, bool count = false) {
        // count=true 表示真实消息：勿扰拦截算失败，实际弹出算成功。预览/提示卡不传。
        wcn::Notice m = n;
        // 「来源」：命中则卡片标题加 [标题] 前缀、头像换成自定义图片。
        if (const wcn::SourceEntry* src = matchSource(n)) {
            m.sourceTitle = src->title;
            // 头像页给这个会话绑定了头像就不替换；没绑定才用来源图
            bool hasPageAvatar = false;
            if (!n.chat.empty()) {
                for (const auto& [name, path] : cfg.avatars)
                    if (_wcsicmp(name.c_str(), n.chat.c_str()) == 0 && !path.empty()) {
                        hasPageAvatar = true;
                        break;
                    }
            }
            if (!hasPageAvatar)
                m.sourceImage = src->image;
            wcn::Log(L"source: 命中 pid=%lu chat=%s → 标题[%s]", n.pid, n.chat.c_str(), src->title.c_str());
        }
        // 「通知显示内容」：显示会话关 = 不带会话名，两个子开关（头像/内容）一并失效；
        // 详情开但显示详情关 = 正文换成占位提示，不带消息信息。
        if (!cfg.notifyDetail) {
            m.chat.clear();
            if (!m.summary.empty())
                m.summary = L"收到一条新消息";
        } else if (!cfg.notifyContent && !m.summary.empty()) {
            m.summary = L"收到一条新消息";
        }
        const wchar_t* why = nullptr;
        // 「勿扰时@我会通知」：系统勿扰/专注/全屏本来该拦，但这条是在 @我 就放行。
        // 只在 @我时会提醒开着时生效，否则识别不出 @我，等于没开。
        const bool atMeBreak = m.rose && m.atMe && cfg.atMeBreakDnd && cfg.notifyAtMe;
        if (!force && !atMeBreak && DndBlocked(cfg, &why)) {
            if (count)
                wcn::RecordDelivery(stats, false);
            static ULONGLONG lastDndLog = 0;
            const ULONGLONG now = GetTickCount64();
            if (now - lastDndLog >= 10000) {
                lastDndLog = now;
                wcn::Log(L"dnd: %s，跳过 %s", why, m.chat.c_str());
            }
            return;
        }
        if (cfg.render == 1) {
            // 系统通知也带头像：显示头像开着且该会话绑定了图片时传入（toast 里 appLogoOverride 显示）。
            // 显示位置在系统通知标题上的语义：0 会话前 1 会话后（自定义名直接接在会话名前后，不带方括号）；
            // 2 标题栏：把「微信通知」换成来源标题；3 时间旁：系统通知没有可控的时间区，标题不动
            std::wstring toastTitle = m.chat;
            if (!m.sourceTitle.empty()) {
                const std::wstring sep = cfg.sourceSep.empty() ? L" " : cfg.sourceSep;
                if (cfg.sourceTitlePos == 0)
                    toastTitle = m.sourceTitle + sep + m.chat;
                else if (cfg.sourceTitlePos == 1)
                    toastTitle = m.chat + sep + m.sourceTitle;
                else if (cfg.sourceTitlePos == 2 && m.chat == L"微信通知")
                    toastTitle = m.sourceTitle;
            }
            // 头像：头像页绑定的优先，没绑定回退用来源图片（效果测试的「微信通知」没绑定头像也能带上）
            std::wstring avatarPath;
            if (cfg.notifyAvatar)
                for (const auto& [name, path] : cfg.avatars)
                    if (name == m.chat) {
                        avatarPath = path;
                        break;
                    }
            if (avatarPath.empty())
                avatarPath = m.sourceImage;
            // 顶部应用名只在「标题栏」模式跟随来源通知名，其余模式保持「微信通知」
            std::wstring appName = (cfg.sourceTitlePos == 2 && !m.sourceTitle.empty()) ? m.sourceTitle : std::wstring();
            if (!wcn::ToastShow(toastTitle, m.summary, cfg.timeout, avatarPath, appName))
                host.Show(m); // toast 发不出去就退回卡片，别把消息丢了
            if (count)
                wcn::RecordDelivery(stats, true);
        } else {
            host.Show(m);
            if (count)
                wcn::RecordDelivery(stats, true);
        }
    };

    // 托盘“预览一条通知”和设置里的“测试效果”共用。
    auto previewNotice = [&] {
        wcn::Notice n;
        n.chat = L"微信通知";
        n.summary = L"这是一条预览通知。";
        // 来源表非空时借第一条来源（pid/exe + 标题/头像），卡片能带上 [来源标题]，不再是光秃秃的“微信通知”
        if (!cfg.sources.empty()) {
            const wcn::SourceEntry& s = cfg.sources.front();
            n.pid = s.pid;
            n.exe = s.exe;
            n.sourceTitle = s.title;
            n.sourceImage = s.image;
        }
        n.drag = true; // 测试卡：开了「自定义位置」可以按住左键拖动（开关在卡窗口过程里判断）
        Deliver(n, true); // 测试效果不受勿扰模式影响
    };

    // 托盘「预览堆叠翻页」：临时开堆叠、弹 5 张演示卡（不写配置，关掉程序就恢复）。
    auto previewStack = [&] {
        wcn::CardOptions o = host.Options();
        o.stackPaging = true;
        o.maxCards = 5; // 演示要 5 张都留在屏上（配置不改）
        host.SetOptions(o);
        const int savedMax = cfg.maxCards; // 演示临时放宽，不写配置
        cfg.maxCards = 5;
        static const wchar_t* chats[] = {L"产品设计组", L"妈妈", L"文件传输助手", L"项目群", L"张三"};
        static const wchar_t* texts[] = {
            L"张工：新版任务栏的圆角和间距我调好了，你看下截图里的第三版。",
            L"今晚回家吃饭吗？我炖了排骨。",
            L"[图片]",
            L"李工：需求文档我已经更新到共享盘了，麻烦有空看一下。",
            L"在吗？有个事情想跟你确认一下。",
        };
        for (int i = 0; i < 5; ++i) {
            wcn::Notice n;
            n.chat = chats[i];
            n.summary = texts[i];
            n.exe = wcn::FindWeChatExe();
            n.demoHold = true;
            Deliver(n, true); // 演示不受勿扰/全屏拦截
        }
        cfg.maxCards = savedMax;
    };

    // 「来源」页「测试识别」：用选中来源的身份发一条假消息，走完整投递链（标题前缀 + 头像都会生效）。
    wcn::SetTestSource([&](const wcn::SourceEntry& s) {
        wcn::Notice n;
        n.pid = s.pid;
        n.exe = s.exe;
        n.chat = L"测试消息";
        n.summary = L"这是一条来源识别测试。";
        // 直接带上该来源的标题/头像：pid 失效或 exe 多处登记导致匹配不中时也能看到效果
        n.sourceTitle = s.title;
        n.sourceImage = s.image;
        Deliver(n, true);
    });

    std::unique_ptr<wcn::WeChatSource> reader;
    if (demo) {
        const std::wstring exe = wcn::FindWeChatExe();
        // --chat=名字 弹一张指定会话的测试卡（点卡片测「定位会话」用）
        std::wstring demoChat;
        for (const auto& a : args)
            if (a.rfind(L"--chat=", 0) == 0)
                demoChat = a.substr(7);
        if (demoStack) {
            previewStack();
        } else if (!demoChat.empty()) {
            wcn::Notice n;
            n.chat = demoChat;
            n.summary = L"这是一条定位会话测试消息，点卡片试试。";
            n.exe = exe;
            for (const auto& info : wcn::DetectWeChatInstances())
                if (info.pid && info.hasWindow) {
                    n.pid = info.pid;
                    break;
                }
            Deliver(n, true);
        } else {
        wcn::Notice a;
        a.chat = L"产品设计组";
        a.summary = L"张工：新版任务栏的圆角和间距我调好了，你看下截图里的第三版。";
        a.exe = exe;
        wcn::Notice b;
        b.chat = L"妈妈";
        b.summary = L"今晚回家吃饭吗？我炖了排骨。";
        b.exe = exe;
        wcn::Notice c;
        c.chat = L"文件传输助手";
        c.summary = L"[图片]";
        c.exe = exe;
        Deliver(a, true); // demo 预览不受勿扰/全屏拦截
        Deliver(b, true);
        Deliver(c, true);
        }
    } else {
        reader = std::make_unique<wcn::WeChatSource>(
            [engine = host.Engine()](wcn::Notice n) {
                auto* copy = new wcn::Notice(std::move(n));
                if (!PostMessageW(engine, WM_APP + 1, 0, reinterpret_cast<LPARAM>(copy)))
                    delete copy;
            },
            [engine = host.Engine()](int unread) { PostMessageW(engine, WM_APP + 2, WPARAM(unread), 0); });
        reader->SetBlockOfficial(cfg.blockOfficial);
        reader->SetNotifyExisting(cfg.notifyExisting);
        reader->SetNotifyMuted(cfg.notifyMuted);
        reader->SetNotifyFocused(cfg.notifyFocused);
        reader->SetNotifyAtMe(cfg.notifyAtMe);
        reader->SetNotifyRedPacket(cfg.notifyRedPacket);
        reader->SetWatchOnly(cfg.watchOnly);
        reader->SetMuteKwNotify(cfg.muteKwNotify);
        reader->SetMyNames(cfg.myNames);
        reader->SetMaxRows(cfg.rows);
        reader->SetPollInterval(cfg.pollSeconds);
        reader->SetPollEnabled(cfg.pollEnabled);
        reader->SetMuteChats(cfg.muteChats);
        reader->SetWatchChats(cfg.watchChats);
        reader->SetWatchKeywords(cfg.superRemind ? cfg.watchKeywords : std::vector<std::wstring>{});
        {
            std::vector<std::tuple<unsigned long, std::wstring, bool>> sn;
            for (const auto& s : cfg.sources)
                sn.emplace_back(s.pid, s.exe, s.notify);
            reader->SetSourceNotify(std::move(sn));
        }
    }
    // 多开改名的微信进程（Weixi1/Weixi2 等）：让它和默认的 Weixin.exe 一样被发现。
    wcn::SetExtraWeChatProcs(cfg.wechatProcs);

    // 卡片上的“不再提醒”：把会话名写进 mute_chats，立刻落盘并同步给读取线程。
    host.SetMuteHandler([&](const std::wstring& chat) {
        if (chat.empty() || wcn::ChatNameMuted(cfg.muteChats, chat))
            return;
        cfg.muteChats.push_back(chat);
        SaveConfig(cfg);
        if (reader)
            reader->SetMuteChats(cfg.muteChats);
        wcn::RefreshSettingsMutes(cfg.muteChats);
        wcn::Log(L"mute: 不再提醒 %s（共 %zu 个）", chat.c_str(), cfg.muteChats.size());
        wcn::Notice n;
        n.chat = L"微信通知";
        n.summary = L"已不再提醒「" + chat + L"」，可在 设置 → 名单 → 不显示的会话 里恢复。";
        n.exe = wcn::FindWeChatExe();
        host.Show(n);
    });

    // 卡片上「获取头像」（规则页开关）：先按通知所属 pid 跳转到该会话，清掉未读红点后再抓头像并绑定。
    // 单击会话会把它标为已读——这是避免把红点截进头像的前提；找不到会话行时退回原抓取。
    host.SetAvatarHandler([&](const std::wstring& chat, unsigned long pid) {
        if (pid) {
            wcn::Log(L"avatar: 抓取前跳转会话 [%s] pid=%lu", chat.c_str(), pid);
            wcn::ActivateWeChat(pid);
            wcn::LocateWeChatSession(pid, chat); // 单击语义，等同「点击通知时」默认行为
            Sleep(200);                         // 等微信把列表里的未读红点清掉
        }
        std::wstring path;
        bool redDot = false;
        int fail = wcn::GrabFailNone;
        auto grab = [&] {
            path.clear();
            redDot = false;
            fail = wcn::GrabFailNone;
            return wcn::GrabChatAvatar(chat, path, &redDot, &fail);
        };
        bool ok = grab();
        if (ok && redDot) {
            // 跳转后红点还在（微信清角标慢一拍）：再等 0.5 秒重抓一次并覆盖。
            wcn::Log(L"avatar: 跳转后仍有红点，0.5 秒后重抓 [%s]", chat.c_str());
            Sleep(500);
            ok = grab();
        }
        wcn::Notice n;
        n.chat = L"微信通知";
        if (ok && !path.empty()) {
            const auto it = std::ranges::find_if(cfg.avatars, [&](const auto& kv) {
                return _wcsicmp(kv.first.c_str(), chat.c_str()) == 0;
            });
            if (it != cfg.avatars.end())
                it->second = path;
            else
                cfg.avatars.emplace_back(chat, path);
            SaveAvatars(cfg);
            host.SetAvatars(cfg.notifyAvatar ? cfg.avatars : std::vector<std::pair<std::wstring, std::wstring>>());
            // 面板可能正开着：同步头像表，避免切页/切换弹出样式时旧副本回写冲掉这条新绑定。
            wcn::RefreshSettingsAvatars(cfg.avatars);
            n.summary = redDot
                            ? L"已获取「" + chat + L"」的头像，但角上还带红点，建议清掉未读后重抓。"
                            : L"已获取「" + chat + L"」的头像，这张卡片以后就用它。";
        } else {
            const wchar_t* why = fail == wcn::GrabFailNoWindow ? L"微信窗口不可见"
                                 : fail == wcn::GrabFailCovered ? L"头像被窗口挡住"
                                 : fail == wcn::GrabFailProtected ? L"微信不提供头像接口"
                                                                 : L"抓取失败";
            n.summary = std::wstring(L"没抓到「") + chat + L"」的头像：" + why +
                        L"。可在 设置 → 会话头像 里手动挑图。";
        }
        n.exe = wcn::FindWeChatExe();
        host.Show(n);
        wcn::Log(L"avatar: 卡片获取头像 %s → %d（%s）", chat.c_str(), int(ok), n.summary.c_str());
    });

    // 关于页「检查更新」：后台查 release → 回 UI 弹确认 → 后台下载 → 回 UI 启动 updater。
    wcn::SetUpdateCheck([engine = host.Engine()](HWND) {
        std::thread([engine] {
            auto* r = new UpdateResult();
            r->info = wcn::FetchLatestRelease();
            r->ok = r->info.ok;
            r->newer = r->ok && wcn::CompareVersion(r->info.version, WCN_VERSION_WSTR) > 0;
            if (!r->info.ok)
                r->error = r->info.error;
            if (!PostMessageW(engine, kUpdateCheckedMsg, 0, reinterpret_cast<LPARAM>(r)))
                delete r;
        }).detach();
    });

    // v2.6 仪表盘：双击托盘打开。四项真实计数（成功率已按用户要求去掉）：
    //   总消息 = UIA 检测到的所有新消息（含被名单/勿扰/静音屏蔽、不通知的）；总处理消息 = 成功弹窗；今日两项同理。
    //   收到数由读取线程原子累加，这里（打开/刷新仪表盘时）抽取并入 stats 落盘；running = !paused。
    auto dashboardState = [&]() -> wcn::DashboardState {
        if (reader)
            wcn::SyncReceived(stats, reader->TakeReceived());
        wcn::DashboardState d;
        d.running = !paused;
        d.totalMsgs = stats.attempts;      // 总消息（含被屏蔽不通知的）
        d.total = stats.delivered;         // 总处理消息（成功弹窗）
        d.todayMsgs = stats.todayAttempts; // 今日总消息
        d.today = stats.today;             // 今日处理消息
        return d;
    };
    wcn::SetDashboardProvider([dashboardState] { return dashboardState(); });
    // 动作在 openSettings 定义之后注册（下面 SetDashboardAction）。

    auto openSettings = [&] {
        wcn::AppSettings current;
        current.render = cfg.render;
        current.seconds = cfg.timeout;
        current.theme = cfg.theme;
        current.autostart = cfg.autostart;
        current.rows = cfg.rows;
        current.maxCards = cfg.maxCards;
        current.stackPaging = cfg.stackPaging;
        current.corner = cfg.corner;
        current.customPos = cfg.customPos;
        current.cardRadius = cfg.cardRadius;
        current.cardOpacity = cfg.cardOpacity;
        current.cardBlur = cfg.cardBlur;
        current.cardShadow = cfg.cardShadow;
        current.macRadius = cfg.macRadius;
        current.macOpacity = cfg.macOpacity;
        current.macBlur = cfg.macBlur;
        current.macShadow = cfg.macShadow;
        current.customStyle = cfg.customStyle;
        current.customRadius = cfg.customRadius;
        current.customOpacity = cfg.customOpacity;
        current.customBlur = cfg.customBlur;
        current.customShadow = cfg.customShadow;
        current.cardWidth = cfg.cardWidth;
        current.cardHeight = cfg.cardHeight;
        current.macWidth = cfg.macWidth;
        current.macHeight = cfg.macHeight;
        current.customWidth = cfg.customWidth;
        current.customHeight = cfg.customHeight;
        current.pollEnabled = cfg.pollEnabled;
        current.pollSeconds = cfg.pollSeconds;
        current.renderIntervalMs = cfg.renderIntervalMs;
        current.flashGrab = cfg.flashGrab;
        current.cardAvatarBtn = cfg.cardAvatarBtn;
        current.gpuRealtime = cfg.gpuRealtime;
        current.pauseOnHover = cfg.pauseOnHover;
        current.blockOfficial = cfg.blockOfficial;
        current.readyCard = cfg.readyCard;
        current.notifyExisting = cfg.notifyExisting;
        current.notifyMuted = cfg.notifyMuted;
        current.notifyFocused = cfg.notifyFocused;
        current.notifyDetail = cfg.notifyDetail;
        current.notifyAvatar = cfg.notifyAvatar;
        current.notifyContent = cfg.notifyContent;
        current.dndSystem = cfg.dndSystem;
        current.dndFullscreen = cfg.dndFullscreen;
        current.atMeBreakDnd = cfg.atMeBreakDnd;
        current.notifyAtMe = cfg.notifyAtMe;
        current.notifyRedPacket = cfg.notifyRedPacket;
        current.watchOnly = cfg.watchOnly;
        current.muteKwNotify = cfg.muteKwNotify;
        current.myNames = cfg.myNames;
        current.muteChats = cfg.muteChats;
        current.watchChats = cfg.watchChats;
        current.contentKeywords = cfg.watchKeywords;
        current.superRemind = cfg.superRemind;
        current.wechatProcs = cfg.wechatProcs;
        current.avatars = cfg.avatars;
        current.sources = cfg.sources;
        current.sourceTitlePos = cfg.sourceTitlePos;
        current.sourceSep = cfg.sourceSep;
        current.clickOpen = cfg.clickOpen;
        wcn::OpenSettings(
            tray.hwnd, current,
            [&](const wcn::AppSettings& v) {
                cfg.render = v.render;
                cfg.timeout = v.seconds;
                cfg.theme = v.theme;
                cfg.autostart = v.autostart;
                cfg.rows = v.rows;
                cfg.maxCards = v.maxCards;
                cfg.stackPaging = v.stackPaging;
                cfg.corner = v.corner;
                cfg.customPos = v.customPos;
                cfg.cardRadius = v.cardRadius;
                cfg.cardOpacity = v.cardOpacity;
                cfg.cardBlur = v.cardBlur;
                cfg.cardShadow = v.cardShadow;
                cfg.macRadius = v.macRadius;
                cfg.macOpacity = v.macOpacity;
                cfg.macBlur = v.macBlur;
                cfg.macShadow = v.macShadow;
                cfg.customStyle = v.customStyle;
                cfg.customRadius = v.customRadius;
                cfg.customOpacity = v.customOpacity;
                cfg.customBlur = v.customBlur;
                cfg.customShadow = v.customShadow;
                cfg.cardWidth = v.cardWidth;
                cfg.cardHeight = v.cardHeight;
                cfg.macWidth = v.macWidth;
                cfg.macHeight = v.macHeight;
                cfg.customWidth = v.customWidth;
                cfg.customHeight = v.customHeight;
                cfg.pollEnabled = v.pollEnabled;
                cfg.pollSeconds = v.pollSeconds;
                cfg.renderIntervalMs = v.renderIntervalMs;
                cfg.flashGrab = v.flashGrab;
                cfg.cardAvatarBtn = v.cardAvatarBtn;
                cfg.gpuRealtime = v.gpuRealtime;
                cfg.pauseOnHover = v.pauseOnHover;
                cfg.blockOfficial = v.blockOfficial;
                cfg.readyCard = v.readyCard;
                cfg.notifyExisting = v.notifyExisting;
                cfg.notifyMuted = v.notifyMuted;
                cfg.notifyFocused = v.notifyFocused;
                cfg.notifyDetail = v.notifyDetail;
                cfg.notifyAvatar = v.notifyAvatar;
                cfg.notifyContent = v.notifyContent;
                cfg.dndSystem = v.dndSystem;
                cfg.dndFullscreen = v.dndFullscreen;
                cfg.atMeBreakDnd = v.atMeBreakDnd;
                cfg.notifyAtMe = v.notifyAtMe;
                cfg.notifyRedPacket = v.notifyRedPacket;
                cfg.watchOnly = v.watchOnly;
                cfg.muteKwNotify = v.muteKwNotify;
                cfg.myNames = v.myNames;
                cfg.muteChats = v.muteChats;
                cfg.watchChats = v.watchChats;
                cfg.watchKeywords = v.contentKeywords;
                cfg.superRemind = v.superRemind;
                cfg.wechatProcs = v.wechatProcs;
                cfg.avatars = v.avatars; // 「会话头像」页在同一面板里改动后经 changed 回传
                cfg.sources = v.sources; // 「来源」页在同一面板里改动后经 changed 回传
                cfg.sourceTitlePos = v.sourceTitlePos;
                cfg.sourceSep = v.sourceSep.empty() ? L" " : v.sourceSep;
                cfg.clickOpen = v.clickOpen;
                SaveAvatars(cfg);
                SaveSources(cfg);
                host.SetAvatars(cfg.notifyAvatar ? cfg.avatars : std::vector<std::pair<std::wstring, std::wstring>>());
                SaveConfig(cfg);
                SetAutostart(cfg.autostart);
                applyOptions();
                if (reader) {
                    reader->SetMaxRows(cfg.rows);
                reader->SetPollInterval(cfg.pollSeconds);
                reader->SetPollEnabled(cfg.pollEnabled);
                    reader->SetBlockOfficial(cfg.blockOfficial);
                    reader->SetNotifyExisting(cfg.notifyExisting);
                    reader->SetNotifyMuted(cfg.notifyMuted);
                    reader->SetNotifyFocused(cfg.notifyFocused);
                    reader->SetNotifyAtMe(cfg.notifyAtMe);
                    reader->SetNotifyRedPacket(cfg.notifyRedPacket);
                    reader->SetWatchOnly(cfg.watchOnly);
                    reader->SetMuteKwNotify(cfg.muteKwNotify);
                    reader->SetMyNames(cfg.myNames);
                    reader->SetMuteChats(cfg.muteChats);
                    reader->SetWatchChats(cfg.watchChats);
                    reader->SetWatchKeywords(cfg.superRemind ? cfg.watchKeywords
                                                             : std::vector<std::wstring>{});
                    {
                        std::vector<std::tuple<unsigned long, std::wstring, bool>> sn;
                        for (const auto& s : cfg.sources)
                            sn.emplace_back(s.pid, s.exe, s.notify);
                        reader->SetSourceNotify(std::move(sn));
                    }
                }
                if (cfg.render == 1)
                    wcn::ToastInit(ExePath());
                wcn::Log(L"settings: render=%d seconds=%d theme=%d autostart=%d rows=%d cards=%d corner=%d "
                         L"hover=%d official=%d ready=%d existing=%d muted=%d focused=%d "
                         L"mute_chats=%zu watch_chats=%zu keywords=%zu super_remind=%d "
                         L"dnd=%d/%d dnd_at_me=%d at_me=%d red_packet=%d my_names=%zu watch_only=%d",
                    cfg.render, cfg.timeout, cfg.theme, int(cfg.autostart), cfg.rows, cfg.maxCards, cfg.corner,
                    int(cfg.pauseOnHover), int(cfg.blockOfficial), int(cfg.readyCard), int(cfg.notifyExisting),
                    int(cfg.notifyMuted), int(cfg.notifyFocused), cfg.muteChats.size(),
                    cfg.watchChats.size(), cfg.watchKeywords.size(), int(cfg.superRemind),
                    int(cfg.dndSystem), int(cfg.dndFullscreen), int(cfg.atMeBreakDnd), int(cfg.notifyAtMe),
                    int(cfg.notifyRedPacket), cfg.myNames.size(), int(cfg.watchOnly));
            },
            previewNotice,
            // 头像页 / 名单页的候选列表：取读取线程最近一次读到的会话。
            // 面板每次取数都临时唤醒读取线程（2 秒有效、只更新快照不出卡），
            // 这样关掉定时读取时，在微信里滑列表也能自动累积新会话。
            [&]() {
                std::vector<std::wstring> names;
                if (reader) {
                    reader->WakeForPanel();
                    for (const wcn::ChatItem& item : reader->Snapshot())
                        names.push_back(item.name);
                }
                return names;
            },
            // 「刷新」：微信只向 UIA 暴露窗口里看得见的会话，在后台滚动列表扫一遍拿全
            [&]() {
                wcn::WeChatSource* src = reader.get();
                const int rows = cfg.rows;
                if (!src)
                    return;
                std::thread([src, rows]() {
                    std::vector<std::wstring> names;
                    if (src)
                        names = src->ScanAllChats(rows);
                    wcn::RefreshSettingsChats(std::move(names));
                }).detach();
            });
    };

    // 仪表盘动作：0 启动通知 1 停止通知 2 启动微信 3 设置
    auto setPaused = [&](bool value) {
        paused = value;
        host.SetPaused(paused);
        if (reader)
            reader->SetPostCards(!paused);
        const wchar_t* tip = paused ? L"微信通知 · 已暂停" : L"微信通知 · 正在监听";
        tray.SetTip(tip);
        wcn::Log(L"notify: %s（仪表盘）", paused ? L"停止通知" : L"启动通知");
        wcn::RefreshDashboard();
    };
    wcn::SetDashboardAction([&](int id) {
        if (id == 0) {
            // 启动通知：先确认会话列表是否读到。读不到就弹「请修复读不到会话」。
            const bool hasRows = reader && !reader->Snapshot().empty();
            if (!hasRows) {
                wcn::ShowDashboardConfirm(L"请修复读不到会话",
                    {L"当前没有读取到微信会话列表，通知可能无法弹出。", L"请点「修复」打开无障碍补丁面板。"},
                    L"修复", L"取消", [&](bool yes) {
                        if (yes)
                            ShowA11yPanel(GetModuleHandleW(nullptr));
                    });
                return;
            }
            setPaused(false);
        } else if (id == 1) {
            setPaused(true);
        } else if (id == 2) {
            // 启动微信三级兜底：运行中进程 → 注册表安装目录 → 文件选择框。
            std::wstring exe = wcn::FindWeChatExe();
            if (exe.empty()) {
                wchar_t dir[MAX_PATH]{};
                DWORD cb = sizeof dir;
                if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Tencent\\Weixin", L"InstallPath",
                                 RRF_RT_REG_SZ, nullptr, dir, &cb) == ERROR_SUCCESS && dir[0]) {
                    for (const wchar_t* name : {L"Weixin.exe", L"WeChat.exe"}) {
                        const std::wstring cand = std::wstring(dir) + L"\\" + name;
                        if (GetFileAttributesW(cand.c_str()) != INVALID_FILE_ATTRIBUTES) {
                            exe = cand;
                            break;
                        }
                    }
                }
            }
            if (exe.empty()) {
                wchar_t file[MAX_PATH * 2]{};
                OPENFILENAMEW ofn{};
                ofn.lStructSize = sizeof ofn;
                ofn.hwndOwner = tray.hwnd;
                ofn.lpstrFilter = L"微信主程序\0Weixin.exe;WeChat.exe\0所有程序\0*.exe\0";
                ofn.lpstrFile = file;
                ofn.nMaxFile = MAX_PATH * 2;
                ofn.lpstrTitle = L"请选择微信主程序（weixin.exe）";
                ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
                if (GetOpenFileNameW(&ofn))
                    exe = file;
            }
            if (!exe.empty())
                ShellExecuteW(nullptr, L"open", exe.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            else
                wcn::Log(L"wechat: 仪表盘启动微信取消或未找到主程序");
        } else if (id == 3) {
            openSettings();
        }
    });

    // Flash 兜底自测：绕过"UIA 空树"条件，直接预览一张通用卡片。
    if (std::ranges::find(args, L"--flash-test") != args.end()) {
        wcn::Notice n;
        n.chat = L"微信闪烁";
        n.summary = L"你有一条新消息";
        n.exe = wcn::FindWeChatExe();
        wcn::Log(L"flash: 测试卡片");
        Deliver(n, true);
    }

    // 自检用：直接打开设置面板
    if (std::ranges::find(args, L"--settings") != args.end() || std::ranges::find(args, L"--advanced") != args.end() ||
        std::ranges::find(args, L"--avatars") != args.end() || std::ranges::find(args, L"--sources") != args.end())
        openSettings();
    // 启动时默认打开仪表盘（"微信消息通知"页面）。
    // 带其它面板自检参数、或演示模式时不打扰；--dashboard 可强制打开。
    const bool noPanelArg =
        std::ranges::find(args, L"--settings") == args.end() &&
        std::ranges::find(args, L"--advanced") == args.end() &&
        std::ranges::find(args, L"--avatars") == args.end() &&
        std::ranges::find(args, L"--sources") == args.end() &&
        std::ranges::find(args, L"--about") == args.end() &&
        std::ranges::find(args, L"--donate") == args.end() &&
        std::ranges::find(args, L"--principle") == args.end() &&
        std::ranges::find(args, L"--a11y") == args.end() &&
        std::ranges::find(args, L"--daily") == args.end();
    if ((!demo && !demoStack && noPanelArg) ||
        std::ranges::find(args, L"--dashboard") != args.end())
        wcn::OpenDashboard(tray.hwnd);
    if (std::ranges::find(args, L"--about") != args.end())
        wcn::OpenAbout(tray.hwnd);
    if (std::ranges::find(args, L"--donate") != args.end())
        wcn::OpenDonate(tray.hwnd);
    if (std::ranges::find(args, L"--principle") != args.end())
        wcn::OpenPrinciple(tray.hwnd);
    if (std::ranges::find(args, L"--a11y") != args.end())
        ShowA11yPanel(instance);
    // 自检：每日消息统计面板（独立窗口）
    if (std::ranges::find(args, L"--daily") != args.end())
        wcn::OpenDailyStats(tray.hwnd);
    // 自检用：强制弹出「没有检测到会话」确认框（与仪表盘点「启动通知」读不到会话时同一段）。
    if (std::ranges::find(args, L"--test-no-session") != args.end()) {
        wcn::OpenDashboard(tray.hwnd);
        wcn::ShowDashboardConfirm(L"请修复读不到会话",
            {L"当前没有读取到微信会话列表，通知可能无法弹出。", L"请点「修复」打开无障碍补丁面板。"},
            L"修复", L"取消", [](bool) {});
    }

    int unreadTotal = 0;
    bool readyShown = false;
    MSG msg;
    // 闪烁兜底的延迟判定：闪烁先触发秒读，1.5 秒后复查该 pid 是否读到了会话列表；
    // 读到了（正常卡片已出）就不再出闪烁卡，避免「正常消息 + 闪烁卡」双弹。
    constexpr UINT_PTR kFlashCheckTimer = 0x5F1A;
    constexpr ULONGLONG kFlashCheckDelayMs = 1500;
    std::map<DWORD, ULONGLONG> pendingFlashCheck;
    std::map<DWORD, ULONGLONG> lastFlashCardByPid; // pid -> 最近一次闪烁卡时间（按 pid 独立限流）
    // 来源自动清理：微信进程全部退出后，清掉「没起名、没锚点、没图片」的默认条目
    // （命名条目保留，重启后锚点仍能认回标题）。连续 2 轮（约 60 秒）检测不到微信
    // 才动手，避免微信快速重启时误清；面板开着时跳过——面板持有旧副本，回写会把
    // 清掉的条目带回来。用户 2026-12-05 要求。
    constexpr UINT_PTR kSourceSweepTimer = 0x5F1B;
    int sourceSweepMisses = 0;
    SetTimer(host.Engine(), kSourceSweepTimer, 30000, nullptr);

    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        // 微信全退后清理默认来源条目（30 秒一轮）
        if (msg.hwnd == host.Engine() && msg.message == WM_TIMER && msg.wParam == kSourceSweepTimer) {
            if (wcn::DetectWeChatInstances().empty()) {
                if (++sourceSweepMisses >= 2 && !wcn::SettingsPanelOpen()) {
                    sourceSweepMisses = 0;
                    const size_t before = cfg.sources.size();
                    cfg.sources.erase(std::remove_if(cfg.sources.begin(), cfg.sources.end(),
                                        [](const wcn::SourceEntry& s) {
                                            return s.title.empty() && s.anchor.empty() && s.image.empty();
                                        }),
                                      cfg.sources.end());
                    if (cfg.sources.size() != before) {
                        SaveSources(cfg);
                        wcn::Log(L"sourceSweep: 微信已全部退出，清理 %zu 条默认来源，保留 %zu 条命名条目",
                                 before - cfg.sources.size(), cfg.sources.size());
                    }
                }
            } else {
                sourceSweepMisses = 0;
            }
            continue;
        }
        // 闪烁兜底延迟复查：到点后看该 pid 是否已读到会话
        if (msg.hwnd == host.Engine() && msg.message == WM_TIMER && msg.wParam == kFlashCheckTimer) {
            const ULONGLONG nowT = GetTickCount64();
            for (auto it = pendingFlashCheck.begin(); it != pendingFlashCheck.end();) {
                if (nowT < it->second) {
                    ++it;
                    continue;
                }
                const DWORD pid = it->first;
                it = pendingFlashCheck.erase(it);
                if (!reader || paused)
                    continue;
                if (reader->PidRecentlyReadWithin(pid, DWORD(kFlashCheckDelayMs) + 4000))
                    continue; // 秒读成功了：正常卡片通道在工作，不再兜底
                ULONGLONG& lastCard = lastFlashCardByPid[pid];
                if (nowT - lastCard < kFlashCardGapMs)
                    continue;
                lastCard = nowT;
                wcn::Notice n;
                n.chat = L"微信闪烁";
                n.summary = L"你有一条新消息";
                n.pid = pid; // 补上 pid：让「来源」匹配能按实例认号
                n.exe = wcn::FindWeChatExe();
                wcn::Log(L"flash: pid %lu 延迟确认读不到会话，发兜底卡片", pid);
                Deliver(n);
            }
            if (pendingFlashCheck.empty())
                KillTimer(host.Engine(), kFlashCheckTimer);
            continue;
        }
        // Flash 兜底：微信窗口在任务栏闪烁 = 有新消息。按「该窗口所属 pid 最近 30 秒
        // 是否读到过会话列表」判定：双开时一个实例正常、另一个读不到，读不到的实例
        // 闪烁仍能出通用卡片；全局 Reading() 做不到（会被正常实例压住）。30 秒宽限也
        // 盖掉微信前台活跃时某轮读空的瞬时抖动，避免误发。
        if (shellHooked && msg.hwnd == host.Engine() && msg.message == shellHookMsg &&
            msg.wParam == HSHELL_FLASH && reader && !paused) {
            const HWND flashed = reinterpret_cast<HWND>(msg.lParam);
            if (IsWeChatFlashWindow(flashed, cfg.wechatProcs)) {
                const DWORD flashedPid = wcn::WindowPid(flashed);
                if (cfg.flashGrab)
                    reader->Wake(); // 闪烁秒读：不等 2 秒轮询，抢在微信把未读清零之前读一轮
                // 按 pid 独立限流：多开时 A 闪烁不能压掉 B 的卡片。
                static ULONGLONG lastFlashLog = 0;
                const ULONGLONG now = GetTickCount64();
                if (now - lastFlashLog >= 10000) {
                    lastFlashLog = now;
                    wcn::Log(L"flash: 收到微信窗口 %p (pid %lu) 闪烁，pidReading=%d，秒读=%s", flashed, flashedPid,
                             reader->PidRecentlyRead(flashedPid) ? 1 : 0, cfg.flashGrab ? L"开" : L"关");
                }
                ULONGLONG& lastCard = lastFlashCardByPid[flashedPid];
                if (reader->PidRecentlyRead(flashedPid) || now - lastCard < kFlashCardGapMs) {
                    // 该 pid 最近读得到会话（正常卡片通道在工作）/ 限流窗口内：不出兜底卡
                } else if (!pendingFlashCheck.count(flashedPid)) {
                    // 先别急着弹：闪烁已触发秒读，延迟 1.5 秒复查——真读不到会话才兜底，
                    // 避免正常卡片和闪烁卡双弹（用户 2026-12-05 反馈）。
                    // 注意：lastCard 只能在真正发卡时更新（见上方复查分支）。这里提前写会让
                    // 复查时 nowT-lastCard < kFlashCardGapMs 被限流跳过，兜底卡永远发不出来。
                    // 已在复查队列中的 pid 不重复排队，避免连续闪烁把复查时间无限后延。
                    pendingFlashCheck[flashedPid] = now + kFlashCheckDelayMs;
                    SetTimer(host.Engine(), kFlashCheckTimer, 300, nullptr);
                }
            }
            continue;
        }
        // 检查更新完成：弹确认，用户同意就后台下载。
        if (msg.hwnd == host.Engine() && msg.message == kUpdateCheckedMsg) {
            std::unique_ptr<UpdateResult> r(reinterpret_cast<UpdateResult*>(msg.lParam));
            if (r) {
                if (!r->ok) {
                    wcn::Log(L"update: 检查失败 %s", r->error.c_str());
                    wcn::SetUpdateStatus(L"检查失败：" + r->error + L"（需能访问 github.com）", false);
                } else if (!r->newer) {
                    wcn::SetUpdateStatus(L"已是最新版本 v" + std::wstring(WCN_VERSION_WSTR) + L"，发现 " +
                                             r->info.version, true);
                } else {
                    auto* job = new UpdateResult();
                    job->info = r->info;
                    wcn::ShowUpdateConfirm(L"发现新版本",
                        {L"新版本 " + r->info.version + L"，当前 v" + std::wstring(WCN_VERSION_WSTR),
                         L"下载后自动替换并重启，旧版留一份 .backup。", L"是否现在更新？"},
                        L"立即更新", L"取消",
                        [engine = host.Engine(), job](bool yes) {
                            if (!yes) {
                                delete job;
                                return;
                            }
                            wcn::SetUpdateStatus(L"正在下载 " + job->info.version + L"…", true);
                            wcn::SetUpdateProgress(0); // 显式置 0 显示空槽，慢速下载也能立刻看到进度条
                            std::thread([engine, job] {
                                const std::wstring dir = wcn::UpdateDir();
                                // 下载到更新目录用固定名，避免版本升级后残留多个 exe；目标文件名始终不变。
                                const std::wstring dest = dir + L"\\WeChatNotify.exe";
                                int lastPct = -1;
                                auto onProgress = [engine, &lastPct](unsigned long long done, unsigned long long total) {
                                    // total=0（服务器没给 Content-Length）时不显示百分比，避免 0/0。
                                    const int pct = total ? int(done * 100 / total) : 0;
                                    if (pct != lastPct) {
                                        lastPct = pct;
                                        PostMessageW(engine, kUpdateProgressMsg, WPARAM(pct), 0);
                                    }
                                };
                                job->ok = wcn::DownloadAsset(job->info.url, dest, job->info.digest, job->error, onProgress);
                                wcn::SetUpdateProgress(-1); // 结束隐藏进度条
                                if (job->ok)
                                    wcn::SetUpdateStatus(L"已下载 " + job->info.version + L"…", true);
                                job->path = job->ok ? dest : std::wstring();
                                if (!PostMessageW(engine, kUpdateDownloadedMsg, 0, reinterpret_cast<LPARAM>(job)))
                                    delete job;
                            }).detach();
                        });
                }
            }
            continue;
        }
        // 下载进度：转发到关于页进度条（百分比在线程侧已做去重）。
        if (msg.hwnd == host.Engine() && msg.message == kUpdateProgressMsg) {
            wcn::SetUpdateProgress(int(msg.wParam));
            continue;
        }
        // 下载完成：提示后拉起新 exe 的 --apply-update，自己退出。
        if (msg.hwnd == host.Engine() && msg.message == kUpdateDownloadedMsg) {
            std::unique_ptr<UpdateResult> r(reinterpret_cast<UpdateResult*>(msg.lParam));
            if (r) {
                if (!r->ok) {
                    wcn::Log(L"update: 下载失败 %s", r->error.c_str());
                    wcn::SetUpdateStatus(L"下载失败：" + r->error, false);
                } else {
                    // r 的生命周期交给 UI 回调（确认 / 取消都在这里释放），避免弹窗期间被回收。
                    UpdateResult* job = r.release();
                    wcn::ShowUpdateConfirm(L"新版本已下载",
                        {L"点确定后将自动替换并重启程序。"}, L"确定替换", L"稍后",
                        [job](bool yes) {
                            if (!yes) {
                                delete job;
                                return;
                            }
                            std::wstring updaterArgs = L"--apply-update=" + std::to_wstring(GetCurrentProcessId()) +
                                                       L" --apply-target=\"" + wcn::CurrentExePath() + L"\"";
                            ShellExecuteW(nullptr, L"open", job->path.c_str(), updaterArgs.c_str(), nullptr,
                                          SW_SHOWNORMAL);
                            wcn::Log(L"update: 已启动 updater，准备退出");
                            delete job;
                            PostQuitMessage(0);
                        });
                }
            }
            continue;
        }
        // 读取线程送来的新消息：在这里统一分发，不再交给引擎窗口。
        if (msg.hwnd == host.Engine() && msg.message == WM_APP + 1) {
            std::unique_ptr<wcn::Notice> n(reinterpret_cast<wcn::Notice*>(msg.lParam));
            if (n)
                Deliver(*n, false, true); // 真实微信消息计入仪表盘统计
            continue;
        }
        // Windows 通知被点击 → 切回微信
        if (msg.hwnd == host.Engine() && msg.message == WM_APP + 3) {
            wcn::ActivateWeChatAny();
            continue;
        }
        if (msg.hwnd == tray.hwnd && (msg.message == wcn::kTrayForward || msg.message == kTrayMessage)) {
            wcn::Log(L"tray: 回调 %04X", LOWORD(msg.lParam));
            switch (LOWORD(msg.lParam)) {
            case WM_LBUTTONDBLCLK:
                wcn::OpenDashboard(tray.hwnd);
                break;
            case WM_RBUTTONUP:
            case WM_CONTEXTMENU: {
                // 新版外壳会连着发 RIGHTUP 和 CONTEXTMENU，这里做个去抖，避免弹两次。
                static DWORD lastMenu = 0;
                const DWORD now = GetTickCount();
                if (now - lastMenu < 400)
                    break;
                lastMenu = now;
                // 自绘菜单（traymenu.cpp）：系统 TrackPopupMenu 做不出圆角、大行高、淡分隔线。
                const std::vector<wcn::TrayMenuItem> items = {
                    {L"暂停通知", kMenuPause, paused, false},
                    {L"预览一条通知", kMenuTest, false, false},
                    {L"消息统计", kMenuDailyStats, false, false},
                    {L"", 0, false, true},
                    {L"打开配置/日志目录", kMenuConfig, false, false},
                    {L"生成诊断报告…", kMenuDiag, false, false},
                    {L"修复读不到会话…", kMenuA11yPatch, false, false},
                    {L"", 0, false, true},
                    {L"设置", kMenuSettings, false, false},
                    {L"打赏", kMenuDonate, false, false},
                    {L"关于", kMenuAbout, false, false},
                    {L"", 0, false, true},
                    {L"退出", kMenuExit, false, false},
                };
                POINT pt{};
                GetCursorPos(&pt);
                ForceForeground(tray.hwnd);
                const UINT cmd = wcn::ShowTrayMenu(tray.hwnd, items, pt);
                wcn::Log(L"tray: 菜单选择 %u", cmd);
                if (cmd == kMenuPause) {
                    paused = !paused;
                    host.SetPaused(paused);
                    if (reader)
                        reader->SetPostCards(!paused);
                    tray.SetTip(paused ? L"微信通知 · 已暂停" : L"微信通知 · 正在监听");
                } else if (cmd == kMenuTest) {
                    previewNotice();
                } else if (cmd == kMenuDailyStats) {
                    wcn::OpenDailyStats(tray.hwnd);
                } else if (cmd == kMenuSettings) {
                    openSettings();
                } else if (cmd == kMenuDonate) {
                    wcn::OpenDonate(tray.hwnd);
                } else if (cmd == kMenuAbout) {
                    wcn::OpenAbout(tray.hwnd);
                } else if (cmd == kMenuConfig) {
                    // 配置和日志在同一个目录，菜单合并成一项
                    ShellExecuteW(nullptr, L"open", wcn::AppDataDir().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                } else if (cmd == kMenuDiag) {
                    WriteDiagnosticsAndOpen();
                } else if (cmd == kMenuA11yPatch) {
                    // 打开内置的「无障碍读取控件」补丁面板（原来是独立的 WeChatA11yPatch.exe）
                    ShowA11yPanel(GetModuleHandleW(nullptr));
                } else if (cmd == kMenuExit) {
                    PostQuitMessage(0);
                }
                break;
            }
            default:
                break;
            }
            continue;
        }
        if (msg.hwnd == tray.hwnd && msg.message == WM_APP + 2) {
            unreadTotal = int(msg.wParam);
            if (!paused) {
                wchar_t tip[128]{};
                swprintf_s(tip, unreadTotal > 0 ? L"微信通知 · %d 条未读" : L"微信通知 · 正在监听", unreadTotal);
                tray.SetTip(tip);
            }
            // 一张"已就绪"通知：让用户确认程序真的在工作，而不是静默挂着。
            // 依赖微信读取就绪；没检测到微信时不弹这一张。
            if (cfg.readyCard && !readyShown && reader && reader->Reading()) {
                readyShown = true;
                wcn::Notice n;
                n.chat = L"微信通知";
                n.summary = unreadTotal > 0 ? L"已开始监听 · 当前 " + std::to_wstring(unreadTotal) + L" 条未读"
                                            : L"已开始监听，有新消息就弹在这里。";
                n.exe = wcn::FindWeChatExe();
                Deliver(n);
            }
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    wcn::CloseAllPanels();
    // 退出前把读取线程尚未抽取的「收到消息」并入统计并落盘（必须在 reader 销毁前取）。
    if (reader)
        wcn::SyncReceived(stats, reader->TakeReceived());
    if (reader)
        reader.reset();
    if (shellHooked)
        DeregisterShellHookWindow(host.Engine());
    tray.Remove();
    if (mutex) {
        ReleaseMutex(mutex);
        CloseHandle(mutex);
    }
    return 0;
}
