// 设置 / 关于 面板：一个自绘的 Win11 风格卡片窗口。
// 普通顶层窗口 + DWM 圆角（比分层窗口更好处理焦点与键盘），D2D 全程自绘：
// 单选、分段、开关、数字输入框都是自己画的，避免原生控件的旧版外观。
#include "settings.h"

#include "donors.h"
#include "log.h"
#include "resource.h"
#include "stats.h"
#include "uia_reader.h"
#include "wechat_parse.h"

#include <windows.h>
#include <windowsx.h>
#include <wincodec.h>
#include <atomic>

#include <d2d1.h>
#include <d2d1helper.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <cwchar>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <set>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace wcn {

// 「来源」页识别回调（主程序注册；进程枚举 + 可见窗口判定在那边）。
// 定义在匿名 namespace 之外，符号要对得上 settings.h 的 wcn 声明。
SettingsInstances g_instances;
void SetInstancesProvider(SettingsInstances provider) { g_instances = std::move(provider); }

// 「来源」页「测试识别」回调（主程序注册；构造假消息走完整投递链）。
SettingsTestSource g_testSource;
void SetTestSource(SettingsTestSource fn) { g_testSource = std::move(fn); }

// 「自定义位置」方向键微调回调（主程序注册 → 卡片宿主移动测试卡）。
SettingsPreviewMove g_previewMove;
void SetPreviewMove(SettingsPreviewMove fn) { g_previewMove = std::move(fn); }

namespace {

constexpr wchar_t kPanelClass[] = L"WcnPanel";

// DWM 属性号（Win11）
constexpr DWORD kDwmCorner = 33;
constexpr DWORD kDwmDark = 20;

constexpr int kSettings = 0, kAbout = 1, kAdvanced = 2, kMuted = 3, kWatched = 4, kProcs = 5, kPrinciple = 6,
              kAvatars = 7, kPrivacy = 8, kSources = 9, kDonate = 10, kContent = 11,
              kDashboard = 12,  // 仪表盘（托盘双击打开）
              kDailyStats = 13, // 每日消息统计（4 视图切换）
              kDonateRank = 14; // 打赏榜（关于页「打赏榜」按钮打开）

// 左侧竖排 Tab 的顺序与图形（v2.7：新增「隐私」放最后——通知显示内容从样式页搬到这里）
// 下标 = Tab 位置，TabIndexOf() 反查当前页在第几格
constexpr int kTabCount = 7;
// 名单 Tab 默认停在左格「超关注」；来源排在最后
constexpr int kTabModes[kTabCount] = {kSettings, kAvatars, kWatched, kPrivacy, kAdvanced, kSources, kAbout};
constexpr int kTabIcons[kTabCount] = {0, 3, 2, 4, 1, 5, 6}; // 0 滑杆 / 1 方框勾 / 2 圆点条目 / 3 人像 / 4 通知卡 / 5 层叠窗口 / 6 信息
constexpr const wchar_t* kTabLabels[kTabCount] = {L"样式", L"头像", L"名单", L"通知", L"规则", L"来源", L"关于"};

static int TabIndexOf(int mode)
{
    // 名单页两段共用一格：kTabModes 里填的是进 Tab 时落到的那段（kWatched），
    // 停在另一段（kMuted）时也要高亮同一格
    if (mode == kMuted)
        mode = kWatched;
    for (int i = 0; i < kTabCount; ++i)
        if (kTabModes[i] == mode)
            return i;
    return 0;
}

// 「不显示的会话」页一屏能放几行
// 绿色开关的尺寸：高 16 与 14px 正文的字面高度齐平，宽 2:1（v2.5 从 44x24 缩小）
constexpr float kTogW = 32, kTogH = 16;

constexpr int kMuteVisible = 8;
constexpr int kSourceVisible = 6; // 「来源」页一屏最多列 6 个微信实例（下方留给进程名区）
constexpr int kProcChipMax = 32;  // 已添加进程名标签数量上限（超宽走水平滚动，不必再卡 6 个）
// 名单页一屏行数：超关注页底部有「只弹超关注名单」卡、不显示页底部有「触发关键词时提醒」卡，各放 8 行；
// 内容页开关卡占「获取数量」的位置（更靠下），列表多放 1 行
inline int MuteRowsOf(int mode)
{
    return mode == kContent ? kMuteVisible + 1 : kMuteVisible;
}
constexpr float kMuteRowH = 34;  // DIP

enum Hit {
    kNone = 0,
    kClose,
    kRowCard,     // 通知模式第 1 格（卡片）
    kRowToast,    // 通知模式第 2 格（胶囊）
    kRowMac,      // 通知模式第 3 格（系统）
    kRowCustom,   // 通知模式第 4 格（自定义）
    kTitleMode,   // 「通知模式」标题行（只出说明浮层）
    kTitleTheme,  // 「主题模式」标题行（只出说明浮层）
    kTest,
    kCustomPos, // 「自定义位置」开关（效果测试上方那块）：通知弹在拖测试卡设定的位置
    kSeconds,
    kSegLight,    // 主题第 1 格（浅色）
    kSegDark,     // 主题第 2 格（深色）
    kSegAuto,     // 主题第 3 格（系统）
    kSegAdaptive, // 主题第 4 格（随背景）
    kAutostart,
    kOpenLog,
    kCheckUpdate,
    kDonateRankBtn,
    kMore,
    kBack,
    kCardsField,
    kPollSeconds,  // 规则页「消息获取」卡：列表获取间隔（秒）
    kRenderMs,     // 规则页「消息获取」卡：实时渲染间隔（毫秒）
    kCorner0,                     // 之后 6 个：卡片位置（右右下/右上/左下/左上/中上/中下）
    kTog0 = kCorner0 + 6,         // 之后 17 个：开关槽位（设置页 3/@我；设置页 9/13/14 通知显示内容 +
                                  //          10 个提醒范围 + 2 个新增：定时读取/闪烁秒读）
    kMuteNav = kTog0 + 17,        // 设置页底部：进入「不显示的会话」
    kWatchNav,                    // 设置页：进入「关注的会话」
    kAvatarNav,                   // 设置页：进入「会话头像」
    kMuteField,                   // 「不显示的会话」页：关键词输入框
    kAddKeyword,                  // 「不显示的会话」页：添加按钮
    kMuteCountField,              // 「不显示的会话」页：获取对话数
    kMuteRow0 = kMuteCountField + 1, // 之后 kMuteVisible 个：名单行
    // 必须在名单行区间之后，否则会被 RectOfHit/HelpFor 的「名单行」范围判断吞掉（表现为浮层定位到 0,0）
    kMyNamesField = kMuteRow0 + kMuteVisible, // 设置页：我的昵称卡
    kWatchOnly,                               // 「关注的会话」页：只显示关注的会话开关
    kCountRefresh,                            // 名单页：重新读一次微信会话列表
    kAvatarOpenDir,                           // 「会话头像」页：打开微信头像缓存目录
    kAvatarGrabAll,                           // 「会话头像」页：一键抓取列表里还没绑头像的会话
    kAvatarClear,                             // 「会话头像」页：一键清空（解除全部绑定 + 图片移入回收站）
    kConfirmYes,                              // 清空确认弹窗：确认
    kConfirmNo,                               // 清空确认弹窗：取消
    kTab0,                                    // 左侧 Tab：样式 / 隐私 / 头像 / 名单 / 规则（kTabCount 格）
    kListSeg0 = kTab0 + kTabCount,            // 名单页内分段：超关注 / 不显示 / 会话中的内容（3 格）
    kListSeg1 = kListSeg0 + 1,                // 第二格显式占位：不然下面 kSliderRadius 自增会撞上它
    kListSeg2 = kListSeg0 + 2,                // 第三格（会话中的内容）同样显式占位
    kSliderRadius = kListSeg0 + 3,   // 样式页「卡片外观」卡：圆角（0–60 px）
    kSliderOpacity,  // 透明（0–100%）
    kSliderBlur,     // 模糊（0–50）
    kSliderShadow,   // 阴影（0–100%）
    kSliderHeight,   // 高度（卡片 80 / 胶囊 44 – 120 px）
    kSliderWidth,    // 宽度（200–500 px）
    kSliderVal0 = kSliderWidth + 1, // 之后 6 个：滑块右侧数值（点击可手动输入）
    // 「来源」页：识别按钮 + 每行（标题框/选图/删除）
    kSourceDetect = kSliderVal0 + 6, // 顶部「识别微信」按钮
    kSourceTest,                 // 「测试识别」按钮：弹一条带来源标题/头像的假通知
    kSourceField,                // 当前选中行的标题输入框（EDIT 子窗口）
    kSourcePickImage,            // 当前选中行「选图片」按钮
    kSourceDelete,               // 当前选中行「删除」按钮
    kSourceRow0 = kSourceDelete + 1, // 之后 kSourceVisible 行：每行一个来源
    kSourceProcField = kSourceRow0 + kSourceVisible, // 「额外进程名」输入框
    kSourceProcAdd,              // 「添加进程名」按钮
    kSourceProcChip0,            // 已添加的进程名标签（主体不响应，只有右侧 × 响应）
    kSourceChipX0 = kSourceProcChip0 + kProcChipMax, // 标签右侧的 ×（删除该进程名），占 kProcChipMax 个槽位
    // 下面必须显式跳过 × 的 kProcChipMax(32) 个槽位：不然模态框/行首头像/行尾 ×/名称位置/
    // kSearch 全部自增撞进 × 的数值区间，RectOfHit 的 chip 区间会抢先命中，
    // rProcChip 为空时兜底返回 rSourceCard → 「名称位置」的说明浮层锚到说明卡上（2026-12-05 实测）。
    kSourceNotif0 = kSourceChipX0 + kProcChipMax, // 来源行内的「显示通知」勾选框（× 左边），占 kSourceVisible 个槽位
    kSourceModalField = kSourceNotif0 + kSourceVisible, // 标题小窗的输入框（通知名）
    kSourceModalSep,             // 标题小窗右侧的输入框（标题分隔符，全局）
    kSourceModalNo,              // 标题小窗的「取消」按钮
    kSourceModalOk,              // 标题小窗的「保存」按钮
    kSourceAvatar0,              // 来源行行首头像：点击给该来源选图片
    kSourceRowX0 = kSourceAvatar0 + kSourceVisible, // 之后 kSourceVisible 个：来源行右侧的 ×（删除该来源）
    // 下面必须显式跳过 × 的 6 个槽位：不然从 144 重新自增，第 2 行 × 会撞上左滚按钮、
    // 第 3/4 行 × 撞上「名称位置」（2026-12-05 用户实测「第 2 行 × 点了没反应」的根因）
    kSourceProcPrev = kSourceRowX0 + kSourceVisible, // 进程名标签条左滚按钮
    kSourceProcNext,             // 进程名标签条右滚按钮
    kSourcePos0,                 // 「名称位置」四个选项：0 会话前 1 会话后 2 标题栏 3 时间旁（样式页）
    kSearch = kSourcePos0 + 4,   // 名单页 / 头像页：搜索按钮（kSourcePos0+1..3 已被四段占用，跳开）
    kListScroll,                 // 名单 / 头像页：列表滚动条（按住拖动）
    kOpenLocate,                 // 规则页「点击通知时」卡：跳转到微信会话窗口
    kOpenIndep,                  // 规则页「点击通知时」卡：显示独立会话窗口
    kCardAvatarBtn,               // 规则页「提醒范围」卡第 6 行：通知卡片上显示「获取头像」按钮
    // 样式页「弹出样式」：标题（只出说明）+ 平铺展开 / 堆叠翻页 两按钮。
    // 放在枚举末尾，绝不插在带区间长度的成员（kTog0/kMuteRow0/kSourceChipX0 等）后面，避免数值撞车。
    kTitlePopup,
    kPopupFlat,
    kPopupStack,
    kGitHubLink, // 关于页版本号下方项目主页超链接（放在枚举末尾，避开区间型枚举撞车）
    // v2.6 仪表盘：状态卡 + 控制中心（通知分段 + 启动微信/打开设置）。放末尾避开所有区间型枚举。
    kDashStart,      // 「启动通知」（分段格 1）
    kDashStop,       // 「停止通知」（分段格 2）
    kDashLaunch,     // 「启动微信」
    kDashSettings,   // 「打开设置」
    kDashStats,      // 「消息统计」（状态卡右上角，打开每日统计）
    // 每日统计面板：3 个视图按钮 + 7 个时间范围按钮 + 日历浮层。放末尾避开区间型枚举。
    kDailyView0,                              // 3 个：柱状图 / 趋势图 / 热力图
    kDailyRange = kDailyView0 + 3,            // 7 个：实时/7天/30天/日/周/月/自定义
    kCalPrevYear = kDailyRange + 7,           // 日历浮层： « 上一年 / ‹ 上月 / 42 格 / 下一年 » / 下月
    kCalPrev,
    kCalDay0,
    kCalNext = kCalDay0 + 42,
    kCalNextYear,
    kCalMon0,                                 // 月选择：12 个月份格
    kCalOk = kCalMon0 + 12,                   // 仅自定义保留：确定 / 取消
    kCalCancel,
    // 热力图（按月）：收到/通知 指标分段 + ‹ › 切换月份。放末尾避开区间型枚举。
    kHeatRecv,
    kHeatNotify,
    kHeatPrevMon,
    kHeatThisMon,   // 「月」：回到当前月
    kHeatNextMon,
    // 热力图月份选择浮层：悬停「年月」按钮弹出。放末尾避开区间型枚举。
    kHeatMonPrevYear,
    kHeatMonNextYear,
    kHeatMon0,                  // 12 个月格
    kHeatMonLast = kHeatMon0 + 11,
    // 规则页「消息获取」卡：GPU 实时渲染（CPU/GPU 模式切换）。
    // 放枚举末尾，避开所有区间型枚举，防止撞车。
    kGpuRealtime,
    kDonateLink, // 打赏榜底部致谢文字：纯文字点击跳转打赏页（不做按钮外观）
};


// 滑块上下限：
//   0 圆角（卡片 60 / 胶囊 34） 1 透明 0–100% 2 模糊 0–50 3 阴影 0–100%
//   4 高度（卡片 95–130 / 胶囊 44–120） 5 宽度 200–500 px
inline int SliderMax(int idx, bool mac)
{
    switch (idx) {
    case 0: return mac ? 34 : 60;
    case 1: return 100;
    case 2: return 50;
    case 3: return 100;
    case 4: return mac ? kMaxCardHeightMac : kMaxCardHeight;
    default: return kMaxCardWidth;
    }
}

inline int SliderMin(int idx, bool mac)
{
    if (idx == 4)
        return mac ? kMinCardHeightMac : kMinCardHeightCard;
    if (idx == 5)
        return kMinCardWidth;
    return 0;
}

// 滑块命中 → 第几个，-1 = 不是滑块
inline int SliderIndex(int hit)
{
    const int i = hit - kSliderRadius;
    return (i >= 0 && i < 6) ? i : -1;
}

// 三种外观各有一套值：render==2（胶囊）读 mac*，render==3（自定义）读 custom*，其余（默认卡片 / 系统）读 card*
inline bool IsMacStyle(const AppSettings& st)
{
    if (st.render == kRenderMac)
        return true;
    if (st.render == kRenderCustom)
        return st.customStyle == 1; // 自定义：形态由 customStyle 决定（0 卡片 / 1 胶囊）
    return false;
}

inline int& SlideRef(AppSettings& st, int idx)
{
    if (st.render == kRenderCustom) {
        switch (idx) {
        case 0: return st.customRadius;
        case 1: return st.customOpacity;
        case 2: return st.customBlur;
        case 3: return st.customShadow;
        case 4: return st.customHeight;
        default: return st.customWidth;
        }
    }
    const bool mac = IsMacStyle(st);
    switch (idx) {
    case 0: return mac ? st.macRadius : st.cardRadius;
    case 1: return mac ? st.macOpacity : st.cardOpacity;
    case 2: return mac ? st.macBlur : st.cardBlur;
    case 3: return mac ? st.macShadow : st.cardShadow;
    case 4: return mac ? st.macHeight : st.cardHeight;
    default: return mac ? st.macWidth : st.cardWidth;
    }
}

inline int SlideValue(const AppSettings& st, int idx)
{
    if (st.render == kRenderCustom) {
        switch (idx) {
        case 0: return st.customRadius;
        case 1: return st.customOpacity;
        case 2: return st.customBlur;
        case 3: return st.customShadow;
        case 4: return st.customHeight;
        default: return st.customWidth;
        }
    }
    const bool mac = IsMacStyle(st);
    switch (idx) {
    case 0: return mac ? st.macRadius : st.cardRadius;
    case 1: return mac ? st.macOpacity : st.cardOpacity;
    case 2: return mac ? st.macBlur : st.cardBlur;
    case 3: return mac ? st.macShadow : st.cardShadow;
    case 4: return mac ? st.macHeight : st.cardHeight;
    default: return mac ? st.macWidth : st.cardWidth;
    }
}

// 「自定义」：单独一套外观值。第一次进来时把当前那套（卡片或胶囊）搬过来，
// 之后两套彻底互不干扰。形态也跟来源走：胶囊搬过来还是胶囊，卡片搬过来还是卡片。
inline void PromoteToCustom(AppSettings& st)
{
    if (st.render == kRenderCustom)
        return; // 已经在自定义里了，不用搬
    const bool fromMac = (st.render == kRenderMac);
    // custom* 还是出厂值 → 说明用户还没单独调过，把当前这套搬过去
    if (st.customRadius == kCustomDefRadius && st.customOpacity == kCustomDefOpacity &&
        st.customBlur == kCustomDefBlur && st.customShadow == kCustomDefShadow &&
        st.customWidth == kCustomDefWidth && st.customHeight == kCustomDefHeight) {
        if (fromMac) {
            st.customRadius = st.macRadius;
            st.customOpacity = st.macOpacity;
            st.customBlur = st.macBlur;
            st.customShadow = st.macShadow;
            st.customWidth = st.macWidth;
            st.customHeight = st.macHeight;
        } else {
            st.customRadius = st.cardRadius;
            st.customOpacity = st.cardOpacity;
            st.customBlur = st.cardBlur;
            st.customShadow = st.cardShadow;
            st.customWidth = st.cardWidth;
            st.customHeight = st.cardHeight;
        }
    }
    st.customStyle = fromMac ? 1 : 0; // 形态跟来源走
    st.render = kRenderCustom;
}

// 按鼠标 x 换算数值：轨道两端对应上下限，拖到外面自动夹住
inline void SetSliderValue(AppSettings& st, int idx, float x, const D2D1_RECT_F& track)
{
    const bool mac = IsMacStyle(st);
    const float t = std::clamp((x - track.left) / std::max(1.0f, track.right - track.left), 0.0f, 1.0f);
    const int lo = SliderMin(idx, mac), hi = SliderMax(idx, mac);
    const int v = lo + int(std::lround(t * float(hi - lo)));
    SlideRef(st, idx) = v;
}

// 高度有下限（Win11 卡片放不下标题+正文就没意义），切外观后按新形态夹一次
inline void ClampCardHeight(AppSettings& st)
{
    const int lo = SliderMin(4, IsMacStyle(st)), hi = SliderMax(4, IsMacStyle(st));
    int& h = SlideRef(st, 4);
    h = std::clamp(h, lo, hi);
    int& w = SlideRef(st, 5);
    w = std::clamp(w, kMinCardWidth, kMaxCardWidth);
}

// 名单里的一行：手填的关键词，或微信当前会话（勾选 = 按整名屏蔽）
struct MuteRow {
    bool keyword = false;
    std::wstring text;
    bool operator==(const MuteRow&) const = default;
};

// 名称是否包含关键词（不区分大小写）：名单页 / 头像页的搜索过滤用
static bool NameHas(const std::wstring& text, const std::wstring& key)
{
    if (key.empty())
        return true;
    const size_t n = text.size(), m = key.size();
    if (m > n)
        return false;
    for (size_t i = 0; i + m <= n; ++i)
        if (_wcsnicmp(text.c_str() + i, key.c_str(), m) == 0)
            return true;
    return false;
}

struct Palette {
    D2D1_COLOR_F bg, card, border, text, sub, accent, ctrlBg, ctrlSel, hover;
};

Palette LightPalette()
{
    return {D2D1::ColorF(0xF3 / 255.0f, 0xF3 / 255.0f, 0xF3 / 255.0f),
            D2D1::ColorF(1.0f, 1.0f, 1.0f),
            D2D1::ColorF(0xE3 / 255.0f, 0xE3 / 255.0f, 0xE3 / 255.0f),
            D2D1::ColorF(0x1B / 255.0f, 0x1B / 255.0f, 0x1B / 255.0f),
            D2D1::ColorF(0x67 / 255.0f, 0x67 / 255.0f, 0x67 / 255.0f),
            D2D1::ColorF(0x07 / 255.0f, 0xC1 / 255.0f, 0x60 / 255.0f),
            D2D1::ColorF(0xEB / 255.0f, 0xEB / 255.0f, 0xEB / 255.0f),
            D2D1::ColorF(1.0f, 1.0f, 1.0f),
            D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.04f)};
}

Palette DarkPalette()
{
    return {D2D1::ColorF(0x20 / 255.0f, 0x20 / 255.0f, 0x20 / 255.0f),
            D2D1::ColorF(0x2B / 255.0f, 0x2B / 255.0f, 0x2B / 255.0f),
            D2D1::ColorF(0x3A / 255.0f, 0x3A / 255.0f, 0x3A / 255.0f),
            D2D1::ColorF(0xF5 / 255.0f, 0xF5 / 255.0f, 0xF5 / 255.0f),
            D2D1::ColorF(0xA8 / 255.0f, 0xA8 / 255.0f, 0xA8 / 255.0f),
            D2D1::ColorF(0x07 / 255.0f, 0xD6 / 255.0f, 0x6A / 255.0f),
            D2D1::ColorF(0x38 / 255.0f, 0x38 / 255.0f, 0x38 / 255.0f),
            D2D1::ColorF(0x50 / 255.0f, 0x50 / 255.0f, 0x50 / 255.0f),
            D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.06f)};
}

bool SystemUsesDark()
{
    DWORD light = 1, size = sizeof(light);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme",
                     RRF_RT_REG_DWORD, nullptr, &light, &size) == ERROR_SUCCESS)
        return light == 0;
    return false;
}

bool InRect(const D2D1_RECT_F& r, float x, float y) { return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom; }

// 鼠标悬停多久弹出这一项的说明（毫秒）。
constexpr UINT_PTR kHelpTimer = 4; // 1 = 光标闪烁，2 = 名单刷新，3 = 刷新快读，4 = 说明浮层（不能和 3 撞，否则说明不弹）
constexpr UINT_PTR kModalFocusTimer = 5; // 双击弹微信后延迟把光标还给标题输入框（微信抢前台会吞掉立即设置的焦点）
constexpr UINT_PTR kCalHoverTimer = 6; // 每日统计：悬停「周/月」按钮延迟弹日历（点击优先，故用定时器区分）
constexpr UINT_PTR kCalAutoCloseTimer = 7; // 悬停弹出的浮层：鼠标移开后延迟自动关闭
constexpr UINT_PTR kHeatMonHoverTimer = 8;     // 热力图：悬停「年月」按钮延迟弹月份选择浮层
constexpr UINT_PTR kHeatMonAutoCloseTimer = 9; // 热力图月份浮层：鼠标移开后延迟自动关闭
constexpr UINT kHelpDelayMs = 1000;
constexpr UINT kCalHoverMs = 450;  // 悬停多久弹日历浮层
constexpr UINT kCalAutoCloseMs = 1000; // 鼠标移开浮层后多久自动关闭（1 秒）
// 每日统计第二行 5 个按钮 → 内部 dailyRange_ 编码（0实时/1近7天/2近30天/3日/4周/5月/6自定义）
constexpr int kRangeBtnR[5] = {1, 2, 4, 5, 6};   // 7天 / 30天 / 周 / 月 / 自定义
const wchar_t* const kRangeBtnLabel[5] = {L"7天", L"30天", L"周", L"月", L"自定义"};

// 每项一句话说明：说清「开了会怎样、关了会怎样」，别写术语。
// 行的宽度按 12px 字号算：正文可用宽 248px，单行最多 20 个汉字，超了会被窗口右边切掉。
struct HelpTip {
    const wchar_t* title;
    const wchar_t* body;
};

// 「提醒范围」10 项对应的开关槽位（rTog[] 下标）。
// 布局和绘制必须用同一张表，否则状态会画到别的行、点击也会错行——这里只留一份。
// 前 5 项按用户要求搬到「通知」页（kNotiRange），剩下 5 项留在「规则」页（kRangeIdx）。
constexpr int kRangeIdx[5] = {5, 6, 7, 8, 11};
constexpr int kNotiRange[5] = {1, 2, 10, 0, 4};
// 「消息获取」卡的两个开关 + 头像页的滑动加载开关
constexpr int kTogPoll = 15, kTogFlash = 16;

const HelpTip* HelpFor(int hit, int mode = -1)
{
    static const HelpTip tipCard{L"通知模式 / 卡片",
                                 L"程序自绘卡片，显示会话名和消息摘要。\n"
                                 L"样式、位置、张数、停留时间都能调。"};
    static const HelpTip tipToast{L"通知模式 / 系统",
                                  L"走 Windows 通知中心，锁屏也能看到。\n"
                                  L"外观由系统决定，改不了圆角和按钮。"};
    static const HelpTip tipMac{L"通知模式 / 胶囊",
                                L"胶囊风格卡片：左侧程序图标、\n"
                                L"粗体标题 + 正文，连续曲率圆角。"};
    static const HelpTip tipTest{L"效果测试",
                                 L"立刻弹一条演示通知，确认样式和位置。\n"
                                 L"只预览，不改设置，也不影响真实消息。"};
    static const HelpTip tipCustomPos{L"任意位置",
                                      L"点一下立刻弹测试卡：按住左键拖动，\n"
                                      L"或用方向键移动（按住Shift键时1px微调）。\n"
                                      L"位置即调即存，通知固定弹在那里。\n"
                                      L"与其余六个位置互斥：生效时六个位置置灰；\n"
                                      L"再点一下或点任一固定位置可退出。"};
    static const HelpTip tipSeconds{L"消息显示",
                                    L"通知停留几秒，可填 1–120。\n"
                                    L"卡片和系统通知都按这个时间消失。"};
    static const HelpTip tipTheme{L"主题模式",
                                  L"浅色 / 深色：固定用哪套配色。\n"
                                  L"系统：跟随 Windows，系统切换时自动变。"};
    static const HelpTip tipCustom{L"通知模式 / 自定义",
                                   L"自己调的一套外观：圆角 / 透明 / 模糊 / 阴影\n"
                                   L"单独存一份，和卡片、胶囊互不干扰。\n"
                                   L"拖动下面的滑块就会自动切到这一档。"};
    static const HelpTip tipAdaptive{L"主题模式 / 随背景",
                                     L"按通知的实际背景决定文字用黑还是白。\n"
                                     L"开了模糊、背后是深色壁纸时，也不会出现\n"
                                     L"「深色背景 + 黑字」看不清的情况。"};
    static const HelpTip tipModeTitle{L"通知模式",
                                      L"卡片 = Win11 风格自绘卡片；胶囊 = macOS 圆角胶囊；\n"
                                      L"系统 = Windows 通知中心；自定义 = 自己调的一套。"};
    static const HelpTip tipThemeTitle{L"主题模式",
                                       L"浅色 / 深色：固定配色。\n"
                                       L"系统：跟随 Windows。随背景：按通知实际背景定文字黑白。"};
    static const HelpTip tipPopupTitle{L"弹出样式",
                                       L"平铺展开 = 多张通知卡依次往上叠着排。\n"
                                       L"堆叠翻页 = 多张卡叠成一摞，鼠标停在卡上\n"
                                       L"滚滚轮翻牌（只有最前一张显示正文）。"};
    static const HelpTip tipShowDetail{L"显示通知内容",
                                       L"开启后，通知里显示会话名（谁发来的），\n"
                                       L"下面的头像和消息也才有意义。\n"
                                       L"关掉 = 只显示「收到一条新消息」。"};
    static const HelpTip tipShowAvatar{L"显示头像",
                                       L"开启后，卡片和胶囊显示头像。"};
    static const HelpTip tipShowContent{L"显示消息",
                                        L"开启后，通知里显示消息正文。"};
    static const HelpTip tipMute{L"不显示的会话",
                                 L"名单里的会话一律不提醒：超关注、红包、\n"
                                 L"@我、关键词命中都破不了（绝对屏蔽）。\n"
                                 L"关键词按包含匹配。唯一破例见下方开关。"};
    static const HelpTip tipWatch{L"超关注的会话",
                                  L"会话名/群里发送者名要完全相同才提醒，\n"
                                  L"短名不命中长名；可破微信免打扰，\n"
                                  L"但破不了「不显示的会话」。"};
    static const HelpTip tipAvatar{L"会话头像设置",
                                   L"点会话名自动抓取、点头像手动挑图。"};
    static const HelpTip tipWatchOnly{L"只弹超关注名单",
                                      L"打开后只有名单命中才弹，其余全不弹。\n"
                                      L"@我、红包、微信免打扰都不例外，一律拦。\n"
                                      L"名单空着打开 = 一条都不弹，先加几个。"};
    static const HelpTip tipSuper{L"免打扰会话也提醒",
                                  L"打开后免打扰的会话会弹，\n"
                                  L"但可被不显示的会话给拦截掉。"};
    static const HelpTip tipMuteKw{L"收到会话中的内容时会提醒",
                                   L"打开后当收到会话中的内容关键词时会弹。"};
    static const HelpTip tipContentKw{L"内容关键词输入框",
                                      L"输入消息里可能出现的关键词，\n"
                                      L"支持中文输入法和粘贴。\n"
                                      L"开启「免打扰会话也提醒」后生效。"};
    static const HelpTip tipMore{L"更多设置选项",
                                 L"卡片样式、位置、提醒范围、开机自启。"};
    static const HelpTip tipCards{L"同屏最多",
                                  L"同屏最多叠几张卡片，可填 1–20。\n"
                                  L"超出后最旧的一张先消失，不会丢消息。"};
    static const HelpTip tipCorner{L"卡片位置",
                                   L"贴哪个位置弹出：四角、上下居中或任意位置。\n"
                                   L"多屏时贴主屏。与「任意位置」互斥：\n"
                                   L"任意位置生效时此项置灰，点任一位置即可退出。"};
    static const HelpTip tipPauseHover{L"悬停时不消失通知",
                                       L"鼠标停在卡片上时卡片不会自动消失，\n"
                                       L"移开继续倒计时，方便读完长消息。"};
    static const HelpTip tipDndSystem{L"随系统不显示通知",
                                      L"打开专注、勿扰或关横幅时不弹。\n"
                                      L"识别系统当前状态。"};
    static const HelpTip tipDndFullscreen{L"全屏时不显示通知",
                                          L"前台有全屏程序时不弹：\n"
                                          L"游戏、全屏视频、投屏、演示都算。"};
    static const HelpTip tipAtMeDnd{L"勿扰时@我会通知",
                                    L"开了「随系统」或「全屏」不显示通知时，\n"
                                    L"@我 的消息仍然弹出来。\n"
                                    L"需同时打开「@我时会提醒」。"};
    static const HelpTip tipAtMe{L"@我时会提醒",
                                 L"群里 @ 你时一律提醒：不显示的照弹。\n"
                                 L"免打扰群@我时会提醒。\n"
                                 L"认 [有人@我]、@所有人 和「@昵称」。"};
    static const HelpTip tipRadius{L"圆角",
                                   L"通知卡片的四角弧度，0 = 直角。\n"
                                   L"卡片最多 60 px，胶囊最多 34 px。"};
    static const HelpTip tipBlur{L"模糊",
                                 L"卡片背后的内容做毛玻璃模糊（0–50）。\n"
                                 L"数值就是模糊半径，越大越糊。\n"
                                 L"20–30 有明显磨砂感，50 接近一片色。\n"
                                 L"要先调低「透明」才看得出。"};
    static const HelpTip tipShadow{L"阴影",
                                   L"卡片外投影的浓淡（0–100%）。\n"
                                   L"30 是默认，0 = 完全没阴影，贴住桌面。\n"
                                   L"卡片和胶囊各存一套值。"};
    static const HelpTip tipOpacity{L"透明",
                                    L"通知卡片的背景不透明度。\n"
                                    L"100% = 完全不透明。\n"
                                    L"调低能看见后面的窗口内容。\n"
                                    L"过低会看不清字。"};
    static const HelpTip tipMyNames{L"我的昵称",
                                    L"填微信昵称，多个用 | 分隔，打空格即可。\n"
                                    L"只用于认「@昵称」这种 @我。"};
    static const HelpTip tipOfficial{L"不显示公众号通知",
                                     L"公众号、订阅号的消息不当新消息提醒。\n"
                                     L"群里正常聊天不受影响。"};
    static const HelpTip tipReadyCard{L"启动时弹出提示卡",
                                      L"启动后弹一张「已开始监听」的卡片。\n"
                                      L"只在启动时一次，用来确认程序在工作。"};
    static const HelpTip tipExisting{L"提醒已存在的未读",
                                     L"启动时已有的未读也提醒一次。\n"
                                     L"关掉就只提醒启动之后到达的消息。"};
    static const HelpTip tipMuted{L"静音会话也会提醒",
                                  L"微信里设了消息免打扰的会话也弹。\n"
                                  L"关掉后只弹 @我 和超关注名单里的会话。"};
    static const HelpTip tipRedPacket{L"微信红包特别提醒",
                                      L"群里发红包时破例提醒，连免打扰和\n"
                                      L"「不显示的会话」也拦不住；只认真红包。"};
    static const HelpTip tipFocused{L"微信前台也会提醒",
                                    L"微信窗口在最前面时也弹。\n"
                                    L"默认关，避免正在聊天时被打扰。"};
    static const HelpTip tipAutostart{L"开机自启动",
                                      L"登录 Windows 后自动启动，只驻留托盘。"};
    static const HelpTip tipCardAvatarBtn{L"卡片里可获取头像",
                                          L"打开后，通知卡片上悬停会多出「获取头像」\n"
                                          L"按钮（在「不再提醒」左边）。点一下自动\n"
                                          L"抓取该会话在微信里的头像并绑定，卡片\n"
                                          L"下次显示就用这张图。需微信窗口可见且\n"
                                          L"头像没被别的窗口挡住。"};
    static const HelpTip tipGpuRealtime{L"GPU 实时渲染",
                                        L"打开（默认）：GPU 实时模糊卡片背后的窗口，\n"
                                        L"跟随桌面变化，截图/录屏也能拍到卡片。\n"
                                        L"关闭：切换为 CPU 渲染，毛玻璃是弹出时的\n"
                                        L"静态快照，更省电，实时渲染间隔随之禁用。"};
    static const HelpTip tipKwBtn{L"添加关键词",
                                  L"点「添加」或回车立即保存。\n"
                                  L"「不显示」按包含；「超关注」要整名。"};
    static const HelpTip tipKwField{L"关键词输入框",
                                    L"输入关键词，支持中文输入法和粘贴。"};
    static const HelpTip tipSearch{L"搜索",
                                   L"按输入框里的关键词筛选下面的列表，\n"
                                   L"只显示名称里含这个词的条目。\n"
                                   L"清空再搜一次可恢复全部。"};
    static const HelpTip tipCount{L"获取数量",
                                  L"从微信读多少行会话当候选，可填 1–100。\n"
                                  L"「已读 N」是实际读到的行数；\n"
                                  L"点「刷新」可重读一次。\n"
                                  L"太小可能漏掉排在后面的会话。"};
    static const HelpTip tipRowsList{L"名单里的行",
                                     L"点会话 = 勾选/取消；点 × = 删除。\n"
                                     L"取消勾选会连带删掉覆盖它的关键词。"};
    static const HelpTip tipOpenLog{L"打开日志目录",
                                    L"里面是 log.txt。\n"
                                    L"出问题时点托盘菜单生成诊断报告更省事。"};
    static const HelpTip tipDonateRank{L"打赏榜",
                                       L"看看支持过这个项目的朋友。"};
    static const HelpTip tipCheckUpdate{L"检查更新",
                                        L"从 GitHub 检查有没有新版本。\n"
                                        L"有新版会提示是否下载，确认后自动\n"
                                        L"替换并重启；旧版会留一份 .backup。\n"
                                        L"需要能访问 github.com。"};
    static const HelpTip tipGitHub{L"项目主页",
                                   L"打开 GitHub 项目主页：\n"
                                   L"github.com/Amo-1212/wechat-notify-pc\n"
                                   L"可查看源码、提问题、下载最新版。"};
    static const HelpTip tipHeight{L"高度",
                                   L"通知卡片的高度（卡片 95–130、胶囊 44–120 px）。\n"
                                   L"调高能多显示几行消息，胶囊默认 68。\n"
                                   L"卡片、胶囊、自定义各存一套。"};
    static const HelpTip tipWidth{L"宽度",
                                  L"通知卡片的宽度（200–500 px）。\n"
                                  L"调宽长消息能少换几行。\n"
                                  L"卡片、胶囊、自定义各存一套。"};
    static const HelpTip tipPoll{L"定时读取",
                                 L"打开后每隔几秒读一次微信会话列表，\n"
                                 L"有新消息才弹卡片。\n"
                                 L"关掉就只剩「图标闪烁时就读取」这条通道。"};
    static const HelpTip tipPollSecs{L"会话列表获取间隔",
                                     L"每隔几秒去微信读一次会话列表，\n"
                                     L"可填 1–60 秒。\n"
                                     L"数字越小越及时，CPU 占用略高。"};
    static const HelpTip tipRenderMs{L"实时渲染间隔",
                                     L"卡片毛玻璃实时采样背景的间隔，\n"
                                     L"可填 20–200 毫秒，默认 50。\n"
                                     L"数字越小跟随越及时，GPU 占用略高；\n"
                                     L"关闭「GPU 实时渲染」走 CPU 渲染时，\n"
                                     L"此值不再生效，输入框会禁用。"};
    static const HelpTip tipFlash{L"图标闪烁时就读取",
                                  L"任务栏里微信图标闪烁时，\n"
                                  L"立刻抢读一次会话列表。\n"
                                  L"抢在微信把未读清零之前读到消息。"};
    static const HelpTip tipSrcDetect{L"识别微信",
                                      L"列出当前有窗口的微信实例，\n"
                                      L"没登记的自动补一条默认条目。\n"
                                      L"新实例一律新建（PID+进程名），\n"
                                      L"不复用你给别的微信起的名字。"};
    static const HelpTip tipSrcTest{L"测试识别",
                                    L"立刻弹一条带来源标题和头像的\n"
                                    L"测试通知，验证效果，不影响真实消息。"};
    static const HelpTip tipSrcPos{L"名称位置",
                                   L"来源标题在通知卡片上的位置：\n"
                                   L"会话前 / 会话后 / 标题栏 / 时间旁。"};
    static const HelpTip tipSrcRow{L"来源行",
                                   L"单击选中；双击弹出这个微信的窗口\n"
                                   L"并打开起名小窗，给它起个名字。"};
    static const HelpTip tipSrcAvatar{L"来源图片",
                                      L"点行首小头像给这个微信挑一张图，\n"
                                      L"通知卡的头像就换成它。"};
    static const HelpTip tipSrcDel{L"删除来源",
                                   L"删掉这条登记；微信重启留下的\n"
                                   L"旧记录（pid 已失效）用它清理。"};
    static const HelpTip tipSrcTog{L"显示通知",
                                   L"勾上才弹这个微信实例的通知卡；\n"
                                   L"不勾只识别（改标题/头像仍可用）。\n"
                                   L"默认勾选。"};
    static const HelpTip tipSrcProc{L"额外进程名",
                                    L"微信被改名（如 Weixi1）后在这里\n"
                                    L"登记（不带 .exe），下一轮扫描开始识别。"};
    static const HelpTip tipOpenLocate{L"跳转到微信会话窗口",
                                       L"点通知卡片时打开微信主窗口，\n"
                                       L"并自动选中这条消息对应的会话。"};
    static const HelpTip tipOpenIndep{L"显示独立会话窗口",
                                      L"点通知卡片时直接弹出这个会话\n"
                                      L"的独立聊天窗口（双击会话的效果）。"};

    static const HelpTip* const kTogs[17] = {
        &tipPauseHover, &tipDndSystem,   &tipDndFullscreen, &tipAtMe,
        &tipOfficial,   &tipReadyCard,   &tipExisting,      &tipMuted,
        &tipFocused,    &tipShowDetail,  &tipAtMeDnd,       &tipRedPacket,
        nullptr,        &tipShowAvatar,  &tipShowContent,   &tipPoll,
        &tipFlash};

    if (hit == kSliderRadius)
        return &tipRadius;
    if (hit == kSliderOpacity)
        return &tipOpacity;
    if (hit == kSliderBlur)
        return &tipBlur;
    if (hit == kSliderShadow)
        return &tipShadow;
    if (hit == kSliderHeight)
        return &tipHeight;
    if (hit == kSliderWidth)
        return &tipWidth;
    if (hit >= kSliderVal0 && hit <= kSliderVal0 + 5)
        return HelpFor(kSliderRadius + (hit - kSliderVal0));
    if (hit == kMyNamesField)
        return &tipMyNames;
    if (hit == kOpenLocate)
        return &tipOpenLocate;
    if (hit == kOpenIndep)
        return &tipOpenIndep;
    if (hit == kPollSeconds)
        return &tipPollSecs;
    if (hit == kRenderMs)
        return &tipRenderMs;
    if (hit >= kTog0 && hit < kTog0 + 17)
        return kTogs[hit - kTog0];
    if (hit >= kMuteRow0 && hit < kMuteRow0 + MuteRowsOf(mode))
        return &tipRowsList;
    if (hit >= kCorner0 && hit < kCorner0 + 6)
        return &tipCorner;
    if (hit >= kSegLight && hit <= kSegAuto)
        return &tipTheme;
    if (hit == kSegAdaptive)
        return &tipAdaptive;
    // 「来源」页：按钮、名称位置、行 / 行首头像 / 行尾 ×、额外进程名
    if (hit >= kSourceRow0 && hit < kSourceRow0 + kSourceVisible)
        return &tipSrcRow;
    if (hit >= kSourceAvatar0 && hit < kSourceAvatar0 + kSourceVisible)
        return &tipSrcAvatar;
    if (hit >= kSourceRowX0 && hit < kSourceRowX0 + kSourceVisible)
        return &tipSrcDel;
    if (hit >= kSourceNotif0 && hit < kSourceNotif0 + kSourceVisible)
        return &tipSrcTog;
    if (hit >= kSourcePos0 && hit < kSourcePos0 + 4)
        return &tipSrcPos;
    switch (hit) {
    case kRowCard: return &tipCard;
    case kRowToast: return &tipMac; // 第 2 格显示 Mac（与 kRowMac 的提示互换）
    case kRowMac: return &tipToast;
    case kRowCustom: return &tipCustom;
    case kTitleMode: return &tipModeTitle;
    case kTitleTheme: return &tipThemeTitle;
    case kTitlePopup:
    case kPopupFlat:
    case kPopupStack: return &tipPopupTitle;
    case kTest: return &tipTest;
    case kCustomPos: return &tipCustomPos;
    case kSeconds: return &tipSeconds;
    case kCardsField: return &tipCards;
    case kAutostart: return &tipAutostart;
    case kCardAvatarBtn: return &tipCardAvatarBtn;
    case kGpuRealtime: return &tipGpuRealtime;
    case kOpenLog: return &tipOpenLog;
    case kCheckUpdate: return &tipCheckUpdate;
    case kDonateRankBtn: return &tipDonateRank;
    case kGitHubLink: return &tipGitHub;
    case kMore: return &tipMore;
    case kMuteNav: return &tipMute;
    case kWatchNav: return &tipWatch;
    case kAvatarNav: return &tipAvatar;
    case kMuteField: return mode == kContent ? &tipContentKw : &tipKwField;
    case kAddKeyword: return &tipKwBtn;
    case kSearch: return &tipSearch;
    case kMuteCountField: return &tipCount;
    case kWatchOnly:
        // 只弹超关注名单 / 免打扰会话也提醒 / 触发会话中的内容时会提醒：各自说明（用户 2026-12-05 定稿文案）
        return mode == kContent ? &tipSuper : mode == kMuted ? &tipMuteKw : &tipWatchOnly;
    case kSourceDetect: return &tipSrcDetect;
    case kSourceTest: return &tipSrcTest;
    case kSourceProcField:
    case kSourceProcAdd:
    case kSourceProcPrev:
    case kSourceProcNext: return &tipSrcProc;
    default: return nullptr;
    }
}

namespace {
// UI 线程卡死诊断：关键函数进出时打标记，看门狗线程发现 UI 线程 >2.5 秒没响应就把标记写日志。
std::atomic<const wchar_t*> g_uiMarker{L""};
struct UiMarker {
    const wchar_t* prev;
    explicit UiMarker(const wchar_t* m) : prev(g_uiMarker.exchange(m)) {}
    ~UiMarker() { g_uiMarker.store(prev); }
};

// 后台扫描读完的会话名先放这儿，PostMessage 回 UI 线程再取（Panel 里读）。
std::mutex g_scanMutex;
std::vector<std::wstring> g_scanNames;
bool g_scanReady = false;

// 「一键抓取」：后台线程逐个抓未绑定头像的会话，结果 PostMessage 回 UI 线程绑定落盘。
// UIA 遍历 + 抓屏都不能放 UI 线程；抓屏前先预扫描头像矩形，只有面板真的挡住截图区域才隐藏。
std::mutex g_batchMutex;
struct BatchItem {
    std::wstring chat, path;
    bool redDot = false; // 抓到的头像右上角带未读红点
    int fail = 0;        // GrabFail*：失败原因，完成后按原因给不同提示
};
std::vector<BatchItem> g_batchDone;
int g_batchTotal = 0, g_batchFinished = 0, g_batchOk = 0, g_batchRed = 0;
int g_batchNoWin = 0, g_batchCovered = 0, g_batchProtected = 0; // 失败原因计数（微信不可见 / 被遮挡 / 微信开了显示保护）
bool g_batchBusy = false;

bool IsDir(const std::wstring& path)
{
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

// 「文档」可能被重定向到别的盘（本机就在 D:），按已知文件夹取，别拼 %USERPROFILE%。
std::wstring DocumentsDir()
{
    PWSTR path = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, KF_FLAG_DEFAULT, nullptr, &path)) && path)
        out = path;
    if (path)
        CoTaskMemFree(path);
    return out;
}

// 手动选图的起点：系统的「图片」文件夹。
// 注意别用微信的 head_imgs：那里只有自己的头像（好友头像在加密库 head_image.db 里，不是散图）。
std::wstring PicturesDir()
{
    PWSTR path = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Pictures, KF_FLAG_DEFAULT, nullptr, &path)) && path)
        out = path;
    if (path)
        CoTaskMemFree(path);
    if (out.empty())
        out = DocumentsDir();
    return out;
}

// 程序自己存的头像目录（自动抓取的结果 + 手动选的也可以复制进来）
std::wstring AvatarDir() { return AppDataDir() + L"\\avatars"; }

std::wstring AvatarPathOf(const AppSettings& st, const std::wstring& chat)
{
    for (const auto& [name, path] : st.avatars)
        if (_wcsicmp(name.c_str(), chat.c_str()) == 0)
            return path;
    return {};
}

// 绑定表里的图片文件可能已被用户手动删掉：文件不存在就当没绑定，
// 一键抓取才会重抓、行显示回「默认」占位。
std::wstring AvatarFileOf(const AppSettings& st, const std::wstring& chat)
{
    const std::wstring path = AvatarPathOf(st, chat);
    if (path.empty() || GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
        return {};
    return path;
}

void SetAvatarPath(AppSettings& st, const std::wstring& chat, const std::wstring& path)
{
    for (auto& [name, p] : st.avatars) {
        if (_wcsicmp(name.c_str(), chat.c_str()) == 0) {
            p = path;
            return;
        }
    }
    st.avatars.emplace_back(chat, path);
}

void EraseAvatarPath(AppSettings& st, const std::wstring& chat)
{
    std::erase_if(st.avatars, [&](const auto& e) { return _wcsicmp(e.first.c_str(), chat.c_str()) == 0; });
}

// 选图对话框：起点就是微信头像缓存目录。微信缓存里的文件没有扩展名，
// 只给「图片」过滤会让整个目录看起来是空的 —— 所以「所有文件」放第一位并默认选中。
bool PickAvatarFile(HWND owner, const std::wstring& startDir, const std::wstring& chat, std::wstring& out)
{
    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dlg.GetAddressOf()))) ||
        !dlg)
        return false;
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST);
    const std::wstring title = L"选择「" + chat + L"」的头像图片";
    dlg->SetTitle(title.c_str());
    const COMDLG_FILTERSPEC types[] = {
        {L"所有文件（微信缓存无扩展名）", L"*.*"},
        {L"图片", L"*.jpg;*.jpeg;*.png;*.bmp;*.gif;*.webp"},
    };
    dlg->SetFileTypes(UINT(std::size(types)), types);
    dlg->SetFileTypeIndex(1);
    if (!startDir.empty() && IsDir(startDir)) {
        ComPtr<IShellItem> folder;
        if (SUCCEEDED(SHCreateItemFromParsingName(startDir.c_str(), nullptr, IID_PPV_ARGS(folder.GetAddressOf()))))
            dlg->SetFolder(folder.Get());
    }
    if (FAILED(dlg->Show(owner)))
        return false;
    ComPtr<IShellItem> item;
    if (FAILED(dlg->GetResult(item.GetAddressOf())) || !item)
        return false;
    PWSTR file = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &file)) || !file)
        return false;
    out = file;
    CoTaskMemFree(file);
    return !out.empty();
}
} // namespace

struct Panel {
    static constexpr UINT kScanDone = WM_APP + 21; // 后台扫描完成（PostMessage 回来）
    static constexpr UINT kBatchStep = WM_APP + 23; // 一键抓取：后台线程每抓完一个 PostMessage 一次
    static constexpr UINT kUpdateProgress = WM_APP + 24; // 更新下载进度：wParam=百分比，-1 隐藏
    static constexpr UINT kDonorsRefresh = WM_APP + 77;  // 在线打赏榜拉取完成（donors.cpp）

    HWND hwnd = nullptr;
    HWND owner = nullptr;
    int mode = kSettings;

    AppSettings st{};
    SettingsChanged changed;
    SettingsPreview preview;
    SettingsChats chats;
    SettingsDeepScan deepScan;          // 「刷新」时去后台滚动扫一遍全部会话
    std::vector<std::wstring> scanned_; // 上次滚动扫描到的完整会话列表

    ComPtr<ID2D1Factory> d2d;
    ComPtr<IDWriteFactory> dwrite;
    ComPtr<IWICImagingFactory> wic;
    ComPtr<ID2D1HwndRenderTarget> rt;
    ComPtr<IDWriteTextFormat> fTitle, fBody, fSmall, fNum, fRadio, fStatNum;

    // 应用图标（复用 exe 里的 IDI_APPICON），按渲染目标缓存
    ComPtr<ID2D1Bitmap> icon;
    bool iconTried = false;

    // 打赏页二维码（RCDATA 内嵌 PNG 解码），按渲染目标缓存
    ComPtr<ID2D1Bitmap> donateBmp_;
    // 打赏榜头像（RCDATA 内嵌 PNG 解码），按渲染目标缓存
    ComPtr<ID2D1Bitmap> supporterBmp_;
    // 打赏榜皇冠 1~4 名（RCDATA 内嵌 PNG 解码），按渲染目标缓存
    ComPtr<ID2D1Bitmap> crownBmp_[4];
    int supporterBmpSize_ = 0;   // 已缓存的小鱼头像目标直径（px）
    int crownBmpWidth_[4] = {};  // 已缓存的皇冠目标宽度（px）
    ComPtr<ID2D1Bitmap> donorBmp_[9]; // 在线打赏榜各席位头像（按渲染目标缓存）
    int donorBmpSize_[9] = {};
    std::wstring donorBmpFile_[9];

    float s = 1.0f;      // DPI 缩放
    int W = 340, H = 436; // DIP
    bool dark = false;
    int hover = kNone, pressed = kNone;
    int helpHover = kNone;   // 当前悬停的可说明项（比 hover 范围大：整行都算）
    int helpHit = kNone;     // 已经弹出说明的那一项
    D2D1_RECT_F rHelp{};     // 说明浮层的实际位置（点它只关浮层，不触发下面的控件）

    // 控件区域（DIP）
    D2D1_RECT_F rClose{}, rMode[4]{}, rTest{}, rCustomPos{}, rSec{}, rSeg[4]{}, rOpenLog{}, rCheckUpdate{}, rDonateRank{}, rGitHubLink{}, rDonateLink{};
    // 样式页第 1 张大卡：四组「标题行 + 按钮行」，标题各占一行
    D2D1_RECT_F rTitleMode{}, rTitleTheme{}, rTitlePos{}, rTitleName{}, rTitleOpen{}, rTitlePopup{};
    D2D1_RECT_F rPopup[2]{};
    D2D1_RECT_F rTab[kTabCount]{}; // 左侧 Tab（样式 / 隐私 / 头像 / 名单 / 规则）
    D2D1_RECT_F rListSeg[3]{}; // 名单页内分段（超关注 / 不显示 / 会话中的内容）
    // 更多设置选项页
    D2D1_RECT_F rMore{}, rBack{}, rCards{}, rCorner[6]{}, rTog[18]{}, rAutoAdv{}, rCardAvatarBtn{}, rMuteNav{},
                rWatchNav{}, rAvatarNav{}, rListCard{}, rMuteHit{}, rWatchHit{}, rAvatarHit{};
    D2D1_RECT_F rMyNamesCard{}, rMyNamesBox{}; // 我的昵称（my_names），输入框由 EDIT 子窗口实现
    D2D1_RECT_F rNotiCard{};                   // 样式页的「通知显示内容」卡（v2.1 从规则页挪来）
    // 样式页「卡片外观」卡：圆角 / 透明度两个滑块（v2.9）
    static constexpr int kSlideCount = 6; // 圆角 / 透明 / 模糊 / 阴影 / 高度 / 宽度
    D2D1_RECT_F rLookCard{}, rSlideRow[kSlideCount]{}, rSlideTrack[kSlideCount]{};
    D2D1_RECT_F rSlideVal[kSlideCount]{}; // 滑块右侧数值的输入框（点击可手动输入）
    std::wstring slideText[kSlideCount];  // 数值编辑缓存（编辑中不被 Paint 覆盖）
    // 「不显示的会话」页
    D2D1_RECT_F rKwCard{}, rKwBox{}, rKwBtn{}, rMuteCard{}, rCountCard{}, rCountField{}, rCountRefresh{};
    D2D1_RECT_F rGpuRealtime{};            // 规则页「消息获取」卡：GPU 实时渲染开关
    D2D1_RECT_F rWatchOnly{}; // 「只弹超关注名单」的开关本体（命中/悬停用）
    D2D1_RECT_F rWatchCard{}; // 装这个开关的那张 40 高卡片（v2.6 单独存，别再从开关反推卡顶）
    std::vector<D2D1_RECT_F> rMuteRow;
    std::vector<MuteRow> rows_; // 关键词行在前，微信会话行在后
    int muteScroll = 0;
    // 滚动条拖动（名单 / 头像页）：Paint 把轨道/滑块几何存下来，按住滑块上下拖
    D2D1_RECT_F rScrollTrack{}; // 轨道（列表够长才有效；短列表时置空）
    D2D1_RECT_F rScrollThumb{}; // 滑块矩形
    float scrollTrackTop_ = 0, scrollTrackBot_ = 0, scrollThumbH_ = 0, scrollSpan_ = 0;
    int scrollMax_ = 0;
    bool scrollDrag_ = false;
    float scrollGrabOff_ = 0;

    // 「会话头像」页：说明卡 + 会话列表（每行左边 22px 小头像）+ 底部三个按钮
    D2D1_RECT_F rAvatarNote{}, rAvatarOpen{}, rAvatarAll{}, rAvatarClear{};
    // v2.6 仪表盘：状态卡 + 控制中心（四个按钮）
    D2D1_RECT_F rDashStatus{}, rDashCtrl{}, rDashStart{}, rDashStop{}, rDashLaunch{}, rDashSettings{}, rDashStats{};
    // 每日统计面板：3 视图按钮 + 7 时间范围按钮 + 图表绘制区 + 日历浮层
    D2D1_RECT_F rDailyView[3]{}, rDailyRange[7]{}, rDailyChart{};
    // 热力图（按月）第二行：收到/通知 分段 + 上一月/下一月
    D2D1_RECT_F rHeatSeg[2]{}, rHeatPrev{}, rHeatThisMon{}, rHeatNext{};
    // 热力图月份选择浮层（悬停「年月」按钮弹出）
    bool heatMonOpen_ = false;
    bool heatMonAutoClose_ = false;
    int heatMonYear_ = 0;
    int heatMonHover_ = 0; // 悬停「年月」按钮待弹标记（点击优先）
    D2D1_RECT_F rHeatMonCard{}, rHeatMonPrevYear{}, rHeatMonNextYear{}, rHeatMonCell[12]{};
    // 图表 hover 数据提示：Paint 时缓存每个数据点的命中矩形 + 数值，OnMouseMove 命中后绘制 tooltip
    struct ChartHot {
        D2D1_RECT_F r{};
        std::wstring day;
        unsigned long long recv = 0, done = 0;
    };
    std::vector<ChartHot> chartHot_;
    int chartHotSel_ = -1; // 当前 hover 的数据点，-1 = 无
    float chartMouseX_ = 0, chartMouseY_ = 0; // 鼠标 DIP 位置（tooltip 跟随浮动）
    int dailyView_ = 0;   // 0 柱状 1 趋势 2 热力
    int heatMetric_ = 0;  // 热力图指标：0 收到 1 通知
    int heatYear_ = 0, heatMon_ = 0; // 热力图当前显示月份（0 表示尚未初始化）
    int dailyRange_ = 1;  // 默认近7天（实时/日按钮已删）；0实时 1近7天 2近30天 4周 5月 6自定义
    // 图表数据区间（由范围按钮/日历选择计算，闭区间 YYYY-MM-DD）
    std::wstring dailyFrom_, dailyTo_;
    bool dailyCustomRange_ = false; // 是否处于自定义区间（决定实时标签）
    int calHoverMode_ = 0;          // 悬停「周(4)/月(5)」按钮待弹的日历模式；0=无。点击优先，定时器到点才弹
    bool calAutoClose_ = false;     // 浮层是否由悬停弹出（需鼠标移开后 3 秒自动关闭）；点击弹出的自定义浮层不自动关
    // 日历浮层
    bool calOpen_ = false;
    int calMode_ = 3;              // 3 日 / 4 周 / 5 月 / 6 自定义（对应 dailyRange_）
    int calYear_ = 0, calMon_ = 0; // 浮层当前显示的年月
    std::wstring calFrom_, calTo_; // 浮层里已选的起止（日模式两点相同）
    int calDrag_ = 0;              // 自定义框选：0 未开始 1 已选起点待终点
    D2D1_RECT_F rCalCard{}, rCalPrevYear{}, rCalPrev{}, rCalNext{}, rCalNextYear{}, rCalOk{}, rCalCancel{}, rCalDay[42]{};
    D2D1_RECT_F rCalMonCell[12]{}; // 月选择：3 列 × 4 行月份宫格
    D2D1_RECT_F rConfirmCard{}, rConfirmYes{}, rConfirmNo{}; // 确认弹窗（面板内模态，关于页同款风格）
    int confirmWhat_ = 0;      // 0=无 1=清空头像确认 2=一键抓取确认 3=更新确认
    int confirmGrabCount_ = 0; // 抓取确认弹窗里显示的待抓会话数
    std::wstring confirmTitle_, confirmBody_;  // 更新确认弹窗：标题 + 正文（\n 分行）
    std::wstring confirmYes_ = L"确定", confirmNo_ = L"取消"; // 更新确认按钮文字
    std::function<void(bool)> confirmCb_;      // 更新确认回调（yes/no）
    std::wstring updateStatus_;                // 关于页按钮上方的两行状态文本（检查更新结果）
    bool updateStatusOk_ = true;               // 状态行颜色：true 强调色 / false 警示红
    int checkUpdatePhase_ = 0;                 // 0=空闲 1=检查中（按钮显示「检查中…」，防连点）
    int updateProgress_ = -1;                  // 关于页下载进度条：-1 隐藏 / 0~100 百分比
    std::map<std::wstring, ComPtr<ID2D1Bitmap>> avatarBmps_; // 图片路径 → 缩略图（渲染目标重建时要清）
    std::set<std::wstring> avatarBad_;                       // 解码失败的路径，别每帧重试
    std::wstring pickDir_;                                   // 手动选图的起点（探测一次）
    std::wstring hint_;                                      // 状态行临时提示（抓取结果 / 一键抓取进度）
    ULONGLONG hintUntil_ = 0;                                // 提示显示到这个时刻，过了就恢复微信选中提示
    bool hintOk_ = false;                                    // true = 绿色（成功），false = 红色（失败 / 进行中）

    // 「来源」页：识别到的实例 + 当前编辑的来源表（复制自 st.sources，改动后经 changed 落盘）。
    std::vector<SourceInstance> instances_;
    std::vector<SourceEntry> sources_;
    int sourceSel_ = -1;                 // 当前选中的来源行，-1 = 没选
    std::wstring sourceTitleText_;       // 选中行标题输入框的内容（EDIT 子窗口回填用）
    bool sourceTitleLoaded_ = false;     // 是否已把选中行标题回填进输入框（避免 Layout 冲掉正在打的字）
    bool sourceDetectDone_ = false;      // 本次运行里点过「识别微信」没有（决定空列表文案）
    D2D1_RECT_F rSourceCard{}, rSourceDetect{}, rSourceTest{}, rSourceField{}, rSourcePickImage{}, rSourceDelete{};
    std::vector<D2D1_RECT_F> rSourceRow;
    int lastSourceRow_ = -1;             // 上次点的来源行（双击检测）
    ULONGLONG lastSourceClickAt_ = 0;    // 上次点击时刻
    std::wstring sourceProcText_;        // 「额外进程名」输入框内容
    bool sourceProcLoaded_ = false;      // 进程名输入框是否已回填（避免 Layout 冲掉输入）
    int sourceEditWhich_ = 0;            // 来源页 edit_ 当前贴在哪：0=标题框 1=进程名框
    D2D1_RECT_F rSourceProcCard{}, rSourceProcBox{}, rSourceProcAdd{};
    D2D1_RECT_F rSourcePosCard{};         // 「名称位置」卡（已从样式页搬到来源页第一行）
    std::vector<D2D1_RECT_F> rSourcePosChip; // 显示位置四个选项（不再使用）
    D2D1_RECT_F rNamePos[4]{};            // 来源页「名称位置」四个选项（会话前/会话后/标题栏/时间旁）
    D2D1_RECT_F rPollCard{}, rPollField{}, rRenderField{}; // 规则页「消息获取」卡 + 列表获取间隔 + 渲染间隔输入框
    D2D1_RECT_F rRangeCard{};             // 通知页「提醒范围」卡（从规则页搬来的 5 项）
    D2D1_RECT_F rOpenCard{};              // 规则页「点击通知时」卡（第 1 行：跳转会话 / 独立窗口）
    D2D1_RECT_F rOpenSeg[2]{};            // 「点击通知时」的两个选项按钮
    std::vector<std::wstring> chatSeen_;  // 微信会话累积（头像页/名单页共用：滑到哪就记到哪）
    D2D1_RECT_F rSearchBtn{};             // 名单页 / 头像页：搜索按钮
    std::wstring listSearch_;              // 名单页当前搜索词（过滤名单列表）
    std::wstring avatarSearch_;            // 头像页当前搜索词（过滤会话列表）
    bool avatarSearchLoaded_ = false;      // 头像页搜索词是否已回填到输入框
    int avatarRows_ = 8;                   // 头像页列表当前可见行数（加了搜索行后按卡高算）
    D2D1_RECT_F rSourceProcPrev{}, rSourceProcNext{}; // 标签条 ◀▶ 滚动按钮（溢出时才有矩形）
    std::vector<D2D1_RECT_F> rProcChip;  // 已添加进程名标签（右侧 × 删除）
    float procScroll_ = 0;               // 进程名标签条的水平滚动偏移（px）
    float procScrollMax_ = 0;            // 可向右滚动的最大偏移（Layout 算出）
    float procChipRight_ = 0;            // 标签条可视区右界（x 超过它不响应命中）
    // 双击来源行弹出的标题小窗（面板内模态，一键清空确认框同款风格）
    bool sourceModal_ = false;
    D2D1_RECT_F rSourceModal{}, rSourceModalField{}, rSourceModalSep{}, rSourceModalNo{}, rSourceModalOk{};
    // 分隔符输入框：小窗里第二个 EDIT 子窗口（全局值，所有来源共用），延时创建
    HWND sepEdit_ = nullptr;
    WNDPROC sepOldProc_ = nullptr;
    bool sourceSepLoaded_ = false;

    // 关键词输入框用真正的 EDIT 子窗口：中文输入法、粘贴、光标都由系统处理
    HWND edit_ = nullptr;
    HFONT editFont_ = nullptr;
    HBRUSH editBrush_ = nullptr;
    bool editBrushDark_ = false;
    bool editFocused_ = false;
    WNDPROC editOldProc_ = nullptr;

    // 数字框（秒 / 行 / 张）同样是 EDIT 子窗口：自绘做不出光标定位和全选，交还给系统
    HWND numEdit_ = nullptr;
    HFONT numFont_ = nullptr;
    HFONT slideFont_ = nullptr; // 滑块数值编辑用的默认字体（12pt 常规，比 numFont_ 小一号不加大）
    WNDPROC numOldProc_ = nullptr;
    int numField_ = 0; // 这个子窗口当前盖在哪个数字框上

    // 数字输入框：focusField 0 = 无，1 = 秒数，2 = 对话数，3 = 同屏卡片数，4 = 列表获取间隔，
    //             5–10 = 样式页 6 个滑块的数值（按滑块序号排），11 = 实时渲染间隔（毫秒）
    int focusField = 0;
    bool replaceOnType = true;
    bool caretOn = true;
    std::wstring secText, rowsText, cardsText, pollText, renderText;
    int refreshTries_ = 0;            // 点「刷新」后延时重读几次（等 UIA 读完）
    ULONGLONG refreshUntil_ = 0;      // 这段时间内按钮显示「刷新中」
    bool myNamesLoaded_ = false; // 设置页的昵称框是否已回填过（避免 Layout 时把正在打的字冲掉）

    bool Create(int m, HWND own, const AppSettings& settings, SettingsChanged cb, SettingsPreview pv = {},
                SettingsChats onChats = {}, SettingsDeepScan onDeepScan = {});
    // v2.0 顶部 Tab 覆盖的页：样式 / 规则 / 名单 / 头像（进程页和说明页仍是独立入口，不画 Tab）
    bool tabbed() const
    {
        return mode == kSettings || mode == kAdvanced || mode == kMuted || mode == kWatched || mode == kContent ||
               mode == kAvatars || mode == kPrivacy || mode == kSources || mode == kAbout;
    }
    // 内容区：有左侧 rail 的页从 108 起（rail 12..92 + 16 边距），没有 rail 的页仍是 16
    float ContentX() const { return tabbed() ? 108.f : 16.f; }
    float ContentW() const { return float(W) - ContentX() - 16.f; }
    void DrawTabIcon(int kind, float cx, float cy, ID2D1Brush* brush, ID2D1Brush* bg = nullptr);
    void Close();
    void Show();
    void SwitchMode(int m);
    void Paint();
    void Layout();
    void ApplyDwm();
    std::vector<std::wstring>& List(); // 当前页操作的名单：mute 或 watch
    void ReloadChats();
    void ReloadChatsImpl();
    void RefreshChats(); // 「刷新」按钮：先提交行数，再延时重读几轮（UIA 读完有延迟）
    void AddKeyword();
    void DoSearch();              // 搜索按钮：按输入框关键词过滤当前页列表
    void CommitMyNames(); // 设置页：把昵称框里的内容拆成 my_names 并落盘
    void ToggleRow(const std::wstring& name);
    std::wstring PickDir();                          // 手动选图的起点（图片文件夹）
    void PickAvatar(const std::wstring& chat);       // 点会话名：自动从微信抓取（抓不到给提示，不弹选图框）
    void ManualAvatar(const std::wstring& chat);     // 点左侧头像：打开文件夹手动选图绑定
    void BatchGrabAll();                             // 一键抓取：列表里还没绑头像的会话逐个抓
    void ClearAvatars();                             // 一键清空：解除全部绑定 + 删除头像文件夹里的图片
    void SetHint(const std::wstring& text, bool ok, ULONGLONG ms); // 状态行临时提示
    void BindAvatarFile(const std::wstring& chat, const std::wstring& path); // 绑定 + 落盘 + 重画
    ID2D1Bitmap* AvatarBmp(const std::wstring& path); // 列表里的小头像（按路径缓存）
    void CreateEdit();
    void CreateSepEdit();   // 小窗里的分隔符输入框（第三个 EDIT 子窗口）
    void SyncSepEdit();     // 把分隔符框贴到小窗右侧的矩形上（关窗即收起）
    void SyncEdit();
    bool EditIsEmpty(); // 输入框是不是空的（空的时候自绘灰色提示）
    // 「来源」页
    void CommitSourceTitle();          // 把标题输入框内容写回选中行
    void CommitSourceSep();            // 把分隔符输入框内容写回全局设置
    void PickImageFor(int sel);        // 给第 sel 个来源弹文件框选图片（行头像点击/选图共用）
    void DeleteSourceAt(int idx);      // 删除第 idx 个来源（行 × / 原删除按钮共用）
    void CommitSourceProc();           // 进程名输入框失焦时缓存内容
    void AddSourceProc();              // 「添加」：把进程名加进 wechatProcs
    void DetectSources();              // 点「识别」：枚举微信实例，补进来源表
    void SaveSourcesToConfig();        // sources_ → st.sources → changed 落盘
    void CreateNumEdit();
    void SyncNumEdit();
    void OpenNumField(int field);
    static LRESULT CALLBACK EditProc(HWND, UINT, WPARAM, LPARAM);
    void Refresh()
    {
        dark = st.theme == 1 ? false : (st.theme == 2 ? true : SystemUsesDark());
        ApplyDwm();
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void Text(const std::wstring& s, float x, float y, float w, float h, IDWriteTextFormat* fmt, ID2D1Brush* brush,
              DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING);
    void TextClipped(const std::wstring& s, float x, float y, float w, float h, IDWriteTextFormat* fmt, ID2D1Brush* brush);
    ID2D1Bitmap* LoadIcon();
    void DrawIcon(float x, float y, float size, const Palette& p);
    void DrawRadio(float x, float y, const std::wstring& label, bool on, bool hovered, const Palette& p);
    void DrawToggle(float x, float y, bool on, const Palette& p, ID2D1Brush* trackOff);
    void DrawCheck(float x, float y, bool on, const Palette& p);
    void DrawInput(const D2D1_RECT_F& r, int field, const std::wstring& text, const Palette& p,
                   const wchar_t* unit = nullptr, bool disabled = false);
    void DrawHelp(const Palette& p);
    void SetHelp(int hit); // 显示/收起说明浮层（同时临时收起 EDIT 子窗口）
    std::wstring* ActiveText();
    void CommitField();
    void DragScrollTo(float thumbTop); // 滚动条拖动：把滑块顶放到指定 y，反推 muteScroll

    // 每日统计：日历浮层日期格 → 日期字符串；空表示非本月有效日
    std::wstring CalCellDate(int idx) const;
    std::wstring CalCellDateAny(int idx, bool& inMonth) const; // 含上下月补位日期；inMonth=是否本月
    void CalOpenForMode(int mode, bool fromHover = false); // 打开日历浮层（mode 4周/5月/6自定义），fromHover=悬停弹出需自动关
    void CalApply();                 // 把浮层所选区间写回 dailyFrom_/dailyTo_
    void SetDailyRange(int r);       // 范围按钮 0..6 的统一处理（含重置数据区间）

    void OnPaint();
    void OnMouseMove(int px, int py);
    void OnDown(int px, int py);
    void OnUp(int px, int py);
    void OnKey(WPARAM key);
    void OnChar(wchar_t ch);
    int HitTest(float x, float y) const;
    int HitTestHelp(float x, float y) const;      // 悬停判定：整行都算，用于出说明
    D2D1_RECT_F RectOfHit(int hit) const;         // 这一项的矩形，用来决定浮层放哪

    static LRESULT CALLBACK Proc(HWND, UINT, WPARAM, LPARAM);
};

std::unique_ptr<Panel> g_settings, g_about, g_procs, g_principle, g_donate, g_donateRank, g_dashboard, g_dailyStats;
UpdateCheck g_updateCheck;
DashboardProvider g_dashboardProvider;
DashboardAction g_dashboardAction;


// 每页的尺寸（DIP）
void PanelSize(int m, int& w, int& h)
{
    // v2.1：Tab 从顶部横排改成左侧竖排（rail 80 宽 + 12 右边距），内容区整体右移。
    // 2026-12-11：所有设置页统一加宽到 480（原 400），内容卡宽 356（原 276），
    // 样式页四组控件改「标签在左、按钮在右」横排，宽出来的一半给按钮区。
    const bool tabbed =
        m == kSettings || m == kAdvanced || m == kMuted || m == kWatched || m == kContent || m == kAvatars ||
        m == kPrivacy || m == kSources || m == kAbout;
    // 「实现原理」纯阅读页与打赏页原本就 480；其余设置页统一加到 480。
    w = (tabbed || m == kAbout || m == kPrinciple || m == kDonate || m == kDonateRank || m == kDashboard || m == kDailyStats) ? 480 : 310;
    // 「关注的会话」页比「不显示的会话」页高 56：多一张「只显示关注的会话」开关卡
    // 设置页第 3 栏是「消息显示时间 / 同屏张数 / 卡片位置」（128 + 12）；对应从更多设置选项页移除
    // 「悬停时不消失通知」从设置页挪到更多设置选项页：设置页 -36（640→604），更多页 +32（482→514）
    // 「更多设置选项」页顶部加「通知显示内容」卡（64+18 标题 + 112 卡 + 12）：514→632，卡1 少一行（-32）
    // 各卡上下内边距统一 18px：大卡内容下移 2 且底扩 8、昵称卡高 +8、名单卡背景上下扩 11
    switch (m) {
    // v2.1：四个 Tab 页统一 580 高——切换 Tab 时窗口原地不动，不再上下跳
    // v3.0：样式页第 1 张大卡重排成 10 行（通知模式/主题模式各拆成「标题 + 按钮」两行）。
    // v3.1：样式页压回 580 与其他页一致：组间距 8→6、卡内顶留白 10→8、滑块行距 34→33、
    //       外观卡留白 9→8。
    case kSettings: h = 580; break;  // 大卡（10 行）+ 卡片外观（已在 580 内排下）
    case kAdvanced: h = 580; break;  // 提醒范围 10 项（行距 40 撑满）+ 开机自启动
    case kMuted: h = 580; break;     // 与「超关注的会话」同页：分段 + 关键词 + 开关 + 名单
    case kContent: h = 580; break;   // 「会话中的内容」：分段 + 关键词 + 名单 + 免打扰会话也提醒
    case kWatched: h = 580; break;
    case kProcs: h = 430; break;     // 独立入口，无 Tab
    case kPrinciple: h = 368; break;
    case kAvatars: h = 580; break;   // 说明卡 + 会话列表 + 灰字 + 三个按钮
    case kPrivacy: h = 580; break;   // 通知显示内容（3 个开关）
    case kSources: h = 580; break;   // 识别按钮 + 实例列表 + 标题/选图/删除
    case kDonate: h = 392; break;    // 说明页同款版式：卡片 + 文案 + 分隔线 + 二维码
    case kDonateRank: h = 400; break; // 打赏榜：两行圆形头像 + 皇冠 + 底部致谢
    case kAbout: h = 580; break;     // 关于：Tab 页统一高度，含实现原理说明 + 版本链接 + 三按钮
    case kDashboard: h = 378; break; // 仪表盘：状态卡（约 156）+ 控制卡片（通知分段 + 两按钮，标题已删）
    case kDailyStats: h = 452; break; // 每日统计：视图切换 + 数据/范围切换 + 图表区
    default: h = 288; break;
    }
}

void TitleOf(int m, const wchar_t*& title)
{
    switch (m) {
    case kSettings: title = L"设置"; break;
    case kAdvanced: title = L"规则"; break;
    case kMuted: title = L"名单"; break;   // 名单页用页内分段切「不显示 / 超关注 / 会话中的内容」，标题不再跟着变
    case kContent: title = L"名单"; break;
    case kWatched: title = L"名单"; break;
    case kProcs: title = L"添加微信进程"; break;
    case kPrinciple: title = L"实现原理"; break;
    case kAvatars: title = L"头像"; break;
    case kPrivacy: title = L"通知"; break;
    case kSources: title = L"来源"; break;
    case kDonate: title = L"打赏"; break;
    case kDonateRank: title = L"打赏榜"; break;
    case kDashboard: title = L"微信消息通知"; break;
    case kDailyStats: title = L"消息统计"; break;
    default: title = L"关于"; break;
    }
}

bool Panel::Create(int m, HWND own, const AppSettings& settings, SettingsChanged cb, SettingsPreview pv, SettingsChats onChats,
                   SettingsDeepScan onDeepScan)
{
    mode = m;
    owner = own;
    st = settings;
    changed = std::move(cb);
    preview = std::move(pv);
    chats = std::move(onChats);
    deepScan = std::move(onDeepScan);
    secText = std::to_wstring(st.seconds);
    rowsText = std::to_wstring(st.rows);
    cardsText = std::to_wstring(st.maxCards);
    pollText = std::to_wstring(st.pollSeconds);
    renderText = std::to_wstring(st.renderIntervalMs);
    for (int i = 0; i < kSlideCount; ++i)
        slideText[i] = std::to_wstring(SlideValue(st, i));
    if (m == kSources) {
        sources_ = st.sources;
        sourceSel_ = sources_.empty() ? -1 : 0;
        sourceTitleLoaded_ = false;
    }
    if (m == kMuted || m == kProcs || m == kAvatars)
        ReloadChats();

    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.GetAddressOf());
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dwrite.GetAddressOf()));
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.GetAddressOf()));
    if (!d2d || !dwrite)
        return false;

    auto fmt = [&](ComPtr<IDWriteTextFormat>& out, float size, DWRITE_FONT_WEIGHT weight) {
        dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size,
                                 L"zh-CN", out.GetAddressOf());
        if (out) {
            out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    };
    fmt(fTitle, 18, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    fmt(fBody, 14, DWRITE_FONT_WEIGHT_NORMAL);
    fmt(fSmall, 12, DWRITE_FONT_WEIGHT_NORMAL);
    fmt(fNum, 15, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    fmt(fStatNum, 26, DWRITE_FONT_WEIGHT_SEMI_BOLD); // 仪表盘统计大数字（只此一处用，不改 fNum 以免影响其它页）
    fmt(fRadio, 13, DWRITE_FONT_WEIGHT_NORMAL);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = Proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = (HICON)LoadImageW(wc.hInstance, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR);
    wc.hIconSm = (HICON)LoadImageW(wc.hInstance, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR);
    wc.lpszClassName = kPanelClass;
    RegisterClassExW(&wc);

    const UINT dpi = GetDpiForWindow(own ? own : GetDesktopWindow());
    s = (dpi ? dpi : 96) / 96.0f;
    PanelSize(m, W, H);
    Layout();

    const POINT pt = [&] {
        POINT p{};
        GetCursorPos(&p);
        return p;
    }();
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    const int w = int(W * s), h = int(H * s);
    const int x = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - w) / 2;
    const int y = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - h) / 2;

    const wchar_t* title = nullptr;
    TitleOf(m, title);
    // v2.6：面板打开时任务栏显示窗口按钮，方便切回（原来是 TOOLWINDOW，任务栏/Alt-Tab 都不显示，
    // 面板被盖住后容易找不到）。主程序 engine 在屏幕外且是 TOOLWINDOW，不会重复占任务栏。
    hwnd = CreateWindowExW(WS_EX_APPWINDOW, kPanelClass, title, WS_POPUP, x, y, w, h, nullptr, nullptr,
                           wc.hInstance, this);
    if (!hwnd)
        return false;

    dark = st.theme == 1 ? false : (st.theme == 2 ? true : SystemUsesDark());
    if (m == kAvatars) {
        SetTimer(hwnd, 2, 1500, nullptr); // 微信列表会变，定期对齐（Create 不走 SwitchMode）
        DragAcceptFiles(hwnd, TRUE);      // 支持把图片直接拖到会话行上绑定
    }
    if (m == kSettings || m == kAdvanced || m == kMuted || m == kWatched || m == kProcs || m == kSources) {
        CreateEdit();
        CreateNumEdit();
        myNamesLoaded_ = false;
        Layout();
        SyncEdit();
    }
    ApplyDwm();
    Show();
    Log(L"panel: 打开%s", title);
    // 看门狗：UI 线程 >2.5s 无响应时把当前函数标记写日志（卡死诊断用，常驻开销可忽略）
    HWND wh = hwnd;
    std::thread([wh] {
        while (IsWindow(wh)) {
            Sleep(600);
            DWORD_PTR r = 0;
            if (!SendMessageTimeoutW(wh, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 2500, &r))
                Log(L"watchdog: UI 线程无响应 >2.5s，标记=%s", g_uiMarker.load());
        }
    }).detach();
    return true;
}

void Panel::ApplyDwm()
{
    const DWORD corner = 2; // DWMWCP_ROUND
    DwmSetWindowAttribute(hwnd, kDwmCorner, &corner, sizeof(corner));
    BOOL darkMode = dark ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, kDwmDark, &darkMode, sizeof(darkMode));
    // 去掉 DWM 自带的边框线，避免和自绘的卡片背景打架
    const DWORD border = 0xFFFFFFFE; // DWMWA_COLOR_NONE
    DwmSetWindowAttribute(hwnd, 34, &border, sizeof(border));
}

void Panel::Show()
{
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
    SetFocus(hwnd);
    InvalidateRect(hwnd, nullptr, FALSE);
}

void Panel::Close()
{
    // 更新确认弹窗还开着就关面板：当作「取消」，把主程序的 job 还回去，别泄漏。
    if (confirmWhat_ == 3 && confirmCb_) {
        auto cb = std::move(confirmCb_);
        confirmCb_ = nullptr;
        confirmWhat_ = 0;
        cb(false);
    }
    if (hwnd)
        DestroyWindow(hwnd);
}

// 设置 ⇄ 更多设置选项 ⇄ 不显示的会话：同一个窗口原地换页，避免两个面板叠在一起。
void Panel::SwitchMode(int m)
{
    if (!hwnd || mode == m)
        return;
    UiMarker mk(L"SwitchMode");
    const ULONGLONG t0 = GetTickCount64();
    // 昵称框正在填时换页：先落盘，别把输入丢了（昵称卡已搬到通知页）
    if (mode == kPrivacy && edit_)
        CommitMyNames();
    // 来源页标题框正在填时换页：先提交到 sources_，再整体落盘
    if (mode == kSources) {
        CommitSourceTitle();
        sourceModal_ = false;
        st.sources = sources_;
        if (changed)
            changed(st);
    }
    mode = m;
    confirmWhat_ = 0; // 换页时清掉确认弹窗状态，免得模态残留导致点什么都没反应
    PanelSize(m, W, H);
    focusField = 0;
    hover = pressed = kNone;
    helpHit = helpHover = kNone;
    muteScroll = 0;
    KillTimer(hwnd, 1);
    KillTimer(hwnd, 2);
    KillTimer(hwnd, 3);
    KillTimer(hwnd, kHelpTimer);
    if (m == kMuted || m == kWatched) {
        ReloadChats();
        CreateEdit();
        CreateNumEdit();
        if (edit_)
            SetWindowTextW(edit_, L""); // 关键词框进页面默认是空的，不带上次残留
        SetTimer(hwnd, 2, 1200, nullptr); // 会话列表会变（新消息/换会话），定期刷一次
    } else if (m == kContent) {
        // 会话中的内容页：只手填关键词，不读微信会话；没有行数框和定时刷新
        ReloadChats();
        CreateEdit();
        if (edit_)
            SetWindowTextW(edit_, L"");
    } else if (m == kProcs) {
        // 进程名单页：只手填，不读微信会话；不需要行数框和定时刷新
        CreateEdit();
        if (edit_)
            SetWindowTextW(edit_, L"");
    } else if (m == kAvatars) {
        // 会话头像页：读会话列表（新消息会带来新会话）；输入框在这里当搜索框用
        ReloadChats();
        SetTimer(hwnd, 2, 1500, nullptr);
        CreateEdit();
        avatarSearchLoaded_ = false; // 进页回填上次的搜索词
    } else if (m == kPrivacy) {
        // 我的昵称卡在通知页：进页建输入框并回填 my_names
        CreateEdit();
        CreateNumEdit();
        myNamesLoaded_ = false;
    } else if (m == kSources) {
        // 来源页：复制一份来源表来编辑，识别结果先清空（点「识别」才填）。
        sources_ = st.sources;
        instances_.clear();
        sourceSel_ = sources_.empty() ? -1 : 0;
        sourceTitleLoaded_ = false;
        CreateEdit();
        if (edit_)
            SetWindowTextW(edit_, L"");
    } else if (edit_) {
        ShowWindow(edit_, SW_HIDE);
    }
    Layout();
    SyncEdit();

    RECT r{};
    GetWindowRect(hwnd, &r);
    const int w = int(W * s), h = int(H * s);
    const int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
    const wchar_t* title = nullptr;
    TitleOf(m, title);
    SetWindowTextW(hwnd, title);
    const int nx = cx - w / 2, ny = cy - h / 2;
    SetWindowPos(hwnd, nullptr, nx, ny, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
    RECT after{};
    GetWindowRect(hwnd, &after);
    Log(L"panel: 换页 %s 旧(%ld,%ld)-(%ld,%ld) 目标(%d,%d) 实际(%ld,%ld)", title, r.left, r.top, r.right, r.bottom, nx, ny,
        after.left, after.top);
    rt.Reset(); // 尺寸变了，渲染目标要重建
    icon.Reset();
    iconTried = false;
    InvalidateRect(hwnd, nullptr, FALSE);
    const ULONGLONG dt = GetTickCount64() - t0;
    if (dt > 100)
        Log(L"watchdog: SwitchMode 耗时 %llu ms（目标页 %s）", dt, title);
}

void Panel::Layout()
{
    const float pad = 16, cardX = ContentX(), cardW = ContentW();
    const float innerX = cardX + 16;
    rClose = D2D1::RectF(W - pad - 28, pad - 4, W - pad, pad + 24);
    rBack = D2D1::RectF(pad - 6, pad - 2, pad + 22, pad + 22);
    rWatchOnly = rWatchCard = D2D1::RectF(-1, -1, -1, -1); // 只在一页存在，其余页留空矩形
    rAvatarNote = rAvatarOpen = rAvatarAll = rAvatarClear = D2D1::RectF(-1, -1, -1, -1); // 「会话头像」页专用
    rSearchBtn = D2D1::RectF(0, 0, 0, 0); // 搜索按钮：只在名单页 / 头像页存在
    for (auto& r : rNamePos)
        r = D2D1::RectF(0, 0, 0, 0); // 「名称位置」四段：只在样式页存在
    for (auto& r : rTab)
        r = D2D1::RectF(-1, -1, -1, -1);
    for (auto& r : rListSeg)
        r = D2D1::RectF(-1, -1, -1, -1);
    rLookCard = D2D1::RectF(-1, -1, -1, -1);
    for (auto& r : rSlideRow)
        r = D2D1::RectF(-1, -1, -1, -1);
    for (auto& r : rSlideTrack)
        r = D2D1::RectF(-1, -1, -1, -1);

    // v2.2 左侧竖排 Tab：x 12..92，白底 rail 顶端与右侧卡片顶端（y=68）对齐
    // 每格 52 高、间隔 6（四个页统一高度，rail 不动）
    // 白底 rail 外框与每格（胶囊）四周统一留 8：胶囊 72 宽，rail 88 宽
    constexpr float kRailX = 16, kRailW = 72, kRailTop = 76, kItemH = 52, kItemGap = 6;
    if (tabbed()) {
        for (int i = 0; i < kTabCount; ++i) {
            const float y = kRailTop + i * (kItemH + kItemGap);
            rTab[i] = D2D1::RectF(kRailX, y, kRailX + kRailW, y + kItemH);
        }
    }

    // 「实现原理」没有任何控件，不跑下面的布局，否则会残留别的页的命中区域。
    if (mode == kPrinciple)
        return;

    if (mode == kAbout) {
        // 项目主页链接：版本/作者行下方，与正文左对齐，点击用浏览器打开。
        rGitHubLink = D2D1::RectF(cardX + 14, 398, cardX + 14 + 300, 416);
        // 底部三按钮同一行（打开日志目录 / 检查更新 / 打赏榜），卡片内左右各留 12，间距 10。
        const float by = float(H - 58), bw = (cardW - 44) / 3;
        rOpenLog = D2D1::RectF(cardX + 12, by, cardX + 12 + bw, by + 36);
        rCheckUpdate = D2D1::RectF(cardX + 22 + bw, by, cardX + 22 + 2 * bw, by + 36);
        rDonateRank = D2D1::RectF(cardX + 32 + 2 * bw, by, cardX + 32 + 3 * bw, by + 36);
        return;
    }

    if (mode == kDonateRank) {
        // 底部致谢文字命中区（无按钮外观，稍放宽便于点击）
        rDonateLink = D2D1::RectF(cardX, float(H) - 50, cardX + cardW, float(H) - 22);
        return;
    }

    if (mode == kDonate) // 纯展示页：头版 + 文案 + 二维码，没有任何控件
        return;

    if (mode == kDailyStats) {
        // 顶部一行：3 个视图按钮（柱状 / 趋势 / 热力）——参考图分段风格：整块灰底 + 选中白格
        const float top = 68, vh = 38;
        const float vw = cardW / 3;
        for (int i = 0; i < 3; ++i)
            rDailyView[i] = D2D1::RectF(cardX + i * vw, top, cardX + (i + 1) * vw, top + vh);
        // 第二行：柱状/趋势 → 5 个时间范围按钮；热力 → 4 个按钮（收到/通知 分段 + ‹ › 切月）
        // 内部编码 dailyRange_ 仍是 0实时 1近7天 2近30天 3日 4周 5月 6自定义，按钮只映射其中 5 个
        const float row2 = top + vh + 10, rh = 32;
        const float rgap = 4;
        const float rw = (cardW - rgap * 4) / 5;
        for (int i = 0; i < 5; ++i)
            rDailyRange[i] = D2D1::RectF(cardX + i * (rw + rgap), row2, cardX + i * (rw + rgap) + rw, row2 + rh);
        // 热力图第二行：左半为 收到/通知 分段（参考图风格），右半为 < / 月 / >
        {
            const float segW = cardW * 0.50f, segGap = 0; // 分段两格紧挨，共用灰底
            const float sw = (segW - segGap) / 2;
            rHeatSeg[0] = D2D1::RectF(cardX, row2, cardX + sw, row2 + rh);
            rHeatSeg[1] = D2D1::RectF(cardX + sw + segGap, row2, cardX + segW, row2 + rh);
            // 右侧三个按钮：<  /  月（回到当前月）  /  >
            const float arrowW = 28, monW = 92, navGap = 6; // 「月」按钮直接显示当前年月
            const float totalNav = arrowW * 2 + monW + navGap * 2;
            const float nx = cardX + cardW - totalNav;
            rHeatPrev     = D2D1::RectF(nx, row2, nx + arrowW, row2 + rh);
            rHeatThisMon  = D2D1::RectF(nx + arrowW + navGap, row2, nx + arrowW + navGap + monW, row2 + rh);
            rHeatNext     = D2D1::RectF(nx + arrowW + navGap + monW + navGap, row2, nx + totalNav, row2 + rh);
        }
        // 热力图月份选择浮层：贴在第二行下方的一张小卡（3 列 × 4 行月宫格 + 年份翻页）
        {
            const float CW = 232, CH = 232;
            const float monCenter = (rHeatThisMon.left + rHeatThisMon.right) / 2;
            const float L = std::max<float>(cardX, std::min<float>(monCenter - CW / 2, cardX + cardW - CW));
            const float T = rHeatThisMon.bottom + 4;
            rHeatMonCard = D2D1::RectF(L, T, L + CW, T + CH);
            const float hy = T + 6, hhh = 26;
            rHeatMonPrevYear = D2D1::RectF(L + 10, hy, L + 40, hy + hhh);
            rHeatMonNextYear = D2D1::RectF(L + CW - 40, hy, L + CW - 10, hy + hhh);
            const float gLeft = L + 16, gWidth = CW - 32;
            const float gTop = T + 46, cw = gWidth / 3, ch = 44;
            for (int i = 0; i < 12; ++i) {
                const int col = i % 3, row = i / 3;
                rHeatMonCell[i] = D2D1::RectF(gLeft + col * cw + 2, gTop + row * ch + 2,
                                              gLeft + (col + 1) * cw - 2, gTop + (row + 1) * ch - 2);
            }
        }
        // 图表区（一张大卡）
        rDailyChart = D2D1::RectF(cardX, row2 + rh + 10, cardX + cardW, float(H - 16));
        // 日历浮层：紧贴时间按钮下方的一张小卡（参考图样式）
        {
            const float L = cardX, T = rDailyRange[0].bottom + 4;
            const float CW = cardW;
            const bool monthGrid = calMode_ == 5;
            // 周日历下边框与月日历一致（286）；自定义需容纳底部取消/确定保持 300
            const float CH = (monthGrid || calMode_ == 4) ? 286.0f : 300.0f;
            rCalCard = D2D1::RectF(L, T, L + CW, T + CH);
            // 标题行：« 上一年  ‹ 上月   年 月   » 下一年  › 下月
            const float hy = T + 6, hh = 26;
            rCalPrevYear = D2D1::RectF(L + 8,  hy, L + 34, hy + hh);
            rCalPrev     = D2D1::RectF(L + 42, hy, L + 64, hy + hh);
            rCalNext     = D2D1::RectF(L + CW - 64, hy, L + CW - 42, hy + hh);
            rCalNextYear = D2D1::RectF(L + CW - 34, hy, L + CW - 8,  hy + hh);
            const float gLeft = L + 12, gWidth = CW - 24;
            if (monthGrid) {
                // 月份宫格 3 列 × 4 行
                const float gTop = T + 52, cw = gWidth / 3, ch = 48;
                for (int i = 0; i < 12; ++i) {
                    const int col = i % 3, row = i / 3;
                    rCalMonCell[i] = D2D1::RectF(gLeft + col * cw + 2, gTop + row * ch + 3,
                                                gLeft + (col + 1) * cw - 2, gTop + (row + 1) * ch - 3);
                }
            } else {
                // 日历格子：7 列 × 6 行，星期行在格子上方
                const float gTop = T + 52;
                const float cw = gWidth / 7, ch = 36;
                for (int i = 0; i < 42; ++i) {
                    const int col = i % 7, row = i / 7;
                    rCalDay[i] = D2D1::RectF(gLeft + col * cw + 2, gTop + row * ch + 2,
                                             gLeft + (col + 1) * cw - 2, gTop + (row + 1) * ch - 2);
                }
            }
            // 自定义底部：取消 / 确定（日/周/月点选即生效，无按钮）
            const float by = rCalCard.bottom - 40;
            rCalCancel = D2D1::RectF(L + CW / 2 - 84, by, L + CW / 2 - 6, by + 30);
            rCalOk     = D2D1::RectF(L + CW / 2 + 6,  by, L + CW / 2 + 84, by + 30);
        }
        return;
    }

    if (mode == kDashboard) {
        // 状态卡（上）+ 控制中心（下：通知分段 + 启动微信/打开设置 一行两格）
        const float top = 68;
        rDashStatus = D2D1::RectF(cardX, top, cardX + cardW, top + 156);
        // 状态卡右上角「消息统计」按钮（与「运行中」同一行，放最右边）
        rDashStats = D2D1::RectF(rDashStatus.right - 16 - 92, rDashStatus.top + 14,
                                 rDashStatus.right - 16, rDashStatus.top + 14 + 32);
        const float ctlTop = rDashStatus.bottom + 12;
        // 标题已删：卡片高度收紧到贴合两行按钮（上16 + 42 + 10 + 42 + 下16）
        rDashCtrl = D2D1::RectF(cardX, ctlTop, cardX + cardW, ctlTop + 126);
        // 第一行：启动通知 / 停止通知 分段（同「平铺展开 / 堆叠翻页」样式）
        const float bx = rDashCtrl.left + 16, bw = (cardW - 32 - 8) / 2, bh = 42;
        float by = rDashCtrl.top + 16; // 「控制中心」标题已删，按钮上移填补原标题空间
        rDashStart = D2D1::RectF(bx, by, bx + bw, by + bh);
        rDashStop = D2D1::RectF(bx + bw + 8, by, bx + bw + 8 + bw, by + bh);
        // 第二行：启动微信 | 打开设置
        by += bh + 10;
        rDashLaunch = D2D1::RectF(bx, by, bx + bw, by + bh);
        rDashSettings = D2D1::RectF(bx + bw + 8, by, bx + bw + 8 + bw, by + bh);
        return;
    }

    if (mode == kMuted || mode == kWatched || mode == kContent) {
        // v2.3：顶部两段互换（左 = 超关注，进来默认停这里）；
        // 「只弹超关注名单」卡只在超关注页出现，不显示页列表顶上来、多放一行
        // v2.8：分段与关键词卡都改成 40 高，和底部「获取数量」卡一致（原来 28 / 48）
        // v3.0：分段扩成 3 格（+「会话中的内容」）；关键词卡删掉左侧黑字标签，输入框拉长
        const float segTop = 68, segH = 40; // 与左侧 rail 顶端同一条线（v2.2）
        const float segW = (cardW - 8) / 3;
        for (int i = 0; i < 3; ++i)
            rListSeg[i] = D2D1::RectF(cardX + i * (segW + 4), segTop, cardX + i * (segW + 4) + segW, segTop + segH);

        // 卡 1：输入框（EDIT 子窗口放在 rKwBox 里）+「搜索」「添加」两个按钮；卡 2：名单，一屏 kMuteVisible 行
        const float top = segTop + segH + 8; // 与其他卡片一致，间隔 8
        const float kwH = 40;
        rKwCard = D2D1::RectF(cardX, top, cardX + cardW, top + kwH);
        // 输入框拉长：左边直接贴卡边（原「关键词」黑字标签已删），右边依次是「搜索」「添加」（各 42 宽，间隔 4）
        rKwBox = D2D1::RectF(cardX + 16, top + 6, cardX + cardW - 16 - 42 - 42 - 4 - 6, top + kwH - 6);
        rSearchBtn = D2D1::RectF(cardX + cardW - 16 - 42 - 42 - 4, top + 6, cardX + cardW - 16 - 42 - 4, top + kwH - 6);
        rKwBtn = D2D1::RectF(cardX + cardW - 16 - 42, top + 6, cardX + cardW - 16, top + kwH - 6);

        // v2.4 底部两张 40 高的卡：名额开关（超关注/不显示页）贴「获取数量」上方，间隔 8
        const float countTop = float(H - 60);
        const float togH = 40, togTop = countTop - 8 - togH;
        if (mode == kWatched || mode == kMuted) {
            rWatchCard = D2D1::RectF(cardX, togTop, cardX + cardW, togTop + togH);
            // 开关在卡内垂直居中：卡中心 togTop + 20（和「获取数量」卡同高 40）
            rWatchOnly = D2D1::RectF(cardX + cardW - 16 - kTogW, togTop + 20 - kTogH / 2, cardX + cardW - 16,
                                     togTop + 20 + kTogH / 2);
        } else if (mode == kContent) {
            // 「免打扰会话也提醒」卡直接占「获取数量」的位置（内容页不读微信会话，没有数量/刷新）
            rWatchCard = D2D1::RectF(cardX, countTop, cardX + cardW, countTop + togH);
            rWatchOnly = D2D1::RectF(cardX + cardW - 16 - kTogW, countTop + 20 - kTogH / 2, cardX + cardW - 16,
                                     countTop + 20 + kTogH / 2);
        } else {
            rWatchOnly = rWatchCard = D2D1::RectF(-1, -1, -1, -1);
        }
        // 列表卡两头都撑满：顶到关键词卡下 8，底到下面那张卡上 8
        // （不显示页 / 内容页底部都只有一张卡：触发关键词时提醒 / 免打扰会话也提醒）
        const float listTop = rKwCard.bottom + 8;
        const float listBottom = mode == kWatched || mode == kMuted ? togTop - 8 : countTop - 8;
        const int shown = std::clamp(int(rows_.size()) - muteScroll, 0, MuteRowsOf(mode));
        rMuteCard = D2D1::RectF(cardX, listTop, cardX + cardW, listBottom);
        rMuteRow.clear();
        for (int i = 0; i < shown; ++i)
            rMuteRow.push_back(
                D2D1::RectF(cardX + 6, listTop + 6 + i * kMuteRowH, cardX + cardW - 6, listTop + 6 + (i + 1) * kMuteRowH));

        // 卡 3：获取对话数（输入多少就取多少，1–50）——「会话中的内容」页不读会话，没有这张卡
        const float cardTop = float(H - 60);
        rCountCard = D2D1::RectF(cardX, cardTop, cardX + cardW, cardTop + 40);
        rCountField = D2D1::RectF(cardX + 16 + 58, cardTop + 6, cardX + 16 + 58 + 48, cardTop + 34);
        rCountRefresh = D2D1::RectF(cardX + cardW - 16 - 46, cardTop + 6, cardX + cardW - 16, cardTop + 34);
        if (mode == kContent)
            rCountCard = rCountField = rCountRefresh = D2D1::RectF(0, 0, 0, 0);
        SyncEdit();
        return;
    }

    if (mode == kProcs) {
        // 卡 1：输入进程名（EDIT 子窗口放在 rKwBox 里）+ 添加按钮；卡 2：已添加的进程名列表。
        // 没有「获取数量 / 刷新」卡，也不需要「只显示关注」开关。
        const float top = 64;
        rKwCard = D2D1::RectF(cardX, top, cardX + cardW, top + 48);
        rKwBox = D2D1::RectF(cardX + 16 + 48, top + 10, cardX + cardW - 16 - 50, top + 38);
        rKwBtn = D2D1::RectF(cardX + cardW - 16 - 42, top + 10, cardX + cardW - 16, top + 38);

        const float listTop = top + 56;
        const int shown = std::clamp(int(rows_.size()) - muteScroll, 0, kMuteVisible);
        const float cardH = shown > 0 ? 12 + shown * kMuteRowH : 64;
        rMuteCard = D2D1::RectF(cardX, listTop, cardX + cardW, listTop + cardH);
        rMuteRow.clear();
        for (int i = 0; i < shown; ++i)
            rMuteRow.push_back(
                D2D1::RectF(cardX + 6, listTop + 6 + i * kMuteRowH, cardX + cardW - 6, listTop + 6 + (i + 1) * kMuteRowH));

        // 这些矩形在进程页不存在，清成空，避免残留命中
        rCountCard = rCountField = rCountRefresh = rWatchOnly = rWatchCard = D2D1::RectF(0, 0, 0, 0);
        SyncEdit();
        return;
    }

    if (mode == kAvatars) {
        // v2.7：页标题就是「头像」，顶部那行灰字挪到列表下方；
        // 卡 1：说明；卡 2：关键词搜索（输入框 + 搜索按钮，搜索时按名称过滤下方会话列表）；
        // 列表：撑到灰字上方 8；底部：头像文件夹 + 一键抓取 + 一键清空
        const float top = 68;
        // 说明卡 122 高：4 行说明（+8/+26/+44/+62）+ 状态提示两行（+84/+102）
        rAvatarNote = D2D1::RectF(cardX, top, cardX + cardW, top + 122);
        // 搜索行放在说明卡下面（页面第 2 行）
        const float searchTop = rAvatarNote.bottom + 8;
        const float searchH = 40;
        rKwCard = D2D1::RectF(cardX, searchTop, cardX + cardW, searchTop + searchH);
        rKwBox = D2D1::RectF(cardX + 16 + 52, searchTop + 6, cardX + cardW - 16 - 42 - 4 - 6, searchTop + searchH - 6);
        rSearchBtn = D2D1::RectF(cardX + cardW - 16 - 42, searchTop + 6, cardX + cardW - 16, searchTop + searchH - 6);
        rKwBtn = D2D1::RectF(0, 0, 0, 0); // 头像页没有「添加」按钮
        const float listTop = rKwCard.bottom + 8;
        const float hintY = float(H - 82); // 灰字提示在按钮上方
        // 可见行数按列表卡实际高度算（多了搜索行后空间变窄，固定 8 行会压到下面的灰字）
        avatarRows_ = std::clamp(int((hintY - 8 - listTop - 12) / kMuteRowH), 1, kMuteVisible);
        const int shown = std::clamp(int(rows_.size()) - muteScroll, 0, avatarRows_);
        rMuteCard = D2D1::RectF(cardX, listTop, cardX + cardW, hintY - 8);
        rMuteRow.clear();
        for (int i = 0; i < shown; ++i)
            rMuteRow.push_back(
                D2D1::RectF(cardX + 6, listTop + 6 + i * kMuteRowH, cardX + cardW - 6, listTop + 6 + (i + 1) * kMuteRowH));
        const float btnTop = float(H - 60);
        // 三个等宽按钮：头像文件夹 / 一键抓取 / 一键清空；左右两端与列表卡边缘对齐，间隔 12
        const float btnW = (cardW - 12 - 12) / 3;
        rAvatarOpen = D2D1::RectF(cardX, btnTop + 6, cardX + btnW, btnTop + 40);
        rAvatarAll = D2D1::RectF(rAvatarOpen.right + 12, btnTop + 6, rAvatarOpen.right + 12 + btnW, btnTop + 40);
        rAvatarClear = D2D1::RectF(rAvatarAll.right + 12, btnTop + 6, cardX + cardW, btnTop + 40);
        // 清空/抓取确认弹窗的矩形在 OnPaint 画的时候按类型现算（高度 148/168），这里不用管
        // 这些控件在这一页不存在，清空避免上一页的命中残留（搜索框/搜索按钮保留）
        rKwBtn = rCountCard = rCountField = rCountRefresh = rWatchOnly = rWatchCard = D2D1::RectF(0, 0, 0, 0);
        SyncEdit();
        return;
    }

    if (mode == kPrivacy) {
        // v2.7：通知显示内容（显示通知内容 / 头像 / 消息）从样式页搬来；灰字分区标签按用户要求去掉，
        // 就一张卡，行距 40、卡高 138（三行上下各留 9）
        // v2.0.2：我的昵称卡从样式页搬来放最上面；通知显示内容卡跟在下面
        const float topP = 68;
        rMyNamesCard = D2D1::RectF(cardX, topP, cardX + cardW, topP + 105);
        rMyNamesBox = D2D1::RectF(cardX + 16, topP + 34, cardX + cardW - 16, topP + 62);
        rTog[3] = D2D1::RectF(cardX + cardW - 16 - kTogW, topP + 82 - kTogH / 2, cardX + cardW - 16,
                              topP + 82 + kTogH / 2); // 「@我时会提醒」
        const float notiTop = rMyNamesCard.bottom + 12;
        rNotiCard = D2D1::RectF(cardX, notiTop, cardX + cardW, notiTop + 138);
        const int notiSlots[3] = {9, 13, 14};
        for (int i = 0; i < 3; ++i) {
            const float rowY = rNotiCard.top + 9 + i * 40;
            rTog[notiSlots[i]] = D2D1::RectF(cardX + cardW - 16 - kTogW, rowY + 20 - kTogH / 2, cardX + cardW - 16,
                                             rowY + 20 + kTogH / 2);
        }
        // 卡 3：提醒范围的前 5 项（从规则页搬来）。行距 40，卡内上下各留 9
        const float rangeTop = rNotiCard.bottom + 12;
        rRangeCard = D2D1::RectF(cardX, rangeTop, cardX + cardW, rangeTop + 9 + 5 * 40 + 9);
        for (int i = 0; i < 5; ++i) {
            const float rowY = rRangeCard.top + 9 + i * 40;
            rTog[kNotiRange[i]] = D2D1::RectF(cardX + cardW - 16 - kTogW, rowY + 20 - kTogH / 2, cardX + cardW - 16,
                                             rowY + 20 + kTogH / 2);
        }
        // 这一页没有的开关槽位全部清掉，别让上一页的命中残留
        for (int i = 0; i < 18; ++i) {
            const bool used = (i == 3) || (i == 9) || (i == 13) || (i == 14);
            const bool inRange = std::ranges::find(kNotiRange, i) != std::ranges::end(kNotiRange);
            if (!used && !inRange)
                rTog[i] = D2D1::RectF(-1, -1, -1, -1);
        }
        // 这一页没有别的控件：其余矩形全部清空，避免上一页的命中残留
        rSec = rCards = rTest = rCustomPos = rMore = rMuteNav = rWatchNav = rAvatarNav = rKwCard =
            rKwBox = rKwBtn = rMuteCard = rCountCard = rCountField = rCountRefresh = rWatchOnly = rWatchCard =
                rAutoAdv = rCardAvatarBtn = D2D1::RectF(0, 0, 0, 0);
        rAvatarNote = rAvatarOpen = rAvatarAll = rAvatarClear = D2D1::RectF(0, 0, 0, 0);
        for (auto& r : rMode)
            r = D2D1::RectF(0, 0, 0, 0);
        for (auto& r : rSeg)
            r = D2D1::RectF(0, 0, 0, 0);
        for (auto& r : rCorner)
            r = D2D1::RectF(0, 0, 0, 0);
        rMuteRow.clear();
        SyncEdit();
        return;
    }

    if (mode == kSources) {
        // 卡 0（页面第一行）：名称位置（从样式页搬来）——标题独占一行 + 四段按钮铺满整行
        const float posTop = 68;
        const float posH = 9 + 20 + 5 + 30 + 9;
        rSourcePosCard = D2D1::RectF(cardX, posTop, cardX + cardW, posTop + posH);
        rTitleName = D2D1::RectF(cardX + 16, posTop + 9, cardX + 16 + 56, posTop + 29);
        {
            const float segGap = 4, segW = (cardW - 32 - segGap * 3) / 4;
            for (int i = 0; i < 4; ++i)
                rNamePos[i] = D2D1::RectF(cardX + 16 + (segW + segGap) * i, posTop + 34,
                                          cardX + 16 + (segW + segGap) * i + segW, posTop + 64);
        }
        rSourcePosChip.clear();

        // 说明卡：一句话讲清用途 + 右侧竖排「识别微信」「识别测试」两个按钮
        const float introTop = rSourcePosCard.bottom + 8;
        rSourceCard = D2D1::RectF(cardX, introTop, cardX + cardW, introTop + 84);
        rSourceDetect = D2D1::RectF(cardX + cardW - 16 - 92, introTop + 6, cardX + cardW - 16, introTop + 39);
        rSourceTest = D2D1::RectF(cardX + cardW - 16 - 92, introTop + 45, cardX + cardW - 16, introTop + 78);
        // 额外进程名区的顶部：底边与样式页第 2 张卡（卡片外观）底边对齐（用户 2026-12-05 要求）。
        // 样式页卡 2 底 = 卡 1 底 + 12 + 8 + 33*kSlideCount + 8；这里按同一公式重算（样式页布局若变要跟着改）。
        float styleRow = 68 + 8;
        styleRow += 3 * (20 + 5 + 30 + 6); // 卡 1 内三组：通知模式 / 主题 / 位置（标题 20+5、按钮 30+6）
        const float procCardTop = (styleRow + 40 + 28 + 11) + 12 + 8 + 33 * kSlideCount + 8 - 92;

        // 实例列表卡：说明卡下 8，往下一直撑到额外进程名卡上方 8（用户 2026-12-05 要求拉长；
        // 可见行仍是 kSourceVisible 行，行距不变，多出的高度留白）
        const float listTop = rSourceCard.bottom + 8;
        const int shown = std::clamp(int(sources_.size()) - muteScroll, 0, kSourceVisible);
        rMuteCard = D2D1::RectF(cardX, listTop, cardX + cardW, procCardTop - 8);
        rSourceRow.clear();
        for (int i = 0; i < shown; ++i)
            rSourceRow.push_back(D2D1::RectF(cardX + 6, listTop + 6 + i * kMuteRowH, cardX + cardW - 6,
                                             listTop + 6 + (i + 1) * kMuteRowH));

        // 额外进程名区：卡内第 1 行标签，第 2 行已添加的进程名标签（名字 + × 删除），第 3 行输入框 + 添加按钮。
        rSourceProcCard = D2D1::RectF(cardX, procCardTop, cardX + cardW, procCardTop + 92);
        const float chipTop = procCardTop + 26;
        // 标签条可水平滚动：先按全部进程名算总宽；超宽时右侧留 52px 放 ◀▶ 按钮，
        // 标签矩形按 procScroll_ 偏移生成（超出的部分由 Paint 裁剪、命中时按 procChipRight_ 拦截）。
        float totalW = 0;
        std::vector<float> widths;
        widths.reserve(st.wechatProcs.size());
        for (const auto& name : st.wechatProcs) {
            const float w = std::max(44.0f, float(name.size()) * 9 + 32); // 名字 + 右侧 ×
            widths.push_back(w);
            totalW += w + 6;
        }
        const float chipLeft = cardX + 8;
        const float chipAvail = cardW - 16;
        const bool overflow = totalW > chipAvail + 0.5f;
        procChipRight_ = overflow ? cardX + cardW - 8 - 52 : cardX + cardW - 8;
        procScrollMax_ = std::max(0.0f, totalW - (procChipRight_ - chipLeft));
        procScroll_ = std::clamp(procScroll_, 0.0f, procScrollMax_);
        rProcChip.clear();
        {
            float cx = chipLeft - procScroll_;
            for (size_t i = 0; i < st.wechatProcs.size() && i < size_t(kProcChipMax); ++i) {
                rProcChip.push_back(D2D1::RectF(cx, chipTop, cx + widths[i], chipTop + 22));
                cx += widths[i] + 6;
            }
        }
        if (overflow) {
            rSourceProcPrev = D2D1::RectF(cardX + cardW - 8 - 48, chipTop + 3, cardX + cardW - 8 - 26, chipTop + 23);
            rSourceProcNext = D2D1::RectF(cardX + cardW - 8 - 22, chipTop + 3, cardX + cardW - 8, chipTop + 23);
        } else {
            rSourceProcPrev = rSourceProcNext = D2D1::RectF(0, 0, 0, 0);
        }
        rSourceProcBox = D2D1::RectF(cardX + 8, procCardTop + 56, cardX + cardW - 8 - 66, procCardTop + 84);
        rSourceProcAdd = D2D1::RectF(cardX + cardW - 8 - 60, procCardTop + 56, cardX + cardW - 8, procCardTop + 84);

        // 底部常驻编辑区已撤：标题改由双击行弹出的小窗编辑
        rSourceField = rSourcePickImage = rSourceDelete = D2D1::RectF(0, 0, 0, 0);

        // 标题小窗（模态，复用「一键清空」二次确认的卡片风格）：居中卡 + 两个输入框（通知名 / 分隔符）+ 取消/保存
        if (sourceModal_ && sourceSel_ >= 0 && sourceSel_ < int(sources_.size())) {
            const float dlgW = float(W) - 24, dlgH = 172.f;
            const float dlgX = (float(W) - dlgW) / 2, dlgY = (float(H) - dlgH) / 2;
            rSourceModal = D2D1::RectF(dlgX, dlgY, dlgX + dlgW, dlgY + dlgH);
            // 左边宽框 = 通知名；右边窄框（56 宽）= 标题分隔符，靠右
            constexpr float kSepW = 56, kGap = 10;
            rSourceModalField = D2D1::RectF(dlgX + 20, dlgY + 70, dlgX + dlgW - 20 - kSepW - kGap, dlgY + 102);
            rSourceModalSep = D2D1::RectF(dlgX + dlgW - 20 - kSepW, dlgY + 70, dlgX + dlgW - 20, dlgY + 102);
            rSourceModalNo = D2D1::RectF(dlgX + 16, dlgY + dlgH - 46, dlgX + dlgW / 2 - 5, dlgY + dlgH - 14);
            rSourceModalOk = D2D1::RectF(dlgX + dlgW / 2 + 5, dlgY + dlgH - 46, dlgX + dlgW - 16, dlgY + dlgH - 14);
        } else {
            rSourceModal = rSourceModalField = rSourceModalSep = rSourceModalNo = rSourceModalOk =
                D2D1::RectF(0, 0, 0, 0);
        }
        // 其余页控件清空，避免命中残留
        rKwCard = rKwBox = rKwBtn = rCountCard = rCountField = rCountRefresh = rWatchOnly = rWatchCard =
            rAvatarNote = rAvatarOpen = rAvatarAll = rAvatarClear = rNotiCard = rMyNamesCard = rMyNamesBox =
                rAutoAdv = rCardAvatarBtn = D2D1::RectF(0, 0, 0, 0);
        rTog[3] = rTog[9] = rTog[13] = rTog[14] = D2D1::RectF(0, 0, 0, 0);
        for (auto& r : rMode) r = D2D1::RectF(0, 0, 0, 0);
        for (auto& r : rSeg) r = D2D1::RectF(0, 0, 0, 0);
        for (auto& r : rCorner) r = D2D1::RectF(0, 0, 0, 0);
        rMuteRow.clear();
        SyncEdit();
        return;
    }

    if (mode == kAdvanced) {
        const float right = cardX + cardW - 16;
        // 消息显示时间 / 同屏张数 / 卡片位置已挪到设置主页第 3 栏，这里清掉旧命中
        rSec = rCards = D2D1::RectF(-1, -1, -1, -1);
        for (int i = 0; i < 6; ++i)
            rCorner[i] = D2D1::RectF(-1, -1, -1, -1);
        // 这一页用不到的开关槽位全部清掉（提醒范围前 5 项已搬到「通知」页），避免命中残留
        for (int i = 0; i < 18; ++i)
            rTog[i] = D2D1::RectF(-1, -1, -1, -1);

        // 卡 0（页面第 1 行）：点击时 —— 标签在左 + 两个互斥选项按钮同一行（缩小省空间）
        //   跳转到微信会话窗口 / 显示独立会话窗口
        const float gY = 68, oBtnH = 26, oCardH = 9 + oBtnH + 9;
        rOpenCard = D2D1::RectF(cardX, gY, cardX + cardW, gY + oCardH);
        rTitleOpen = D2D1::RectF(innerX, gY + 9, innerX + 52, gY + 9 + oBtnH);
        {
            const float oGap = 4, oX = innerX + 52 + 8;
            const float oW = (right - oX - oGap) / 2;
            for (int i = 0; i < 2; ++i)
                rOpenSeg[i] = D2D1::RectF(oX + (oW + oGap) * i, gY + 9,
                                          oX + (oW + oGap) * i + oW, gY + 9 + oBtnH);
        }

        // 卡 1（页面第 2 行）：消息获取
        //   行 1：实时渲染间隔（输入框 + 毫秒）+ 同一行右侧「GPU 实时渲染」开关（CPU/GPU 切换）
        //   行 2：列表获取间隔（输入框 + 秒） + 右侧「定时读取」开关
        //   行 3：图标闪烁时立刻抢读 + 右侧开关
        const float oY = gY + oCardH + 8, gPitch = 34, gCardH = 9 + 3 * gPitch + 9;
        rPollCard = D2D1::RectF(cardX, oY, cardX + cardW, oY + gCardH);
        rRenderField = D2D1::RectF(cardX + 16 + 90, oY + 13, cardX + 16 + 90 + 44, oY + 13 + 26);
        rGpuRealtime = D2D1::RectF(right - kTogW, oY + 9 + gPitch / 2 - kTogH / 2, right,
                                   oY + 9 + gPitch / 2 + kTogH / 2);
        rPollField = D2D1::RectF(cardX + 16 + 90, oY + 13 + gPitch, cardX + 16 + 90 + 44, oY + 13 + gPitch + 26);
        rTog[kTogPoll] = D2D1::RectF(right - kTogW, oY + 9 + gPitch + gPitch / 2 - kTogH / 2, right,
                                     oY + 9 + gPitch + gPitch / 2 + kTogH / 2);
        rTog[kTogFlash] = D2D1::RectF(right - kTogW, oY + 9 + 2 * gPitch + gPitch / 2 - kTogH / 2, right,
                                      oY + 9 + 2 * gPitch + gPitch / 2 + kTogH / 2);

        // 卡 2：提醒范围（剩 5 项，前 5 项已搬到「通知」页）+ 第 6 行「卡片里可获取头像」
        const float bY = oY + gCardH + 8, rowPitch = 34, cardH = 9 + 6 * rowPitch + 9;
        for (int i = 0; i < 5; ++i) {
            const float rowY = bY + 9 + i * rowPitch;
            rTog[kRangeIdx[i]] = D2D1::RectF(right - kTogW, rowY + rowPitch / 2 - kTogH / 2, right,
                                             rowY + rowPitch / 2 + kTogH / 2);
        }
        {
            const float rowY = bY + 9 + 5 * rowPitch;
            rCardAvatarBtn = D2D1::RectF(right - kTogW, rowY + rowPitch / 2 - kTogH / 2, right,
                                         rowY + rowPitch / 2 + kTogH / 2);
        }

        // 昵称卡在样式页；这里留空，别让上一页的 rTog[3]/rMyNames* 残留被命中
        rTog[3] = D2D1::RectF(-1, -1, -1, -1);
        rMyNamesCard = D2D1::RectF(0, 0, 0, 0);
        rMyNamesBox = D2D1::RectF(0, 0, 0, 0);

        // 卡 3：开机自启动（放最下面）；单行文字占整卡，高 50 → 文字到卡边 16px，开关随文字中心
        const float cY = bY + cardH + 8;
        rAutoAdv = D2D1::RectF(right - kTogW, cY + 25 - kTogH / 2, right, cY + 25 + kTogH / 2);
        SyncEdit();
        return;
    }

    // 样式页第 1 张大卡（2026-12-11 重排）：前四组改为「标签在左、按钮在右」同一行：
    //   通知模式（4 段）/ 主题模式（4 段）/ 弹出样式（2 段：平铺展开、堆叠翻页）/ 通知位置（两行 7 格）
    //   末行：消息显示时间 / 同屏最多几张，右侧竖条只留「效果测试」（「任意位置」已并入通知位置按钮区）
    // 每组：按钮高 30、组间距 8；行高比原来「标题独占一行」省一半，容得下新增的弹出样式。
    const float cardTop = 68;
    const float right = cardX + cardW - 16;
    const float btnH = 30, groupGap = 8, labelW = 72, labelGap = 8;
    float rowTop = cardTop + 8; // 卡内顶部留白 8 → 文字到卡边 14px
    const float segX = innerX + labelW + labelGap; // 按钮区起点（标签右侧）
    const float segW4 = (right - segX - 12) / 4;

    auto putLabel = [&](D2D1_RECT_F& r) { r = D2D1::RectF(innerX, rowTop, innerX + labelW, rowTop + btnH); };

    // 通知模式：卡片 / 胶囊 / 系统 / 自定义
    putLabel(rTitleMode);
    for (int i = 0; i < 4; ++i)
        rMode[i] = D2D1::RectF(segX + (segW4 + 4) * i, rowTop, segX + (segW4 + 4) * i + segW4, rowTop + btnH);
    rowTop += btnH + groupGap;

    // 主题模式：浅色 / 深色 / 系统 / 随背景
    putLabel(rTitleTheme);
    for (int i = 0; i < 4; ++i)
        rSeg[i] = D2D1::RectF(segX + (segW4 + 4) * i, rowTop, segX + (segW4 + 4) * i + segW4, rowTop + btnH);
    rowTop += btnH + groupGap;

    // 弹出样式：平铺展开 / 堆叠翻页（放通知位置上方）
    putLabel(rTitlePopup);
    const float pW = (right - segX - 4) / 2;
    for (int i = 0; i < 2; ++i)
        rPopup[i] = D2D1::RectF(segX + (pW + 4) * i, rowTop, segX + (pW + 4) * i + pW, rowTop + btnH);
    rowTop += btnH + groupGap;

    // 通知位置：两行 7 格。第一行 左上/左下/右上/右下；第二行 中上/中下/任意位置。
    // 每行按 4 格铺满按钮区（与通知模式对齐）；「任意位置」占第二行后 2 格，右边界对齐第一行。
    putLabel(rTitlePos);
    const float posRow2 = rowTop + btnH + 4; // 两行之间留 4
    rTitlePos.bottom = posRow2 + btnH;       // 标签跨两行，便于垂直居中
    for (int i = 0; i < 4; ++i)
        rCorner[i] = D2D1::RectF(segX + (segW4 + 4) * i, rowTop, segX + (segW4 + 4) * i + segW4, rowTop + btnH);
    rCorner[4] = D2D1::RectF(segX, posRow2, segX + segW4, posRow2 + btnH);
    rCorner[5] = D2D1::RectF(segX + segW4 + 4, posRow2, segX + 2 * segW4 + 4, posRow2 + btnH);
    rCustomPos = D2D1::RectF(segX + 2 * (segW4 + 4), posRow2, right, posRow2 + btnH);
    rowTop = posRow2 + btnH + groupGap;

    // 名称位置已搬到「来源」页第一行，这里清掉矩形，别让旧命中残留
    rTitleName = D2D1::RectF(0, 0, 0, 0);
    for (int i = 0; i < 4; ++i)
        rNamePos[i] = D2D1::RectF(-1, -1, -1, -1);

    // 行 9/10：消息显示、同屏最多；右边竖条现在只放「效果测试」（「自定义位置」已并入通知位置按钮区）
    const float cntY = rowTop;
    const float cnt2Y = cntY + 40;
    rTest = D2D1::RectF(right - 80, cntY, right, cnt2Y + 28);
    // 输入框左对齐到上方按钮区起点 segX（与通知模式/弹出样式等按钮左边缘齐平）
    rSec = D2D1::RectF(segX, cntY, segX + 44, cntY + 28);
    rCards = D2D1::RectF(segX, cnt2Y, segX + 44, cnt2Y + 28);

    // 「悬停时不消失通知」已移到更多设置选项页，这里清掉旧命中
    rTog[0] = D2D1::RectF(-1, -1, -1, -1);
    // 本栏卡片底 = 最后一行控件底 + 11px（文字在 28px 行内居中再让 5px，文字到卡底 = 16）
    const float card1Bottom = cnt2Y + 28 + 11;

    // v2.7：通知显示内容整体搬到「隐私」页，这里把它的矩形清掉，别让旧命中残留
    rNotiCard = D2D1::RectF(-1, -1, -1, -1);
    rTog[9] = rTog[13] = rTog[14] = D2D1::RectF(-1, -1, -1, -1);

    // 卡 2：卡片外观（圆角 / 透明 / 模糊 / 阴影 / 高度 / 宽度）。六行滑块，行距 33，卡内上下各留 8
    const float yLook = card1Bottom + 12;
    const float slidePitch = 33;
    rLookCard = D2D1::RectF(cardX, yLook, cardX + cardW, yLook + 8 + slidePitch * kSlideCount + 8);
    for (int i = 0; i < kSlideCount; ++i) {
        const float rowY = rLookCard.top + 8 + i * slidePitch;
        rSlideRow[i] = D2D1::RectF(innerX, rowY, cardX + cardW - 16, rowY + slidePitch);
        // 左边给 56 的文字，右边给 60 的数值，中间是轨道（4 高，行内垂直居中）
        rSlideTrack[i] = D2D1::RectF(rSlideRow[i].left + 56, rowY + slidePitch / 2 - 2, rSlideRow[i].right - 60,
                                     rowY + slidePitch / 2 + 2);
        // 数值输入框：只包住数字（32 宽 × 22 高，行内居中），单位画在框外右侧
        rSlideVal[i] = D2D1::RectF(rSlideRow[i].right - 48, rowY + 6, rSlideRow[i].right - 16, rowY + slidePitch - 6);
    }

    // 卡 3（我的昵称）已搬到「通知」页；这里清空矩形，别让旧命中残留
    rMyNamesCard = rMyNamesBox = rTog[3] = D2D1::RectF(0, 0, 0, 0);

    // v2.0：名单 / 头像 / 通知规则入口由左侧 Tab 提供，这一页不再画名单卡和「更多设置选项」
    rListCard = rMuteNav = rWatchNav = rAvatarNav = D2D1::RectF(-1, -1, -1, -1);
    rMuteHit = rWatchHit = rAvatarHit = rMore = D2D1::RectF(-1, -1, -1, -1);
}

// 候选列表 = 手填的关键词（排在前面）+ 微信当前会话。
// 当前页操作的名单：「不显示的会话」「关注的会话」或「会话中的内容」。
std::vector<std::wstring>& Panel::List()
{
    if (mode == kProcs)
        return st.wechatProcs;
    if (mode == kContent)
        return st.contentKeywords;
    return mode == kWatched ? st.watchChats : st.muteChats;
}

void Panel::ReloadChats()
{
    UiMarker mk(L"ReloadChats");
    const ULONGLONG t0 = GetTickCount64();
    ReloadChatsImpl();
    const ULONGLONG dt = GetTickCount64() - t0;
    if (dt > 100)
        Log(L"watchdog: ReloadChats 耗时 %llu ms（mode=%d rows=%zu）", dt, mode, rows_.size());
}

void Panel::ReloadChatsImpl()
{
    std::vector<std::wstring> list;
    // 微信会话累积：滑到哪就记到哪（头像页 / 名单页共用）。读取线程每轮只给可见的 rows 行，
    // 这里按先后顺序去重攒起来，列表随滑动越来越长；不再用 rows 截断。
    auto accumulate = [&](const std::vector<std::wstring>& incoming) {
        for (const std::wstring& c : incoming)
            if (std::ranges::none_of(chatSeen_, [&](const std::wstring& s) { return _wcsicmp(s.c_str(), c.c_str()) == 0; }))
                chatSeen_.push_back(c);
    };
    // 「会话头像」页：先列已绑定的会话（方便改图和解除），再列微信当前会话。
    // 微信关了 / 读不到时也要能操作已绑定的那些，所以不看 list 是否为空。
    if (mode == kAvatars) {
        if (chats)
            accumulate(chats());
        list = chatSeen_;
        std::vector<MuteRow> next;
        for (const auto& [name, path] : st.avatars)
            if (std::ranges::none_of(list, [&](const std::wstring& c) { return _wcsicmp(c.c_str(), name.c_str()) == 0; }))
                next.push_back(MuteRow{false, name});
        for (const std::wstring& c : list)
            next.push_back(MuteRow{false, c});
        // 搜索过滤：只留名称含关键词的会话
        if (!avatarSearch_.empty()) {
            std::vector<MuteRow> filtered;
            for (const MuteRow& r : next)
                if (NameHas(r.text, avatarSearch_))
                    filtered.push_back(r);
            next = std::move(filtered);
        }
        if (next == rows_)
            return;
        rows_ = std::move(next);
        muteScroll = std::clamp(muteScroll, 0, std::max(0, int(rows_.size()) - avatarRows_));
        if (hwnd) {
            Layout();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return;
    }
    // 进程名单页 / 会话中的内容页：只显示手填条目（作为可删除的 keyword 行），不读微信会话
    if (mode == kProcs || mode == kContent) {
        std::vector<MuteRow> next;
        for (const std::wstring& entry : List())
            next.push_back(MuteRow{true, entry});
        // 搜索过滤：只留名称含关键词的条目（内容页搜的是已添加的关键词本身）
        if (!listSearch_.empty()) {
            std::vector<MuteRow> filtered;
            for (const MuteRow& r : next)
                if (NameHas(r.text, listSearch_))
                    filtered.push_back(r);
            next = std::move(filtered);
        }
        if (next == rows_)
            return;
        const bool sameCount = next.size() == rows_.size();
        rows_ = std::move(next);
        if (!sameCount)
            muteScroll = std::clamp(muteScroll, 0, std::max(0, int(rows_.size()) - MuteRowsOf(mode)));
        if (hwnd) {
            Layout();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return;
    }
    // 名单页：快照 + 「刷新」滚动扫描结果一起累积，列表随微信滑动自动加长（不受 rows 截断）
    if (chats)
        accumulate(chats());
    if (!scanned_.empty())
        accumulate(scanned_);
    list = chatSeen_;

    std::vector<MuteRow> next;
    for (const std::wstring& entry : List()) {
        const bool isChatName = std::ranges::any_of(
            list, [&](const std::wstring& c) { return _wcsicmp(c.c_str(), entry.c_str()) == 0; });
        if (!isChatName)
            next.push_back(MuteRow{true, entry});
    }
    for (const std::wstring& c : list)
        next.push_back(MuteRow{false, c});
    // 搜索过滤：名单页只留名称含关键词的条目（关键词行和会话行一起过滤）
    if (!listSearch_.empty()) {
        std::vector<MuteRow> filtered;
        for (const MuteRow& r : next)
            if (NameHas(r.text, listSearch_))
                filtered.push_back(r);
        next = std::move(filtered);
    }

    if (next == rows_)
        return;
    const bool sameCount = next.size() == rows_.size();
    rows_ = std::move(next);
    if (!sameCount)
        muteScroll = std::clamp(muteScroll, 0, std::max(0, int(rows_.size()) - MuteRowsOf(mode)));
    if (!hwnd)
        return;
    Layout();
    InvalidateRect(hwnd, nullptr, FALSE);
}

// 手填关键词 → 进 mute_chats，立刻落盘。
void Panel::RefreshChats()
{
    // 行数框可能还在编辑态：先落盘，主程序才会把新的行数交给读取线程
    if (focusField || (numEdit_ && GetFocus() == numEdit_))
        CommitField();
    refreshTries_ = 0;
    if (deepScan) {
        // 微信只向 UIA 暴露窗口里看得见的会话，行数填多少都读不到下面那些。
        // 交给主程序：后台滚动列表扫一遍，读完 PostMessage 回来（kScanDone）。
        scanned_.clear();
        refreshUntil_ = GetTickCount64() + 10000; // 一般 2 秒内回来，超时也会自己恢复
        InvalidateRect(hwnd, nullptr, FALSE);
        deepScan();
        return;
    }
    ReloadChats();
    refreshUntil_ = GetTickCount64() + 2600;
    SetTimer(hwnd, 3, 260, nullptr);
    InvalidateRect(hwnd, nullptr, FALSE);
}

// 搜索：拿输入框里的关键词过滤当前页的列表。
// 名单页过滤名单条目，头像页过滤会话列表；关键词为空 = 恢复全量。
void Panel::DoSearch()
{
    if (!edit_)
        return;
    wchar_t buf[128]{};
    GetWindowTextW(edit_, buf, int(std::size(buf)));
    const std::wstring kw = Trim(buf);
    if (mode == kAvatars) {
        avatarSearch_ = kw;
        avatarSearchLoaded_ = true; // 已经回填过，别再把输入框覆盖回去
    } else {
        listSearch_ = kw;
    }
    Log(L"panel: 搜索 [%s] mode=%d", kw.c_str(), int(mode));
    muteScroll = 0;
    ReloadChats();
    InvalidateRect(hwnd, nullptr, FALSE);
}

void Panel::AddKeyword()
{
    if (!edit_)
        return;
    wchar_t buf[128]{};
    GetWindowTextW(edit_, buf, int(std::size(buf)));
    std::wstring text = Trim(buf);
    // 进程名统一去掉 .exe 后缀（用户带不带都行，存和显示都不带）
    if (mode == kProcs && text.size() >= 4 && _wcsicmp(text.c_str() + text.size() - 4, L".exe") == 0)
        text.resize(text.size() - 4);
    if (text.empty())
        return;
    SetWindowTextW(edit_, L"");
    const bool dup =
        std::ranges::any_of(List(), [&](const std::wstring& e) { return _wcsicmp(e.c_str(), text.c_str()) == 0; });
    Log(L"panel: 添加%s [%s] dup=%d", mode == kProcs ? L"进程" : L"关键词", text.c_str(), int(dup));
    if (dup)
        return;
    List().push_back(text);
    if (changed)
        changed(st);
    ReloadChats();
}

// 设置页的昵称框 → my_names。中文输入法常打出全角逗号、顿号，一律当分隔符。
void Panel::CommitMyNames()
{
    if (!edit_ || mode != kPrivacy)
        return;
    wchar_t buf[256]{};
    GetWindowTextW(edit_, buf, int(std::size(buf)));
    std::wstring text = buf;
    for (wchar_t& c : text) {
        if (c == L'，' || c == L'、' || c == L',' || c == L'；' || c == L';')
            c = L'|';
    }
    std::vector<std::wstring> names = SplitChatNames(text);
    if (names == st.myNames)
        return;
    st.myNames = std::move(names);
    Log(L"panel: my_names 原样 [%s] -> [%s]（%zu 个）", buf, JoinChatNames(st.myNames).c_str(), st.myNames.size());
    if (changed)
        changed(st);
}

// 「来源」页：把标题输入框内容写回选中行。
void Panel::CommitSourceTitle()
{
    if (!edit_ || mode != kSources || sourceSel_ < 0 || sourceSel_ >= int(sources_.size()) || sourceEditWhich_ != 0)
        return;
    wchar_t buf[64]{};
    GetWindowTextW(edit_, buf, int(std::size(buf)));
    const std::wstring title = Trim(std::wstring(buf));
    sources_[size_t(sourceSel_)].title = title;
    sourceTitleText_ = title;
}

// 「来源」页：进程名输入框失焦/切走时，先把内容缓存起来（点「添加」才真正落盘）。
void Panel::CommitSourceProc()
{
    if (!edit_ || mode != kSources || sourceEditWhich_ != 1)
        return;
    wchar_t buf[64]{};
    GetWindowTextW(edit_, buf, int(std::size(buf)));
    sourceProcText_ = Trim(std::wstring(buf));
}

// 「来源」页「添加」：把输入框里的进程名加进 wechatProcs（去重、统一去 .exe）。
void Panel::AddSourceProc()
{
    if (!edit_)
        return;
    wchar_t buf[64]{};
    GetWindowTextW(edit_, buf, int(std::size(buf)));
    std::wstring text = Trim(std::wstring(buf));
    if (sourceEditWhich_ == 0)
        return; // 焦点还在标题框：先不处理，等用户点进进程名框
    if (text.empty()) {
        SetHint(L"先输入进程名", false, 3000);
        InvalidateRect(hwnd, nullptr, FALSE);
        return;
    }
    if (text.size() >= 4 && _wcsicmp(text.c_str() + text.size() - 4, L".exe") == 0)
        text.resize(text.size() - 4);
    bool dup = false;
    for (const auto& p : st.wechatProcs)
        if (_wcsicmp(p.c_str(), text.c_str()) == 0)
            dup = true;
    if (dup) {
        SetHint(L"这个进程名已在名单里", false, 3000);
        InvalidateRect(hwnd, nullptr, FALSE);
        return;
    }
    st.wechatProcs.push_back(text);
    Log(L"panel: 额外微信进程 [%s]（共 %zu 个）", text.c_str(), st.wechatProcs.size());
    SetHint(L"已添加，多开改名微信从下轮扫描开始识别", true, 4000);
    if (changed)
        changed(st);
    SetWindowTextW(edit_, L"");
    sourceProcText_.clear();
    Layout();
    InvalidateRect(hwnd, nullptr, FALSE);
}

// 给第 sel 个来源弹文件框选图片。入口：原「选图片」按钮、来源行行首头像点击。
void Panel::PickImageFor(int sel)
{
    if (sel < 0 || sel >= int(sources_.size()))
        return;
    CommitSourceTitle();
    std::wstring path;
    const std::wstring title = sources_[size_t(sel)].title;
    if (PickAvatarFile(hwnd, PickDir(), title.empty() ? L"来源图片" : title, path)) {
        sources_[size_t(sel)].image = path;
        const size_t slash = path.find_last_of(L"\\/");
        if (slash != std::wstring::npos && slash > 0)
            pickDir_ = path.substr(0, slash);
        SaveSourcesToConfig();
        SetHint(L"已设置来源图片", true, 3000);
        Log(L"sources: 选图片 [%s] -> %s", title.c_str(), path.c_str());
        Layout();
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

// 删除第 idx 个来源。入口：行尾 ×、原「删除来源」按钮。
void Panel::DeleteSourceAt(int idx)
{
    CommitSourceTitle();
    if (idx < 0 || idx >= int(sources_.size()))
        return;
    Log(L"sources: 删除 pid=%lu 标题[%s]", sources_[size_t(idx)].pid, sources_[size_t(idx)].title.c_str());
    sources_.erase(sources_.begin() + idx);
    sourceSel_ = sources_.empty() ? -1 : std::min(sourceSel_, int(sources_.size()) - 1);
    // sourceSel_ 换了行，编辑框必须立刻跟着换内容：这里残留的还是被删行的标题，
    // 不回填的话 SaveSourcesToConfig 开头的 CommitSourceTitle 会把被删行的标题
    // 写到剩余行上（实测「删除后再识别就串名」的根因之一）。
    sourceTitleLoaded_ = true;
    sourceTitleText_ = (sourceSel_ >= 0) ? sources_[size_t(sourceSel_)].title : L"";
    if (edit_)
        SetWindowTextW(edit_, sourceTitleText_.c_str());
    SaveSourcesToConfig();
    Layout(); // 行数变了，重新布局
    SyncEdit();
    SetHint(L"已删除来源", true, 3000);
    InvalidateRect(hwnd, nullptr, FALSE);
}

// sources_ 复制回 st.sources 并落盘。
void Panel::SaveSourcesToConfig()
{
    CommitSourceTitle();
    if (sources_ == st.sources)
        return;
    st.sources = sources_;
    Log(L"panel: 来源表改动，%zu 个", st.sources.size());
    if (changed)
        changed(st);
}

// 点「识别微信」：枚举当前所有微信实例，把还没登记的补进来源表。
void Panel::DetectSources()
{
    CommitSourceTitle();
    sourceDetectDone_ = true;
    if (!g_instances) {
        SetHint(L"识别回调未就绪", false, 4000);
        return;
    }
    std::vector<SourceInstance> all = g_instances();
    if (all.empty()) {
        SetHint(L"没检测到微信进程，请先打开微信", false, 5000);
        InvalidateRect(hwnd, nullptr, FALSE);
        return;
    }
    // 只认有 UIA 树的微信（有可见主窗口）。收在托盘的读不到会话，绑了也出不了卡，不列进来。
    std::vector<SourceInstance> list;
    int trayOnly = 0;
    for (const auto& inst : all) {
        if (inst.hasWindow)
            list.push_back(inst);
        else
            ++trayOnly;
    }
    if (list.empty()) {
        // 识别不到的提示由空列表文案承担（黑字「识别不到可列出的微信」+ 灰字「请检查微信窗口是否在前台」），
        // 不再弹底部红字提醒。
        sourceDetectDone_ = true;
        InvalidateRect(hwnd, nullptr, FALSE);
        return;
    }
    int added = 0;
    for (const auto& inst : list) {
        // 已按 pid 登记过就跳过（同 exe 多开靠 pid 区分，不去重 exe 名）。
        bool dup = false;
        for (const auto& s : sources_) {
            if (inst.pid && s.pid == inst.pid)
                dup = true;
        }
        if (dup)
            continue;
        wchar_t base[MAX_PATH]{};
        const wchar_t* fname = wcsrchr(inst.exe.c_str(), L'\\');
        if (!fname)
            fname = wcsrchr(inst.exe.c_str(), L'/');
        wcsncpy_s(base, fname ? fname + 1 : inst.exe.c_str(), _TRUNCATE);

        // 新实例一律新建默认条目（pid + 进程名），不复用旧记录的名称（用户 2026-12-05 要求）；
        // 微信重启留下的旧记录保持原样，用户可在列表里用行尾 × 手动删掉。
        SourceEntry entry;
        entry.pid = inst.pid;
        entry.exe = base;
        sources_.push_back(std::move(entry));
        ++added;
    }
    // 默认选中最后加入/刷新的那条，回填标题框
    sourceSel_ = sources_.empty() ? -1 : int(sources_.size()) - 1;
    sourceTitleLoaded_ = false;
    sourceTitleText_.clear();
    // 新条目一律默认无名：先把编辑框里残留的旧标题清掉。sourceSel_ 已切到新条目但
    // 编辑框还没刷新（SyncEdit 在最后才跑），SaveSourcesToConfig 开头的 CommitSourceTitle
    // 会把残留文本写进新条目——实测「识别复用旧名称」的根因（2026-12-05）。
    if (added > 0 && edit_ && sourceSel_ >= 0)
        SetWindowTextW(edit_, L"");
    SaveSourcesToConfig();
    std::wstring hintText = std::to_wstring(added) + L" 个新识别";
    if (added == 0)
        hintText = L"已全部识别，无变化";
    if (trayOnly)
        hintText += L"（" + std::to_wstring(trayOnly) + L" 个在托盘，未列）";
    SetHint(hintText, true, 5000);
    Log(L"panel: 识别 %zu 个微信进程（有窗口 %zu / 托盘 %d），新增 %d 个来源",
        all.size(), list.size(), trayOnly, added);
    Layout(); // 行数变了，必须重新布局，否则 rSourceRow 还是空的
    InvalidateRect(hwnd, nullptr, FALSE);
    SyncEdit();
}

// 点会话行：屏掉 = 记整名；取消 = 把所有覆盖它的条目（含关键词）删掉。
void Panel::ToggleRow(const std::wstring& name)
{
    if (ChatNameMuted(List(), name)) {
        std::erase_if(List(), [&](const std::wstring& e) { return ChatNameMuted({e}, name); });
    } else {
        List().push_back(name);
    }
    if (changed)
        changed(st);
    ReloadChats();
    InvalidateRect(hwnd, nullptr, FALSE);
}

std::wstring Panel::PickDir()
{
    if (pickDir_.empty()) {
        // 上次手动选图的目录记在 pickdir.txt（UTF-8），有就用它；
        // 没有记录就默认从头像文件夹挑（建议从头像文件夹内选择）。
        HANDLE f = CreateFileW((AppDataDir() + L"\\pickdir.txt").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            char buf[1024] {};
            DWORD got = 0;
            if (ReadFile(f, buf, sizeof(buf) - 2, &got, nullptr) && got > 4) {
                buf[got] = 0;
                const int need = MultiByteToWideChar(CP_UTF8, 0, buf, -1, nullptr, 0);
                if (need > 1 && need < 1024) {
                    std::wstring w(size_t(need - 1), L'\0');
                    MultiByteToWideChar(CP_UTF8, 0, buf, -1, w.data(), need);
                    while (!w.empty() && (w.back() == L'\r' || w.back() == L'\n' || w.back() == L'\0'))
                        w.pop_back();
                    const DWORD attr = GetFileAttributesW(w.c_str());
                    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
                        pickDir_ = std::move(w);
                }
            }
            CloseHandle(f);
        }
        if (pickDir_.empty())
            pickDir_ = AvatarDir();
    }
    return pickDir_;
}

// 列表里的小头像：从文件解码成 D2D 位图，按路径缓存（渲染目标重建时一起清空）。
// 先整块读进内存再 CreateDecoderFromMemory：CreateDecoderFromFilename 的句柄会随
// 缓存位图存活，之前「解除绑定后 PNG 一直被占用、重新抓取写不进」就是它造成的。
ID2D1Bitmap* Panel::AvatarBmp(const std::wstring& path)
{
    if (path.empty() || !wic || !rt)
        return nullptr;
    if (const auto it = avatarBmps_.find(path); it != avatarBmps_.end())
        return it->second.Get();
    if (avatarBad_.contains(path))
        return nullptr;
    auto fail = [&] {
        avatarBad_.insert(path);
        return nullptr;
    };
    ComPtr<IWICBitmapDecoder> decoder;
    // buf 必须活到解码结束：IWICStream::InitializeFromMemory 不复制数据，
    // 之前 buf 在内层作用域里提前析构，解码器引用已释放内存 → 偶发解码失败进黑名单 → 头像空白
    std::vector<BYTE> buf;
    {
        HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE)
            return fail();
        LARGE_INTEGER sz{};
        GetFileSizeEx(f, &sz);
        buf.resize(size_t(sz.QuadPart));
        DWORD got = 0;
        const BOOL rd = ReadFile(f, buf.data(), DWORD(buf.size()), &got, nullptr);
        CloseHandle(f);
        if (!rd || got != buf.size() || buf.empty())
            return fail();
        ComPtr<IWICStream> memStream;
        if (FAILED(wic->CreateStream(memStream.GetAddressOf())) || !memStream ||
            FAILED(memStream->InitializeFromMemory(buf.data(), UINT(buf.size()))) ||
            FAILED(wic->CreateDecoderFromStream(memStream.Get(), nullptr, WICDecodeMetadataCacheOnDemand,
                                                decoder.GetAddressOf())) ||
            !decoder)
            return fail();
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.GetAddressOf())) || !frame)
        return fail();
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(wic->CreateFormatConverter(converter.GetAddressOf())) || !converter ||
        FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeCustom)))
        return fail();
    ComPtr<ID2D1Bitmap> bmp;
    const D2D1_BITMAP_PROPERTIES props =
        D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (FAILED(rt->CreateBitmapFromWicBitmap(converter.Get(), &props, bmp.GetAddressOf())) || !bmp)
        return fail();
    avatarBmps_[path] = bmp;
    return bmp.Get();
}

// 点会话名：自动从微信抓取头像。抓不到不弹选图框（手动兜底是点左侧头像 / 把图片拖到行上）。
void Panel::PickAvatar(const std::wstring& chat)
{
    if (chat.empty() || g_batchBusy)
        return;
    hover = pressed = kNone;
    InvalidateRect(hwnd, nullptr, FALSE);

    std::wstring path;
    bool grabbed = false;
    bool redDot = false;
    int fail = 0;
    bool hidden = false;
    {
        // 先做一次 UIA 预扫描拿头像矩形：面板（TOPMOST）真挡住截图区域才隐藏，
        // 没挡住就原地抓，避免面板闪一下。预扫描结果顺带给抓取复用，不重复遍历。
        std::vector<AvatarRect> rects;
        FindAvatarRects({chat}, rects);
        if (!rects.empty()) {
            RECT panel{};
            GetWindowRect(hwnd, &panel);
            const RECT& ar = rects.front().rect;
            if (ar.left < panel.right && panel.left < ar.right && ar.top < panel.bottom && panel.top < ar.bottom) {
                ShowWindow(hwnd, SW_HIDE);
                hidden = true;
            }
        }
        grabbed = GrabChatAvatar(chat, path, &redDot, &fail, &rects);
        if (hidden) {
            ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            SetForegroundWindow(hwnd);
        }
        if (grabbed && redDot) {
            // 抓到的头像右上角带未读红点：图能看但角标印在上面了，建议等红点没了重抓
            SetHint(L"发现头像红点，建议先清理红点后再抓取", false, 8000);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }
    if (!grabbed) {
        // 按失败原因给准确提示：微信没开/最小化 ≠ 头像被别的窗口挡住 ≠ 微信开了显示保护
        if (fail == GrabFailProtected)
            SetHint(L"没抓到「" + chat + L"」，开了演示时隐藏主窗口，关后再试", false, 8000);
        else
            SetHint(fail == GrabFailCovered ? L"没抓到「" + chat + L"」，头像被其他窗口挡住，移开后再试"
                                            : L"没抓到「" + chat + L"」，微信窗口不可见，调到前台再试",
                    false, 6000);
        Log(L"avatar: 抓取失败 [%s]（可点左侧头像手选，或把图片拖到行上）", chat.c_str());
        InvalidateRect(hwnd, nullptr, FALSE);
        return;
    }
    if (redDot)
        SetHint(L"已抓取「" + chat + L"」，发现头像红点，建议先清理红点后再抓取", false, 8000);
    else
        SetHint(L"已抓取「" + chat + L"」", true, 3000);
    Log(L"avatar: 绑定 [%s] -> %s（抓取）", chat.c_str(), path.c_str());
    BindAvatarFile(chat, path);
}

// 点左侧头像：打开文件夹手动选一张图绑定。起点是头像文件夹（或上次选图的目录），
// 选完把所在目录记进 pickdir.txt，下次直接落到那里。
void Panel::ManualAvatar(const std::wstring& chat)
{
    if (chat.empty())
        return;
    hover = pressed = kNone;
    InvalidateRect(hwnd, nullptr, FALSE);

    CreateDirectoryW(AvatarDir().c_str(), nullptr);
    std::wstring path;
    if (!PickAvatarFile(hwnd, PickDir(), chat, path)) {
        Log(L"avatar: 取消 [%s]", chat.c_str());
        InvalidateRect(hwnd, nullptr, FALSE);
        return;
    }
    const size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos && slash > 0) {
        pickDir_ = path.substr(0, slash);
        HANDLE f = CreateFileW((AppDataDir() + L"\\pickdir.txt").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0,
                               nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            char buf[1024];
            const int n = WideCharToMultiByte(CP_UTF8, 0, pickDir_.c_str(), -1, buf, sizeof(buf), nullptr, nullptr);
            DWORD wrote = 0;
            if (n > 1)
                WriteFile(f, buf, DWORD(n - 1), &wrote, nullptr);
            CloseHandle(f);
        }
    }
    Log(L"avatar: 绑定 [%s] -> %s（手选）", chat.c_str(), path.c_str());
    BindAvatarFile(chat, path);
}

// 一键抓取：把列表里还没绑头像的会话逐个抓一遍（已绑的不动，避免覆盖手选的图）。
// 抓屏全程面板隐藏，每个抓完 PostMessage 回 UI 线程绑定 + 刷新进度。
void Panel::BatchGrabAll()
{
    if (g_batchBusy)
        return;
    std::vector<std::wstring> todo;
    for (const MuteRow& r : rows_)
        if (!r.keyword && AvatarFileOf(st, r.text).empty()) // 绑定还在但文件被删的也算没绑
            todo.push_back(r.text);
    if (todo.empty()) {
        SetHint(L"列表里的会话都已绑定头像", true, 4000);
        InvalidateRect(hwnd, nullptr, FALSE);
        return;
    }
    {
        std::lock_guard lock(g_batchMutex);
        g_batchDone.clear();
    }
    g_batchTotal = int(todo.size());
    g_batchFinished = 0;
    g_batchOk = 0;
    g_batchRed = 0;
    g_batchNoWin = 0;
    g_batchCovered = 0;
    g_batchProtected = 0;
    g_batchBusy = true;
    SetHint(L"一键抓取 0/" + std::to_wstring(g_batchTotal) + L"…", false, 600000);
    InvalidateRect(hwnd, nullptr, FALSE);
    Log(L"avatar: 一键抓取开始，%d 个待抓", g_batchTotal);
    HWND h = hwnd;
    // 预扫描所有待抓会话的头像矩形：只有面板（TOPMOST）真的挡住截图区域才隐藏面板，
    // 没挡住就原地抓，避免面板闪一下。预扫描结果传给后台线程复用，不再重复 UIA 遍历。
    std::vector<AvatarRect> rects;
    FindAvatarRects(todo, rects);
    bool cover = false;
    if (!rects.empty()) {
        RECT panel{};
        GetWindowRect(h, &panel);
        for (const AvatarRect& r : rects) {
            const RECT& ar = r.rect;
            if (ar.left < panel.right && panel.left < ar.right && ar.top < panel.bottom && panel.top < ar.bottom) {
                cover = true;
                break;
            }
        }
    }
    if (cover)
        ShowWindow(h, SW_HIDE); // 抓屏期间面板不能挡在微信前面（TOPMOST），抓完在 kBatchStep 里弹回来
    std::thread([h, todo = std::move(todo), rects = std::move(rects)] {
        for (const std::wstring& chat : todo) {
            BatchItem it;
            it.chat = chat;
            GrabChatAvatar(chat, it.path, &it.redDot, &it.fail, &rects);
            {
                std::lock_guard lock(g_batchMutex);
                g_batchDone.push_back(std::move(it));
            }
            ++g_batchFinished;
            PostMessageW(h, WM_APP + 23, 0, 0); // Panel::kBatchStep（定义顺序问题，直接写消息值）
        }
    }).detach();
}

// 一键清空：解除列表里全部头像绑定，头像文件夹里的图片移入回收站（弹窗已二次确认）。
// 用 SHFileOperation 带 FOF_ALLOWUNDO 走回收站而不是直接删除，误删可还原；文件夹本身保留。
void Panel::ClearAvatars()
{
    const int bound = int(st.avatars.size());
    st.avatars.clear();
    avatarBad_.clear();
    avatarBmps_.clear();
    if (changed)
        changed(st); // 回传主程序持久化 + 刷新卡片头像
    CreateDirectoryW(AvatarDir().c_str(), nullptr);
    static const wchar_t* exts[] = {L".png", L".jpg", L".jpeg", L".bmp", L".gif", L".webp"};
    int trashed = 0;
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW((AvatarDir() + L"\\*").c_str(), &fd);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                continue;
            const std::wstring name = fd.cFileName;
            std::wstring lower = name;
            std::ranges::transform(lower, lower.begin(), ::towlower);
            if (std::ranges::any_of(exts, [&](const wchar_t* e) { return lower.ends_with(e); })) {
                std::wstring path = AvatarDir() + L"\\" + name;
                path.push_back(L'\0'); // SHFileOperation 要求双 0 结尾
                SHFILEOPSTRUCTW op{};
                op.hwnd = hwnd;
                op.wFunc = FO_DELETE;
                op.pFrom = path.c_str();
                op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
                if (const int ret = SHFileOperationW(&op); ret == 0 && !op.fAnyOperationsAborted)
                    ++trashed;
                else
                    Log(L"avatar: 移入回收站失败 %s（ret=%d）", name.c_str(), ret);
            }
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }
    Log(L"avatar: 一键清空完成，解除 %d 个绑定，%d 张图片移入回收站", bound, trashed);
    SetHint(L"已清空 " + std::to_wstring(bound) + L" 个绑定，" + std::to_wstring(trashed) + L" 张图片已移入回收站", true,
            6000);
    ReloadChats();
    InvalidateRect(hwnd, nullptr, FALSE);
}

void Panel::SetHint(const std::wstring& text, bool ok, ULONGLONG ms)
{
    hint_ = text;
    hintOk_ = ok;
    hintUntil_ = GetTickCount64() + ms;
}

void Panel::BindAvatarFile(const std::wstring& chat, const std::wstring& path)
{
    if (chat.empty() || path.empty())
        return;
    SetAvatarPath(st, chat, path);
    avatarBad_.erase(path);
    avatarBmps_.erase(path);
    if (changed)
        changed(st);
    ReloadChats();
    InvalidateRect(hwnd, nullptr, FALSE);
}

int Panel::HitTest(float x, float y) const
{
    if (confirmWhat_) { // 确认弹窗（清空/抓取）开着时是模态：只响应两个按钮
        if (InRect(rConfirmYes, x, y))
            return kConfirmYes;
        if (InRect(rConfirmNo, x, y))
            return kConfirmNo;
        return kNone;
    }
    if (mode == kDailyStats) {
        // 热力图月份浮层打开时是模态：只响应 12 月格 / 翻年
        if (heatMonOpen_) {
            if (InRect(rHeatMonPrevYear, x, y)) return kHeatMonPrevYear;
            if (InRect(rHeatMonNextYear, x, y)) return kHeatMonNextYear;
            for (int i = 0; i < 12; ++i)
                if (InRect(rHeatMonCell[i], x, y)) return kHeatMon0 + i;
            return kNone;
        }
        // 日历浮层打开时是模态：只响应浮层内的日期格 / 翻月 / 确定 / 取消
        if (calOpen_) {
            if (InRect(rCalPrevYear, x, y)) return kCalPrevYear;
            if (InRect(rCalPrev, x, y)) return kCalPrev;
            if (InRect(rCalNextYear, x, y)) return kCalNextYear;
            if (InRect(rCalNext, x, y)) return kCalNext;
            if (calMode_ == 5) {
                for (int i = 0; i < 12; ++i)
                    if (InRect(rCalMonCell[i], x, y)) return kCalMon0 + i;
            } else {
                for (int i = 0; i < 42; ++i)
                    if (InRect(rCalDay[i], x, y)) return kCalDay0 + i;
            }
            if (calMode_ == 6) {
                if (InRect(rCalOk, x, y)) return kCalOk;
                if (InRect(rCalCancel, x, y)) return kCalCancel;
            }
            return kNone;
        }
        if (InRect(rClose, x, y)) return kClose;
        for (int i = 0; i < 3; ++i)
            if (InRect(rDailyView[i], x, y)) return kDailyView0 + i;
        if (dailyView_ == 2) { // 热力图：收到/通知 分段 + 上一月/下一月
            for (int i = 0; i < 2; ++i)
                if (InRect(rHeatSeg[i], x, y)) return kHeatRecv + i;
            if (InRect(rHeatPrev, x, y)) return kHeatPrevMon;
            if (InRect(rHeatThisMon, x, y)) return kHeatThisMon;
            if (InRect(rHeatNext, x, y)) return kHeatNextMon;
        } else {
            for (int i = 0; i < 5; ++i)
                if (InRect(rDailyRange[i], x, y)) return kDailyRange + i;
        }
        return kNone;
    }
    if (mode == kDashboard) {
        if (InRect(rClose, x, y)) return kClose;
        if (InRect(rDashStats, x, y)) return kDashStats;
        if (InRect(rDashSettings, x, y)) return kDashSettings;
        if (InRect(rDashStart, x, y)) return kDashStart;
        if (InRect(rDashStop, x, y)) return kDashStop;
        if (InRect(rDashLaunch, x, y)) return kDashLaunch;
        return kNone;
    }
    if (InRect(rClose, x, y))
        return kClose;
    // v2.0 顶部 Tab：任何 tab 页都先判它（宽度满格，会和内容区分开）
    if (tabbed())
        for (int i = 0; i < kTabCount; ++i)
            if (InRect(rTab[i], x, y))
                return kTab0 + i;
    if (mode == kPrinciple) // 纯说明页：除了关闭按钮什么都点不到
        return kNone;
    if (mode == kAbout) {
        if (InRect(rGitHubLink, x, y))
            return kGitHubLink;
        if (InRect(rOpenLog, x, y))
            return kOpenLog;
        if (InRect(rCheckUpdate, x, y))
            return kCheckUpdate;
        if (InRect(rDonateRank, x, y))
            return kDonateRankBtn;
        return kNone;
    }
    if (mode == kDonateRank) {
        if (InRect(rDonateLink, x, y))
            return kDonateLink;
        return kNone;
    }
    if (mode == kDonate) // 打赏页没有控件，只有关闭按钮
        return kNone;
    if (mode == kAvatars) {
        if (InRect(rSearchBtn, x, y))
            return kSearch;
        if (InRect(rKwBox, x, y))
            return kMuteField;
        if (InRect(rAvatarOpen, x, y))
            return kAvatarOpenDir;
        if (InRect(rAvatarAll, x, y))
            return kAvatarGrabAll;
        if (InRect(rAvatarClear, x, y))
            return kAvatarClear;
        if (rScrollTrack.right > rScrollTrack.left && x >= rScrollTrack.left - 3 &&
            x <= rScrollTrack.right + 3 && y >= rScrollTrack.top && y <= rScrollTrack.bottom)
            return kListScroll;
        for (int i = 0; i < int(rMuteRow.size()); ++i)
            if (InRect(rMuteRow[i], x, y))
                return kMuteRow0 + i;
        return kNone;
    }
    if (mode == kMuted || mode == kWatched || mode == kContent || mode == kProcs) {
        if (mode != kProcs) {
            for (int i = 0; i < 3; ++i)
                if (InRect(rListSeg[i], x, y))
                    return kListSeg0 + i;
        }
        if (mode == kProcs && InRect(rBack, x, y))
            return kBack;
        if (InRect(rKwBox, x, y))
            return kMuteField;
        if (InRect(rSearchBtn, x, y))
            return kSearch;
        if (InRect(rKwBtn, x, y))
            return kAddKeyword;
        if (mode != kProcs && InRect(rWatchOnly, x, y))
            return kWatchOnly;
        if (mode != kProcs && InRect(rCountField, x, y))
            return kMuteCountField;
        if (mode != kProcs && InRect(rCountRefresh, x, y))
            return kCountRefresh;
        if (rScrollTrack.right > rScrollTrack.left && x >= rScrollTrack.left - 3 &&
            x <= rScrollTrack.right + 3 && y >= rScrollTrack.top && y <= rScrollTrack.bottom)
            return kListScroll;
        for (int i = 0; i < int(rMuteRow.size()); ++i)
            if (InRect(rMuteRow[i], x, y))
                return kMuteRow0 + i;
        return kNone;
    }
    if (mode == kAdvanced) {
        // 「点击通知时」两个互斥选项
        for (int i = 0; i < 2; ++i)
            if (InRect(rOpenSeg[i], x, y))
                return i ? kOpenIndep : kOpenLocate;
        for (int i = 0; i < 18; ++i)
            if (InRect(rTog[i], x, y))
                return kTog0 + i;
        if (InRect(rPollField, x, y))
            return kPollSeconds;
        if (InRect(rRenderField, x, y) && st.gpuRealtime)
            return kRenderMs;
        if (InRect(rGpuRealtime, x, y))
            return kGpuRealtime;
        if (InRect(rCardAvatarBtn, x, y))
            return kCardAvatarBtn;
        if (InRect(rAutoAdv, x, y))
            return kAutostart;
        if (InRect(rMyNamesBox, x, y))
            return kMyNamesField;
        return kNone;
    }
    if (mode == kPrivacy) {
        // 三个开关占 rTog[9]/[13]/[14]（和样式页原来那三个是同一组设置）
        const int slots[3] = {9, 13, 14};
        for (int i = 0; i < 3; ++i)
            if (InRect(rTog[slots[i]], x, y))
                return kTog0 + slots[i];
        // 从规则页搬来的提醒范围前 5 项
        for (int i = 0; i < 5; ++i)
            if (InRect(rTog[kNotiRange[i]], x, y))
                return kTog0 + kNotiRange[i];
        if (InRect(rMyNamesBox, x, y))
            return kMyNamesField;
        if (InRect(rTog[3], x, y))
            return kTog0 + 3;
        return kNone;
    }
    if (mode == kSources) {
        // 标题小窗是模态：打开时只认小窗内控件，点别处一律 kNone（OnUp 里统一关闭）
        if (sourceModal_) {
            if (InRect(rSourceModalField, x, y))
                return kSourceModalField;
            if (InRect(rSourceModalSep, x, y))
                return kSourceModalSep;
            if (InRect(rSourceModalNo, x, y))
                return kSourceModalNo;
            if (InRect(rSourceModalOk, x, y))
                return kSourceModalOk;
            return kNone;
        }
        if (InRect(rSourceDetect, x, y))
            return kSourceDetect;
        if (InRect(rSourceTest, x, y))
            return kSourceTest;
        // 「名称位置」四段（从样式页搬到来源页第一行）
        for (int i = 0; i < 4; ++i)
            if (InRect(rNamePos[i], x, y))
                return kSourcePos0 + i;
        if (InRect(rSourcePickImage, x, y))
            return kSourcePickImage;
        if (InRect(rSourceDelete, x, y))
            return kSourceDelete;
        if (InRect(rSourceField, x, y))
            return kSourceField;
        if (InRect(rSourceProcBox, x, y))
            return kSourceProcField;
        if (InRect(rSourceProcAdd, x, y))
            return kSourceProcAdd;
        if (InRect(rSourceProcPrev, x, y))
            return kSourceProcPrev;
        if (InRect(rSourceProcNext, x, y))
            return kSourceProcNext;
        for (int i = 0; i < int(rProcChip.size()); ++i)
            if (x <= procChipRight_ && InRect(rProcChip[size_t(i)], x, y))
                return x >= rProcChip[size_t(i)].right - 18 ? kSourceChipX0 + i : kNone;
        for (int i = 0; i < int(rSourceRow.size()); ++i) {
            if (!InRect(rSourceRow[i], x, y))
                continue;
            const D2D1_RECT_F& r = rSourceRow[i];
            const float mid = (r.top + r.bottom) / 2;
            // 行首头像：点击给该来源选图片；「显示通知」勾选框：翻转是否弹卡；
            // 行尾 ×：删除该来源；其余区域按整行处理
            if (x >= r.left + 8 && x <= r.left + 30 && y >= mid - 12 && y <= mid + 12)
                return kSourceAvatar0 + i;
            if (x >= r.right - 54 && x <= r.right - 28)
                return kSourceNotif0 + i;
            if (x >= r.right - 26 && x <= r.right - 8)
                return kSourceRowX0 + i;
            return kSourceRow0 + i;
        }
        return kNone;
    }
    // 设置主页第 3 栏：消息显示时间 / 同屏张数 / 卡片位置 / 悬停暂停
    if (InRect(rSec, x, y))
        return kSeconds;
    if (InRect(rCards, x, y))
        return kCardsField;
    for (int i = 0; i < 6; ++i)
        if (InRect(rCorner[i], x, y))
            return kCorner0 + i;
    // 测试效果按钮叠在单选行右侧，先判它，否则会被单选的行区域吃掉。
    if (InRect(rCustomPos, x, y))
        return kCustomPos;
    if (InRect(rTest, x, y))
        return kTest;
    if (InRect(rMore, x, y))
        return kMore;
    if (InRect(rMuteHit, x, y))
        return kMuteNav;
    if (InRect(rWatchHit, x, y))
        return kWatchNav;
    if (InRect(rAvatarHit, x, y))
        return kAvatarNav;
    for (int i = 0; i < 4; ++i)
        if (InRect(rMode[i], x, y))
            return kRowCard + i;
    for (int i = 0; i < 2; ++i)
        if (InRect(rPopup[i], x, y))
            return kPopupFlat + i;
    for (int i = 0; i < kSlideCount; ++i)
        if (rSlideVal[i].right > rSlideVal[i].left && InRect(rSlideVal[i], x, y))
            return kSliderVal0 + i;
    for (int i = 0; i < kSlideCount; ++i)
        if (rSlideRow[i].right > rSlideRow[i].left && InRect(rSlideRow[i], x, y))
            return kSliderRadius + i;
    if (InRect(rMyNamesBox, x, y))
        return kMyNamesField;
    if (InRect(rTog[3], x, y))
        return kTog0 + 3;
    for (int i = 0; i < 4; ++i)
        if (InRect(rSeg[i], x, y))
            return kSegLight + i;
    return kNone;
}

// 悬停判定：比 HitTest 宽一圈——开关的文字、输入框左边那行标题也算这一项，
// 这样鼠标停在选项文字上也能出说明，而点击行为完全不变（点击仍走 HitTest）。
int Panel::HitTestHelp(float x, float y) const
{
    if (mode == kAvatars) {
        // 头像页只有「滑动微信列表时自动加载」这一项有说明，其余行点下去就是选图或选中
        return kNone;
    }
    if (mode == kSources) {
        // 来源页：悬停按钮 / 行 / 行首头像 / 行尾 × 都出说明（点下去的操作不变）
        const int direct = HitTest(x, y);
        return direct;
    }
    // Tab 和名单页内分段是切换控件，不弹说明
    if (tabbed())
        for (int i = 0; i < kTabCount; ++i)
            if (InRect(rTab[i], x, y))
                return kNone;
    if (mode != kProcs)
        for (int i = 0; i < 2; ++i)
            if (InRect(rListSeg[i], x, y))
                return kNone;
    const int direct = HitTest(x, y);
    if (direct != kNone)
        return direct;
    if (mode == kAbout || mode == kPrinciple || mode == kDonateRank)
        return kNone;

    const float left = ContentX(), rightEdge = float(W - 16);
    auto band = [&](const D2D1_RECT_F& r, float padY) {
        return r.right > r.left && x >= left && x <= rightEdge && y >= r.top - padY && y <= r.bottom + padY;
    };

    if (mode == kMuted || mode == kWatched || mode == kContent || mode == kProcs) {
        if (band(rKwCard, 2))
            return kMuteField;
        if (mode != kProcs && band(rWatchOnly, 12))
            return kWatchOnly;
        if (mode != kProcs && band(rCountCard, 2))
            return kMuteCountField;
        if (band(rMuteCard, 0))
            return kMuteRow0;
        return kNone;
    }
    if (mode == kPrivacy) {
        const int slots[3] = {9, 13, 14};
        for (int i = 0; i < 3; ++i)
            if (band(rTog[slots[i]], 14))
                return kTog0 + slots[i];
        // 从规则页搬来的提醒范围前 5 项
        for (int i = 0; i < 5; ++i)
            if (band(rTog[kNotiRange[i]], 14))
                return kTog0 + kNotiRange[i];
        if (band(rTog[3], 12))
            return kTog0 + 3;
        if (band(rMyNamesCard, 2))
            return kMyNamesField;
        return kNone;
    }
    if (mode == kAdvanced) {
        // 「点击通知时」两个选项：按钮行整行都出说明，按 x 落在哪段算哪段
        if (rOpenSeg[0].right > rOpenSeg[0].left && y >= rOpenSeg[0].top - 6 && y <= rOpenSeg[0].bottom + 6) {
            for (int i = 0; i < 2; ++i)
                if (x >= rOpenSeg[i].left && x <= rOpenSeg[i].right)
                    return i ? kOpenIndep : kOpenLocate;
            return kOpenLocate;
        }
        for (int i = 0; i < 18; ++i)
            if (band(rTog[i], 8))
                return kTog0 + i;
        if (band(rPollField, 10))
            return kPollSeconds;
        if (band(rRenderField, 10))
            return kRenderMs; // 禁用时仍出说明（解释为何禁用）
        if (band(rGpuRealtime, 10))
            return kGpuRealtime;
        if (band(rCardAvatarBtn, 10))
            return kCardAvatarBtn;
        if (band(rAutoAdv, 10))
            return kAutostart;
        for (int i = 0; i < kSlideCount; ++i)
            if (band(rSlideRow[i], 2))
                return kSliderRadius + i;
        if (band(rMyNamesCard, 2))
            return kMyNamesField;
        return kNone;
    }
    // 设置页：按行判断，一行就是一个选项
    if (x >= left && x <= rightEdge) {
        // 「通知模式」标题行（只出说明，不响应点击）
        if (band(rTitleMode, 2))
            return kTitleMode;
        // 「通知模式」四段按钮所在的一行
        if (y >= rMode[0].top - 4 && y <= rMode[0].bottom + 4) {
            for (int i = 0; i < 4; ++i)
                if (InRect(rMode[i], x, y))
                    return kRowCard + i;
            return kRowCard;
        }
        if (band(rSec, 10))
            return kSeconds;
        if (band(rCards, 10))
            return kCardsField;
        if (band(rMyNamesCard, 2))
            return kMyNamesField;
        if (band(rTog[3], 12))
            return kTog0 + 3;
        // 「主题模式」标题行
        if (band(rTitleTheme, 2))
            return kTitleTheme;
        // 「主题模式」四段按钮所在的一行
        if (y >= rSeg[0].top - 4 && y <= rSeg[0].bottom + 4) {
            for (int i = 0; i < 4; ++i)
                if (InRect(rSeg[i], x, y))
                    return kSegLight + i;
            return kSegLight;
        }
        // 「弹出样式」标签与按钮行（标签只出说明；按钮点击走 HitTest，悬停也出说明）
        if (band(rTitlePopup, 2))
            return kTitlePopup;
        if (y >= rPopup[0].top - 4 && y <= rPopup[0].bottom + 4) {
            for (int i = 0; i < 2; ++i)
                if (x >= rPopup[i].left && x <= rPopup[i].right)
                    return kPopupFlat + i;
            return kPopupFlat;
        }
    }
    return kNone;
}

D2D1_RECT_F Panel::RectOfHit(int hit) const
{
    // 滑块组先判：它的下标紧跟在分段控件后面，容易被下面的区间判断按数值吞掉
    // （表现为圆角行的说明浮层没有锚点、整块不显示）。
    if (const int si = SliderIndex(hit); si >= 0)
        return rSlideRow[size_t(si)];
    if (hit >= kSliderVal0 && hit <= kSliderVal0 + 5)
        return rSlideVal[hit - kSliderVal0];
    if ((mode == kMuted || mode == kWatched || mode == kContent || mode == kProcs || mode == kAvatars) &&
        hit >= kMuteRow0 &&
        hit < kMuteRow0 + (mode == kAvatars ? avatarRows_ : MuteRowsOf(mode))) {
        if (rMuteRow.empty())
            return rMuteCard;
        const int i = std::clamp(hit - kMuteRow0, 0, int(rMuteRow.size()) - 1);
        return rMuteRow[size_t(i)];
    }
    if (hit >= kTog0 && hit < kTog0 + 17)
        return rTog[hit - kTog0];
    if (hit == kOpenLocate || hit == kOpenIndep)
        return rOpenSeg[hit == kOpenIndep];
    if (hit >= kCorner0 && hit < kCorner0 + 6)
        return rCorner[hit - kCorner0];
    if (hit >= kTab0 && hit < kTab0 + kTabCount)
        return rTab[hit - kTab0];
    if (hit >= kListSeg0 && hit < kListSeg0 + 3)
        return rListSeg[hit - kListSeg0];
    // 「来源」页的行区间：行 / 行首头像 / 行尾 × 都锚到所在行，进程名 × 锚到标签
    if (mode == kSources) {
        auto rowRect = [&](int off) -> D2D1_RECT_F {
            if (rSourceRow.empty())
                return rSourceCard;
            return rSourceRow[std::clamp(off, 0, int(rSourceRow.size()) - 1)];
        };
        if (hit >= kSourceRow0 && hit < kSourceRow0 + kSourceVisible)
            return rowRect(hit - kSourceRow0);
        if (hit >= kSourceAvatar0 && hit < kSourceAvatar0 + kSourceVisible)
            return rowRect(hit - kSourceAvatar0);
        if (hit >= kSourceRowX0 && hit < kSourceRowX0 + kSourceVisible)
            return rowRect(hit - kSourceRowX0);
        // 行内「显示通知」勾选框：同样锚到所在行
        if (hit >= kSourceNotif0 && hit < kSourceNotif0 + kSourceVisible)
            return rowRect(hit - kSourceNotif0);
        if (hit >= kSourceChipX0 && hit < kSourceChipX0 + kProcChipMax) {
            if (rProcChip.empty())
                return rSourceCard;
            return rProcChip[std::clamp(hit - kSourceChipX0, 0, int(rProcChip.size()) - 1)];
        }
        if (hit == kSourceProcField || hit == kSourceProcAdd)
            return rSourceProcBox;
    }
    switch (hit) {
    case kDashSettings: return rDashSettings;
    case kDashStats: return rDashStats;
    case kDashStart: return rDashStart;
    case kDashStop: return rDashStop;
    case kDashLaunch: return rDashLaunch;
    case kDailyRange: return rDailyRange[0];
    case kDailyRange + 1: return rDailyRange[1];
    case kDailyRange + 2: return rDailyRange[2];
    case kDailyRange + 3: return rDailyRange[3];
    case kDailyRange + 4: return rDailyRange[4];
    case kDailyRange + 5: return rDailyRange[5];
    case kDailyRange + 6: return rDailyRange[6];
    case kDailyView0: return rDailyView[0];
    case kDailyView0 + 1: return rDailyView[1];
    case kDailyView0 + 2: return rDailyView[2];
    case kHeatRecv: return rHeatSeg[0];
    case kHeatNotify: return rHeatSeg[1];
    case kHeatPrevMon: return rHeatPrev;
    case kHeatThisMon: return rHeatThisMon;
    case kHeatNextMon: return rHeatNext;
    case kHeatMonPrevYear: return rHeatMonPrevYear;
    case kHeatMonNextYear: return rHeatMonNextYear;
    case kCalPrev: return rCalPrev;
    case kCalNext: return rCalNext;
    case kCalOk: return rCalOk;
    case kCalCancel: return rCalCancel;
    case kClose: return rClose;
    case kRowCard:
    case kRowToast:
    case kRowMac:
    case kRowCustom: return rMode[hit - kRowCard];
    case kTitleMode: return rTitleMode;
    case kTitleTheme: return rTitleTheme;
    case kTitlePopup: return rTitlePopup;
    case kPopupFlat:
    case kPopupStack: return D2D1::RectF(rPopup[0].left, rPopup[0].top, rPopup[1].right, rPopup[0].bottom);
    case kTest: return rTest;
    case kCustomPos: return rCustomPos;
    case kSeconds: return rSec;
    case kPollSeconds: return rPollField;
    case kRenderMs: return rRenderField;
    case kSegLight:
    case kSegDark:
    case kSegAuto:
    case kSegAdaptive: return D2D1::RectF(rSeg[0].left, rSeg[0].top, rSeg[3].right, rSeg[3].bottom);
    case kAutostart: return rAutoAdv;
    case kCardAvatarBtn: return rCardAvatarBtn;
    case kGpuRealtime: return rGpuRealtime;
    case kOpenLog: return rOpenLog;
    case kCheckUpdate: return rCheckUpdate;
    case kGitHubLink: return rGitHubLink;
    case kDonateRankBtn: return rDonateRank;
    case kDonateLink: return rDonateLink;
    case kMore: return rMore;
    case kBack: return rBack;
    case kCardsField: return rCards;
    case kMuteNav: return rMuteHit;
    case kWatchNav: return rWatchHit;
    case kAvatarNav: return rAvatarHit;
    case kMuteField: return rKwCard;
    case kAddKeyword: return rKwBtn;
    case kSearch: return rSearchBtn;
    case kMuteCountField: return rCountCard;
    case kCountRefresh: return rCountRefresh;
    case kWatchOnly: return rWatchOnly;
    case kMyNamesField: return rMyNamesCard;
    case kSourceDetect: return rSourceDetect;
    case kSourceTest: return rSourceTest;
    case kSourceProcPrev: return rSourceProcPrev;
    case kSourceProcNext: return rSourceProcNext;
    case kSourcePos0 + 0:
    case kSourcePos0 + 1:
    case kSourcePos0 + 2:
    case kSourcePos0 + 3:
        return rNamePos[hit - kSourcePos0];
    case kSourceField: return rSourceField;
    case kSourcePickImage: return rSourcePickImage;
    case kSourceDelete: return rSourceDelete;
    default: return D2D1::RectF(16, 56, float(W - 16), 56);
    }
}

void Panel::Text(const std::wstring& text, float x, float y, float w, float h, IDWriteTextFormat* fmt, ID2D1Brush* brush,
                 DWRITE_TEXT_ALIGNMENT align)
{
    if (!fmt || text.empty())
        return;
    fmt->SetTextAlignment(align);
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwrite->CreateTextLayout(text.c_str(), UINT(text.size()), fmt, w, h, layout.GetAddressOf())) || !layout)
        return;
    rt->DrawTextLayout(D2D1::Point2F(x, y), layout.Get(), brush);
}

// 单行 + 省略号：会话名可能很长，不能让字被硬切一半。
void Panel::TextClipped(const std::wstring& text, float x, float y, float w, float h, IDWriteTextFormat* fmt,
                        ID2D1Brush* brush)
{
    if (!fmt || text.empty() || w <= 0)
        return;
    fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwrite->CreateTextLayout(text.c_str(), UINT(text.size()), fmt, w, h, layout.GetAddressOf())) || !layout)
        return;
    ComPtr<IDWriteInlineObject> sign;
    dwrite->CreateEllipsisTrimmingSign(fmt, sign.GetAddressOf());
    DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    layout->SetTrimming(&trimming, sign.Get());
    rt->DrawTextLayout(D2D1::Point2F(x, y), layout.Get(), brush);
}

ID2D1Bitmap* Panel::LoadIcon()
{
    if (iconTried)
        return icon.Get();
    iconTried = true;
    if (!wic || !rt)
        return nullptr;

    HINSTANCE inst = GetModuleHandleW(nullptr);
    HICON hicon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON, 128, 128, LR_DEFAULTCOLOR);
    if (!hicon)
        hicon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE);
    if (!hicon) {
        Log(L"panel: 图标资源缺失");
        return nullptr;
    }

    ICONINFO ii{};
    if (GetIconInfo(hicon, &ii)) {
        ComPtr<IWICBitmap> wicbmp;
        if (ii.hbmColor &&
            SUCCEEDED(wic->CreateBitmapFromHBITMAP(ii.hbmColor, nullptr, WICBitmapUseAlpha, wicbmp.GetAddressOf())) && wicbmp) {
            // D2D 只吃预乘 BGRA，必须先过格式转换。
            ComPtr<IWICFormatConverter> converter;
            if (SUCCEEDED(wic->CreateFormatConverter(converter.GetAddressOf())) && converter &&
                SUCCEEDED(converter->Initialize(wicbmp.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                                WICBitmapPaletteTypeCustom))) {
                const D2D1_BITMAP_PROPERTIES props =
                    D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                rt->CreateBitmapFromWicBitmap(converter.Get(), &props, icon.GetAddressOf());
            }
        }
        if (ii.hbmColor)
            DeleteObject(ii.hbmColor);
        if (ii.hbmMask)
            DeleteObject(ii.hbmMask);
    }
    DestroyIcon(hicon);
    return icon.Get();
}

void Panel::DrawIcon(float x, float y, float size, const Palette& p)
{
    if (ID2D1Bitmap* bmp = LoadIcon()) {
        rt->DrawBitmap(bmp, D2D1::RectF(x, y, x + size, y + size), 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        return;
    }
    // 兜底：图标读不到时用主题色圆角块占位
    ComPtr<ID2D1SolidColorBrush> bg;
    rt->CreateSolidColorBrush(p.accent, bg.GetAddressOf());
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, y, x + size, y + size), size * 0.22f, size * 0.22f), bg.Get());
}

void Panel::DrawRadio(float x, float y, const std::wstring& label, bool on, bool hovered, const Palette& p)
{
    ComPtr<ID2D1SolidColorBrush> accent, sub, text, hoverBrush;
    rt->CreateSolidColorBrush(p.accent, accent.GetAddressOf());
    rt->CreateSolidColorBrush(p.sub, sub.GetAddressOf());
    rt->CreateSolidColorBrush(p.text, text.GetAddressOf());
    rt->CreateSolidColorBrush(p.hover, hoverBrush.GetAddressOf());
    if (hovered)
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x - 2, y - 10, x + 148, y + 10), 4, 4), hoverBrush.Get());

    const float r = 6; // 圆点压小一号，文字才能贴到卡片左边距、和下面各行对齐
    if (on) {
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + r, y), r, r), accent.Get());
        ComPtr<ID2D1SolidColorBrush> white;
        rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f), white.GetAddressOf());
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + r, y), 2.4f, 2.4f), white.Get());
    } else {
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(x + r, y), r - 0.6f, r - 0.6f), sub.Get(), 1.4f);
    }
    Text(label, x + 16, y - 9, 220, 18, fRadio.Get(), text.Get());
}

void Panel::DrawToggle(float x, float y, bool on, const Palette& p, ID2D1Brush* trackOff)
{
    const float w = kTogW, h = kTogH;
    ComPtr<ID2D1SolidColorBrush> accent, knob;
    rt->CreateSolidColorBrush(p.accent, accent.GetAddressOf());
    rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f), knob.GetAddressOf());
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, y - h / 2, x + w, y + h / 2), h / 2, h / 2),
                             on ? static_cast<ID2D1Brush*>(accent.Get()) : trackOff);
    const float kx = on ? x + w - h / 2 - 2 : x + h / 2 + 2;
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, y), h / 2 - 3, h / 2 - 3), knob.Get());
}

// 左侧 Tab 图标：全部用线条现画，不依赖图片资源，颜色跟着文字走（选中=主题色、悬停=正文色）
// 0 样式 = 三条滑杆  1 规则 = 方框打勾  2 名单 = 圆点 + 条目  3 头像 = 人像
// 4 通知 = 通知卡（一条 toast：卡片 + 标题行 + 正文行）  5 来源 = 窗口带点（微信实例 + 已识别标记）
// bg 是当前 Tab 胶囊的底色，只有「来源」的角标要拿它挖出边线外的空隙，别的图标不用
void Panel::DrawTabIcon(int kind, float cx, float cy, ID2D1Brush* brush, ID2D1Brush* bg)
{
    const float w = 1.5f;
    if (kind == 0) {
        const float ys[3] = {cy - 6, cy, cy + 6};
        const float knob[3] = {cx - 3, cx + 4, cx - 1};
        for (int i = 0; i < 3; ++i) {
            rt->DrawLine(D2D1::Point2F(cx - 8, ys[i]), D2D1::Point2F(cx + 8, ys[i]), brush, w);
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knob[i], ys[i]), 2.6f, 2.6f), brush);
        }
    } else if (kind == 1) {
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 8, cy - 8, cx + 8, cy + 8), 4, 4), brush, 1.4f);
        rt->DrawLine(D2D1::Point2F(cx - 4.2f, cy + 0.4f), D2D1::Point2F(cx - 1.0f, cy + 3.6f), brush, 1.7f);
        rt->DrawLine(D2D1::Point2F(cx - 1.0f, cy + 3.6f), D2D1::Point2F(cx + 4.6f, cy - 3.6f), brush, 1.7f);
    } else if (kind == 2) {
        for (int i = 0; i < 3; ++i) {
            const float y = cy - 6 + i * 6;
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - 6.5f, y), 1.3f, 1.3f), brush);
            rt->DrawLine(D2D1::Point2F(cx - 3.0f, y), D2D1::Point2F(cx + 8, y), brush, w);
        }
    } else if (kind == 3) {
        // 人像：圆头 + 肩部半圆（路径弧线，Open 图元只描边）
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy - 4.4f), 3.3f, 3.3f), brush, w);
        ComPtr<ID2D1PathGeometry> g;
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(d2d->CreatePathGeometry(g.GetAddressOf())) && SUCCEEDED(g->Open(sink.GetAddressOf()))) {
            sink->BeginFigure(D2D1::Point2F(cx - 7, cy + 8), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(cx + 7, cy + 8), D2D1::SizeF(7, 7), 0,
                                          D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            if (SUCCEEDED(sink->Close()))
                rt->DrawGeometry(g.Get(), brush, w);
        }
    } else if (kind == 4) {
        // 通知：一条通知卡的轮廓 —— 圆角卡 + 标题行 + 正文行（和软件产出的 toast 同形）
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 7.5f, cy - 6.2f, cx + 7.5f, cy + 6.2f), 3, 3),
                                 brush, 1.5f);
        rt->DrawLine(D2D1::Point2F(cx - 4.2f, cy - 2.4f), D2D1::Point2F(cx + 4.2f, cy - 2.4f), brush, w);
        rt->DrawLine(D2D1::Point2F(cx - 4.2f, cy + 2.0f), D2D1::Point2F(cx + 0.4f, cy + 2.0f), brush, w);
    } else if (kind == 5) {
        // 来源：一个微信窗口 + 右上角标记点（这个点是「已识别/已挂名」的角标）
        // 点压在边框角上，先用胶囊底色挖一圈空隙（halo），否则 16px 下点和框线糊成一团
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 7.5f, cy - 6.2f, cx + 7.5f, cy + 6.2f), 3, 3),
                                 brush, 1.5f);
        if (bg)
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 6.6f, cy - 5.8f), 2.9f, 2.9f), bg);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 6.6f, cy - 5.8f), 1.8f, 1.8f), brush);
    } else if (kind == 6) {
        // 关于：圆圈 + i
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 7.5f, 7.5f), brush, w);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy - 3.6f), 1.2f, 1.2f), brush);
        rt->DrawLine(D2D1::Point2F(cx, cy - 1.0f), D2D1::Point2F(cx, cy + 4.4f), brush, w);
    } else {
        // 备用：锁
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 6, cy - 1.5f, cx + 6, cy + 8), 2.5f, 2.5f), brush,
                                 1.4f);
        rt->DrawLine(D2D1::Point2F(cx - 3.4f, cy - 1.5f), D2D1::Point2F(cx - 3.4f, cy - 5.4f), brush, 1.4f);
        rt->DrawLine(D2D1::Point2F(cx - 3.4f, cy - 5.4f), D2D1::Point2F(cx + 3.4f, cy - 5.4f), brush, 1.4f);
        rt->DrawLine(D2D1::Point2F(cx + 3.4f, cy - 5.4f), D2D1::Point2F(cx + 3.4f, cy - 1.5f), brush, 1.4f);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy + 2.2f), 1.2f, 1.2f), brush);
        rt->DrawLine(D2D1::Point2F(cx, cy + 3.2f), D2D1::Point2F(cx, cy + 5.4f), brush, 1.2f);
    }
}

// Win11 复选框：勾上 = 主题色实心 + 白勾。
void Panel::DrawCheck(float x, float y, bool on, const Palette& p)
{
    const float size = 18;
    const D2D1_RECT_F r = D2D1::RectF(x, y - size / 2, x + size, y + size / 2);
    ComPtr<ID2D1SolidColorBrush> accent, outline, check;
    rt->CreateSolidColorBrush(p.accent, accent.GetAddressOf());
    rt->CreateSolidColorBrush(on ? p.accent : p.sub, outline.GetAddressOf());
    rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f), check.GetAddressOf());
    if (on) {
        rt->FillRoundedRectangle(D2D1::RoundedRect(r, 4, 4), accent.Get());
        rt->DrawLine(D2D1::Point2F(x + 4.4f, y + 0.2f), D2D1::Point2F(x + 7.6f, y + 3.4f), check.Get(), 1.7f);
        rt->DrawLine(D2D1::Point2F(x + 7.6f, y + 3.4f), D2D1::Point2F(x + 13.4f, y - 3.6f), check.Get(), 1.7f);
    } else {
        rt->DrawRoundedRectangle(D2D1::RoundedRect(r, 4, 4), outline.Get(), 1.4f);
    }
}

void Panel::Paint()
{
    if (!rt) {
        const D2D1_SIZE_U px = D2D1::SizeU(UINT(W * s), UINT(H * s));
        const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_UNKNOWN, D2D1_ALPHA_MODE_UNKNOWN), 96, 96);
        if (FAILED(d2d->CreateHwndRenderTarget(props, D2D1::HwndRenderTargetProperties(hwnd, px), rt.GetAddressOf())) || !rt)
            return;
        // 渲染目标重建后，旧目标创建的位图全部失效（画它们 EndDraw 会报
        // D2DERR_WRONG_RESOURCE_DOMAIN，整帧被丢弃 → 页面停在上一帧不刷新）。
        // 头像缩略图缓存和图标都要跟着清，绘制时按需重新加载。
        avatarBmps_.clear();
        icon.Reset();
        iconTried = false;
        donateBmp_.Reset();
        supporterBmp_.Reset();
        supporterBmpSize_ = 0;
        for (auto& c : crownBmp_) c.Reset();
        std::fill(std::begin(crownBmpWidth_), std::end(crownBmpWidth_), 0);
        for (int i = 0; i < 9; ++i) {
            donorBmp_[i].Reset();
            donorBmpSize_[i] = 0;
            donorBmpFile_[i].clear();
        }
    }

    const Palette p = dark ? DarkPalette() : LightPalette();
    rt->BeginDraw();
    rt->SetTransform(D2D1::Matrix3x2F::Scale(s, s));
    rt->Clear(p.bg);

    ComPtr<ID2D1SolidColorBrush> text, sub, card, border, accent, ctrlBg, ctrlSel, hoverBrush;
    rt->CreateSolidColorBrush(p.text, text.GetAddressOf());
    rt->CreateSolidColorBrush(p.sub, sub.GetAddressOf());
    rt->CreateSolidColorBrush(p.card, card.GetAddressOf());
    rt->CreateSolidColorBrush(p.border, border.GetAddressOf());
    rt->CreateSolidColorBrush(p.accent, accent.GetAddressOf());
    rt->CreateSolidColorBrush(p.ctrlBg, ctrlBg.GetAddressOf());
    rt->CreateSolidColorBrush(p.ctrlSel, ctrlSel.GetAddressOf());
    rt->CreateSolidColorBrush(p.hover, hoverBrush.GetAddressOf());

    const float pad = 16;

    // 标题栏：只有独立入口的进程页还画返回箭头；v2.0 的四个 Tab 页由 Tab 栏导航
    if (mode == kProcs) {
        if (hover == kBack)
            rt->FillRoundedRectangle(D2D1::RoundedRect(rBack, 8, 8), hoverBrush.Get());
        ComPtr<ID2D1SolidColorBrush> chev;
        rt->CreateSolidColorBrush(hover == kBack ? p.text : p.sub, chev.GetAddressOf());
        const float cx = (rBack.left + rBack.right) / 2, cy = (rBack.top + rBack.bottom) / 2;
        rt->DrawLine(D2D1::Point2F(cx + 2.5f, cy - 5), D2D1::Point2F(cx - 1.5f, cy), chev.Get(), 1.6f);
        rt->DrawLine(D2D1::Point2F(cx - 1.5f, cy), D2D1::Point2F(cx + 2.5f, cy + 5), chev.Get(), 1.6f);
        const wchar_t* title = nullptr;
        TitleOf(mode, title);
        Text(title, pad + 26, pad + 3, 200, 28, fTitle.Get(), text.Get());
    } else {
        DrawIcon(pad, pad + 1, 32, p);
        const wchar_t* title = nullptr;
        TitleOf(mode, title);
        Text(title, pad + 44, pad + 3, 200, 28, fTitle.Get(), text.Get());
    }

    // v2.1 左侧竖排 Tab：一整条白底 rail + 选中/悬停 pill + 图标 + 文字（顺序见 kTabLabels）
    if (tabbed()) {
        const int cur = TabIndexOf(mode);
        const D2D1_RECT_F rail = D2D1::RectF(rTab[0].left - 8, rTab[0].top - 8, rTab[kTabCount - 1].right + 8,
                                             rTab[kTabCount - 1].bottom + 8);
        rt->FillRoundedRectangle(D2D1::RoundedRect(rail, 10, 10), card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(rail, 10, 10), border.Get(), 1.0f);
        for (int i = 0; i < kTabCount; ++i) {
            const bool sel = i == cur, hot = hover == kTab0 + i;
            if (sel)
                rt->FillRoundedRectangle(D2D1::RoundedRect(rTab[i], 8, 8), dark ? ctrlSel.Get() : ctrlBg.Get());
            else if (hot)
                rt->FillRoundedRectangle(D2D1::RoundedRect(rTab[i], 8, 8), hoverBrush.Get());
            ComPtr<ID2D1SolidColorBrush> fg;
            rt->CreateSolidColorBrush(sel ? p.accent : (hot ? p.text : p.sub), fg.GetAddressOf());
            const float cy = (rTab[i].top + rTab[i].bottom) / 2;
            // 胶囊底色：选中/悬停各有一层填充，其余情况就是 rail 的卡片色（角标挖空隙要用）
            ID2D1Brush* pillBg = sel ? (dark ? ctrlSel.Get() : ctrlBg.Get())
                                     : (hot ? static_cast<ID2D1Brush*>(hoverBrush.Get())
                                            : static_cast<ID2D1Brush*>(card.Get()));
            DrawTabIcon(kTabIcons[i], rTab[i].left + 18, cy, fg.Get(), pillBg);
            Text(kTabLabels[i], rTab[i].left + 34, cy - 10, rTab[i].right - rTab[i].left - 38, 20, fBody.Get(),
                 fg.Get());
        }
    }

    // 关闭按钮
    if (hover == kClose) {
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(rClose.left, rClose.top, rClose.right, rClose.bottom), 8, 8),
                                 hoverBrush.Get());
    }
    {
        ComPtr<ID2D1SolidColorBrush> x;
        rt->CreateSolidColorBrush(hover == kClose ? p.text : p.sub, x.GetAddressOf());
        const float cx = (rClose.left + rClose.right) / 2, cy = (rClose.top + rClose.bottom) / 2;
        rt->DrawLine(D2D1::Point2F(cx - 5, cy - 5), D2D1::Point2F(cx + 5, cy + 5), x.Get(), 1.4f);
        rt->DrawLine(D2D1::Point2F(cx + 5, cy - 5), D2D1::Point2F(cx - 5, cy + 5), x.Get(), 1.4f);
    }

    if (mode == kDashboard) {
        // 状态卡：绿色/红色圆点 + 运行中/已停止 + 三项统计（英文状态徽标已按用户要求删除）
        DashboardState ds;
        if (g_dashboardProvider)
            ds = g_dashboardProvider();
        rt->FillRoundedRectangle(D2D1::RoundedRect(rDashStatus, 10, 10), card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(rDashStatus, 10, 10), border.Get(), 1.0f);
        {
            const float dotX = rDashStatus.left + 22, dotY = rDashStatus.top + 32;
            ComPtr<ID2D1SolidColorBrush> dot;
            rt->CreateSolidColorBrush(ds.running ? D2D1::ColorF(0.20f, 0.72f, 0.42f) : D2D1::ColorF(0.88f, 0.32f, 0.30f),
                                      dot.GetAddressOf());
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dotX, dotY), 5, 5), dot.Get());
            Text(ds.running ? L"运行中" : L"已停止", rDashStatus.left + 36, rDashStatus.top + 18, 180, 28, fTitle.Get(),
                 text.Get());
            // 右上角「消息统计」按钮
            rt->FillRoundedRectangle(D2D1::RoundedRect(rDashStats, 8, 8),
                                     hover == kDashStats ? hoverBrush.Get() : ctrlBg.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rDashStats, 8, 8), border.Get(), 1.0f);
            Text(L"消息统计", rDashStats.left, rDashStats.top, rDashStats.right - rDashStats.left,
                 rDashStats.bottom - rDashStats.top, fBody.Get(),
                 hover == kDashStats ? text.Get() : sub.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
        }
        // 四项统计：横向四等分（总消息/总通知消息 | 今日总消息/今日通知消息）
        {
            const float colW = (rDashStatus.right - rDashStatus.left - 32) / 4;
            const wchar_t* labels[4] = {L"总消息", L"总通知消息", L"今日总消息", L"今日通知消息"};
            std::wstring vals[4] = {std::to_wstring(ds.totalMsgs), std::to_wstring(ds.total),
                                    std::to_wstring(ds.todayMsgs), std::to_wstring(ds.today)};
            for (int i = 0; i < 4; ++i) {
                const float x = rDashStatus.left + 16 + colW * i;
                Text(vals[i], x, rDashStatus.top + 70, colW - 4, 40, fStatNum.Get(), text.Get(),
                     DWRITE_TEXT_ALIGNMENT_CENTER);
                Text(labels[i], x, rDashStatus.top + 112, colW - 4, 20, fSmall.Get(), sub.Get(),
                     DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }

        // 控制卡片（「控制中心」标题已按用户要求删除，按钮上移占位）
        rt->FillRoundedRectangle(D2D1::RoundedRect(rDashCtrl, 10, 10), card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(rDashCtrl, 10, 10), border.Get(), 1.0f);
        // 通知开关：同「平铺展开 / 堆叠翻页」的分段样式，底色一整块，当前态高亮 + 绿字
        {
            const D2D1_RECT_F all = D2D1::RectF(rDashStart.left, rDashStart.top, rDashStop.right, rDashStop.bottom);
            rt->FillRoundedRectangle(D2D1::RoundedRect(all, 8, 8), ctrlBg.Get());
            const wchar_t* labels[2] = {L"启动通知", L"停止通知"};
            const D2D1_RECT_F* cells[2] = {&rDashStart, &rDashStop};
            const int hits[2] = {kDashStart, kDashStop};
            for (int i = 0; i < 2; ++i) {
                const bool on = i ? !ds.running : ds.running;
                if (on) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(*cells[i], 8, 8), ctrlSel.Get());
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(*cells[i], 8, 8), border.Get(), 1.0f);
                }
                ComPtr<ID2D1SolidColorBrush> fg;
                rt->CreateSolidColorBrush(on ? p.accent : (hover == hits[i] ? p.text : p.sub), fg.GetAddressOf());
                Text(labels[i], cells[i]->left, cells[i]->top, cells[i]->right - cells[i]->left,
                     cells[i]->bottom - cells[i]->top, fBody.Get(), fg.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }
        auto dashBtn = [&](const D2D1_RECT_F& r, const wchar_t* label, bool primary, bool hot) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(r, 8, 8), primary ? ctrlSel.Get() : (hot ? hoverBrush.Get() : card.Get()));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(r, 8, 8), border.Get(), 1.0f);
            Text(label, r.left, r.top, r.right - r.left, r.bottom - r.top, fBody.Get(),
                 primary ? text.Get() : (hot ? text.Get() : sub.Get()), DWRITE_TEXT_ALIGNMENT_CENTER);
        };
        dashBtn(rDashLaunch, L"启动微信", false, hover == kDashLaunch);
        dashBtn(rDashSettings, L"打开设置", false, hover == kDashSettings);
    } else if (mode == kDailyStats) {
        // ===== 每日消息统计：分段视图按钮 + 图表 =====
        // 顶部 3 个视图按钮：参考图分段风格——整块灰底，选中格白底+绿字，未选中灰底灰字
        {
            const D2D1_RECT_F segAll = D2D1::RectF(rDailyView[0].left, rDailyView[0].top,
                                                   rDailyView[2].right, rDailyView[2].bottom);
            rt->FillRoundedRectangle(D2D1::RoundedRect(segAll, 9, 9), ctrlBg.Get());
            const wchar_t* viewLabels[3] = {L"柱状图", L"趋势图", L"热力图"};
            for (int i = 0; i < 3; ++i) {
                const bool on = i == dailyView_;
                if (on) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(rDailyView[i], 8, 8), ctrlSel.Get());
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(rDailyView[i], 8, 8), border.Get(), 1.0f);
                }
                ComPtr<ID2D1SolidColorBrush> fg;
                rt->CreateSolidColorBrush(on ? p.accent : (hover == kDailyView0 + i ? p.text : p.sub), fg.GetAddressOf());
                Text(viewLabels[i], rDailyView[i].left, rDailyView[i].top, rDailyView[i].right - rDailyView[i].left,
                     rDailyView[i].bottom - rDailyView[i].top, fBody.Get(), fg.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }
        // 第二行：热力图 → 收到/通知 分段（参考图风格）+ ‹ › 切月；柱状/趋势 → 5 个时间范围按钮
        if (dailyView_ == 2) {
            // 初始化热力图当前月为今天
            if (heatYear_ == 0 || heatMon_ == 0) {
                const std::wstring today = wcn::TodayString();
                heatYear_ = _wtoi(today.substr(0, 4).c_str());
                heatMon_ = _wtoi(today.substr(5, 2).c_str());
            }
            const D2D1_RECT_F metricAll = D2D1::RectF(rHeatSeg[0].left, rHeatSeg[0].top,
                                                      rHeatSeg[1].right, rHeatSeg[1].bottom);
            rt->FillRoundedRectangle(D2D1::RoundedRect(metricAll, 8, 8), ctrlBg.Get());
            const wchar_t* metricLabels[2] = {L"读到", L"通知"};
            const int metricHits[2] = {kHeatRecv, kHeatNotify};
            for (int i = 0; i < 2; ++i) {
                const bool on = i == heatMetric_;
                if (on) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(rHeatSeg[i], 7, 7), ctrlSel.Get());
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(rHeatSeg[i], 7, 7), border.Get(), 1.0f);
                }
                ComPtr<ID2D1SolidColorBrush> fg;
                rt->CreateSolidColorBrush(on ? p.accent : (hover == metricHits[i] ? p.text : p.sub), fg.GetAddressOf());
                Text(metricLabels[i], rHeatSeg[i].left, rHeatSeg[i].top, rHeatSeg[i].right - rHeatSeg[i].left,
                     rHeatSeg[i].bottom - rHeatSeg[i].top, fBody.Get(), fg.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
            }
            auto navBtn = [&](const D2D1_RECT_F& r, int hit, const wchar_t* label, IDWriteTextFormat* fmt = nullptr) {
                const bool hot = hover == hit;
                rt->FillRoundedRectangle(D2D1::RoundedRect(r, 7, 7), hot ? hoverBrush.Get() : ctrlBg.Get());
                ComPtr<ID2D1SolidColorBrush> fg;
                rt->CreateSolidColorBrush(hot ? p.accent : p.sub, fg.GetAddressOf());
                Text(label, r.left, r.top, r.right - r.left, r.bottom - r.top, fmt ? fmt : fBody.Get(), fg.Get(),
                     DWRITE_TEXT_ALIGNMENT_CENTER);
            };
            navBtn(rHeatPrev, kHeatPrevMon, L"<");
            wchar_t monLabel[32]; swprintf_s(monLabel, L"%02d年%02d月", heatYear_ % 100, heatMon_);
            navBtn(rHeatThisMon, kHeatThisMon, monLabel, fSmall.Get());
            navBtn(rHeatNext, kHeatNextMon, L">");
        } else {
            // 5 个时间范围按钮（实时/日已删）：保持独立胶囊样式
            for (int i = 0; i < 5; ++i) {
                const bool on = kRangeBtnR[i] == dailyRange_;
                if (on) rt->FillRoundedRectangle(D2D1::RoundedRect(rDailyRange[i], 7, 7), ctrlSel.Get());
                else if (hover == kDailyRange + i) rt->FillRoundedRectangle(D2D1::RoundedRect(rDailyRange[i], 7, 7), hoverBrush.Get());
                else rt->FillRoundedRectangle(D2D1::RoundedRect(rDailyRange[i], 7, 7), ctrlBg.Get());
                Text(kRangeBtnLabel[i], rDailyRange[i].left, rDailyRange[i].top, rDailyRange[i].right - rDailyRange[i].left,
                     rDailyRange[i].bottom - rDailyRange[i].top, fSmall.Get(), on ? accent.Get() : sub.Get(),
                     DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }

        // 数据区间（未初始化时按当前 dailyRange_ 推算；默认近 7 天，不再是实时/单日）
        if (dailyFrom_.empty() || dailyTo_.empty()) {
            const std::wstring today = wcn::TodayString();
            if (dailyRange_ == 1) { dailyFrom_ = wcn::DateAdd(today, -6); dailyTo_ = today; }
            else if (dailyRange_ == 2) { dailyFrom_ = wcn::DateAdd(today, -29); dailyTo_ = today; }
            else { dailyFrom_ = dailyTo_ = today; }
        }
        const std::vector<wcn::DailyPoint> pts = wcn::RangePoints(dailyFrom_, dailyTo_);
        chartHot_.clear(); // 每次 Paint 重建 hover 命中缓存
        // 热力图按月取数：当前显示月份的每一天（含无数据的空白天）
        std::vector<wcn::DailyPoint> heatPts;
        if (dailyView_ == 2) {
            wchar_t mb[32];
            swprintf_s(mb, L"%04d-%02d-01", heatYear_, heatMon_);
            const std::wstring mfirst = mb;
            heatPts = wcn::RangePoints(mfirst, wcn::MonthEnd(mfirst));
        }

        // 图表卡
        rt->FillRoundedRectangle(D2D1::RoundedRect(rDailyChart, 10, 10), card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(rDailyChart, 10, 10), border.Get(), 1.0f);

        // 双数据配色：收到=绿色(accent)，处理=蓝色
        ComPtr<ID2D1SolidColorBrush> legendRecv, legendDone;
        rt->CreateSolidColorBrush(p.accent, legendRecv.GetAddressOf());
        rt->CreateSolidColorBrush(D2D1::ColorF(0x2F/255.0f, 0x80/255.0f, 0xED/255.0f), legendDone.GetAddressOf());

        // 图例（收到 / 通知）：显示筛选时间内的合计数（柱状/趋势=区间合计，热力图=所选月份合计）
        {
            unsigned long long lastR = 0, lastD = 0;
            if (dailyView_ == 2) {
                for (const auto& d : heatPts) { lastR += d.received; lastD += d.delivered; }
            } else {
                for (const auto& d : pts) { lastR += d.received; lastD += d.delivered; }
            }
            const float lx = rDailyChart.left + 16, ly = rDailyChart.top + 12;
            if (dailyView_ != 2) { // 热力图不显示图例（用户 2026-12-16 要求删掉红框内容）
                rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(lx, ly + 5, lx + 12, ly + 15), 3, 3), legendRecv.Get());
                Text(L"读到 " + std::to_wstring(lastR), lx + 18, ly, 92, 22, fBody.Get(), sub.Get());
                rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(lx + 120, ly + 5, lx + 132, ly + 15), 3, 3), legendDone.Get());
                Text(L"通知 " + std::to_wstring(lastD), lx + 138, ly, 92, 22, fBody.Get(), sub.Get());
            }
            // 区间说明（右上角）：热力图的月份已显示在「月」按钮里，这里不再重复
            if (dailyView_ != 2) {
                std::wstring rangeText;
                if (dailyRange_ <= 2) {
                    const wchar_t* quick[3] = {L"实时", L"近 7 天", L"近 30 天"};
                    rangeText = quick[dailyRange_];
                } else if (dailyFrom_ == dailyTo_)
                    rangeText = wcn::DateAdd(dailyFrom_, 0).substr(5);
                else
                    rangeText = dailyFrom_.substr(5) + L" ~ " + dailyTo_.substr(5);
                Text(rangeText, rDailyChart.left + 232, ly, rDailyChart.right - rDailyChart.left - 248, 22,
                     fSmall.Get(), sub.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
            }
        }

        unsigned long long mx = 1;
        for (auto& d : pts) { mx = std::max(mx, d.received); mx = std::max(mx, d.delivered); }
        const int n = int(pts.size());

        if (dailyView_ == 2) {
            // ===== 热力图：按月日历网格；收到/通知 切换指标；颜色越深表示该日越多 =====
            unsigned long long hmx = 1;
            for (const auto& d : heatPts)
                hmx = std::max(hmx, heatMetric_ ? d.delivered : d.received);
            // 本月 1 号是星期几（周一起）
            SYSTEMTIME st{};
            st.wYear = WORD(heatYear_); st.wMonth = WORD(heatMon_); st.wDay = 1;
            FILETIME ft{}; SystemTimeToFileTime(&st, &ft);
            SYSTEMTIME d1{}; FileTimeToSystemTime(&ft, &d1);
            const int dow = d1.wDayOfWeek;                  // 0=周日
            const int lead = (dow == 0) ? 6 : (dow - 1);    // 月初前面的空格
            wchar_t mb[32]; swprintf_s(mb, L"%04d-%02d-01", heatYear_, heatMon_);
            const int dim = _wtoi(wcn::MonthEnd(mb).substr(8, 2).c_str());
            const int rows = (lead + dim + 6) / 7; // 按当月实际需要：4/5/6 行
            const int cols = 7;
            const float gap = 4;
            // 格子尺寸固定按最多 6 行计算：切月时大小不跳变，网格整体垂直居中
            const float availW = rDailyChart.right - rDailyChart.left - 24;
            const float availH = rDailyChart.bottom - rDailyChart.top - 24;
            const int cellRows = 6;
            const float cell = std::min<float>((availW - gap * (cols - 1)) / cols,
                                                (availH - gap * (cellRows - 1)) / cellRows);
            const float ch = cell;
            const float gridW = cols * cell + (cols - 1) * gap;
            const float gridH = rows * ch + (rows - 1) * gap;
            const float gx = rDailyChart.left + (rDailyChart.right - rDailyChart.left - gridW) / 2;
            const float gy = rDailyChart.top + (rDailyChart.bottom - rDailyChart.top - gridH) / 2;
            // 逐格：按当月行数，非本月日期灰色，本月按指标深浅着色 + 日期数字
            const D2D1_COLOR_F metricCol = heatMetric_
                ? D2D1::ColorF(0x2F/255.0f, 0x80/255.0f, 0xED/255.0f)
                : p.accent;
            const std::wstring monKey = std::wstring(mb).substr(0, 7);
            for (int i = 0; i < rows * cols; ++i) {
                const int col = i % cols, row = i / cols;
                const float x = gx + col * (cell + gap), y = gy + row * (ch + gap);
                const std::wstring ds = wcn::DateAdd(mb, i - lead); // 该格真实日期 YYYY-MM-DD
                const int dayNum = _wtoi(ds.substr(8, 2).c_str());
                if (ds.substr(0, 7) != monKey) {
                    // 非本月：灰色底 + 灰色日期
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, y, x + cell, y + ch), 5, 5), ctrlBg.Get());
                    Text(std::to_wstring(dayNum), x, y + (ch - 18) / 2, cell, 18, fSmall.Get(), sub.Get(),
                         DWRITE_TEXT_ALIGNMENT_CENTER);
                    continue;
                }
                const unsigned long long v = heatMetric_ ? heatPts[size_t(dayNum - 1)].delivered
                                                          : heatPts[size_t(dayNum - 1)].received;
                { // hover 命中缓存：整格矩形 + 当天收到/通知
                    ChartHot h;
                    h.r = D2D1::RectF(x, y, x + cell, y + ch);
                    h.day = ds;
                    h.recv = heatPts[size_t(dayNum - 1)].received;
                    h.done = heatPts[size_t(dayNum - 1)].delivered;
                    chartHot_.push_back(std::move(h));
                }
                const float a = v ? (0.26f + 0.74f * float(v) / float(hmx)) : 0.06f;
                ComPtr<ID2D1SolidColorBrush> br;
                rt->CreateSolidColorBrush(D2D1::ColorF(metricCol.r, metricCol.g, metricCol.b, a), br.GetAddressOf());
                rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, y, x + cell, y + ch), 5, 5), br.Get());
                // 日期数字：深色底用白字，浅色底用灰色字
                ComPtr<ID2D1SolidColorBrush> fg;
                rt->CreateSolidColorBrush(a > 0.55f ? D2D1::ColorF(1, 1, 1) : p.sub, fg.GetAddressOf());
                Text(std::to_wstring(dayNum), x, y + (ch - 18) / 2, cell, 18, fSmall.Get(), fg.Get(),
                     DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        } else {
            // ===== 柱状图 / 趋势图：收到 + 处理 双数据 =====
            const float gx = rDailyChart.left + 16, gy = rDailyChart.top + 42;
            const float gw = rDailyChart.right - rDailyChart.left - 32;
            const float gh = rDailyChart.bottom - gy - 30;
            ComPtr<ID2D1SolidColorBrush> recvB, doneB, recvSoft;
            rt->CreateSolidColorBrush(p.accent, recvB.GetAddressOf());
            rt->CreateSolidColorBrush(D2D1::ColorF(0x2F/255.0f, 0x80/255.0f, 0xED/255.0f), doneB.GetAddressOf());
            rt->CreateSolidColorBrush(D2D1::ColorF(0x07/255.0f, 0xC1/255.0f, 0x60/255.0f, 0.45f), recvSoft.GetAddressOf());

            if (dailyView_ == 0) {
                // 柱状图：每天两根柱
                const float slot = n ? gw / n : gw;
                const float bw = std::min<float>(slot * 0.30f, 13);
                for (int i = 0; i < n; ++i) {
                    const float base = gy + gh;
                    const float hr = pts[i].received ? std::max<float>(3, gh * float(pts[i].received) / float(mx)) : 2;
                    const float hd = pts[i].delivered ? std::max<float>(3, gh * float(pts[i].delivered) / float(mx)) : 2;
                    const float cx = gx + slot * i + (slot - bw * 2 - 3) / 2;
                    { // hover 命中缓存：整条 slot 都可命中（日期标签到顶部）
                        ChartHot h;
                        h.r = D2D1::RectF(gx + slot * i, gy - 6, gx + slot * (i + 1), gy + gh + 24);
                        h.day = pts[i].day;
                        h.recv = pts[i].received;
                        h.done = pts[i].delivered;
                        chartHot_.push_back(std::move(h));
                    }
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx, base - hr, cx + bw, base), 2, 2),
                                             (i == n - 1) ? recvB.Get() : recvSoft.Get());
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + bw + 3, base - hd, cx + bw * 2 + 3, base), 2, 2),
                                             doneB.Get());
                    if ((n <= 7 || i % 5 == 0))
                        Text(pts[i].label, gx + slot * i - 6, gy + gh + 6, slot + 12, 16, fSmall.Get(), sub.Get(),
                             DWRITE_TEXT_ALIGNMENT_CENTER);
                }
            } else {
                // 趋势图：两条平滑曲线（Catmull-Rom 三次贝塞尔）
                auto drawSmooth = [&](const std::vector<D2D1_POINT_2F>& vp, ID2D1Brush* brush) {
                    if (vp.size() < 2) return;
                    ComPtr<ID2D1PathGeometry> path;
                    if (SUCCEEDED(d2d->CreatePathGeometry(&path))) {
                        ComPtr<ID2D1GeometrySink> sink;
                        if (SUCCEEDED(path->Open(&sink))) {
                            sink->BeginFigure(vp[0], D2D1_FIGURE_BEGIN_HOLLOW);
                            for (size_t i = 0; i + 1 < vp.size(); ++i) {
                                const D2D1_POINT_2F p0 = vp[std::max<int>(0, int(i) - 1)];
                                const D2D1_POINT_2F p1 = vp[i];
                                const D2D1_POINT_2F p2 = vp[i + 1];
                                const D2D1_POINT_2F p3 = vp[std::min<int>(int(vp.size()) - 1, int(i) + 2)];
                                const D2D1_POINT_2F c1 = D2D1::Point2F(p1.x + (p2.x - p0.x) / 6, p1.y + (p2.y - p0.y) / 6);
                                const D2D1_POINT_2F c2 = D2D1::Point2F(p2.x - (p3.x - p1.x) / 6, p2.y - (p3.y - p1.y) / 6);
                                sink->AddBezier(D2D1::BezierSegment(c1, c2, p2));
                            }
                            sink->EndFigure(D2D1_FIGURE_END_OPEN);
                            sink->Close();
                            rt->DrawGeometry(path.Get(), brush, 2.0f);
                        }
                    }
                };
                // x 坐标与柱状图对齐：每天取 slot 中心，曲线点/日期标签落在柱子正上方
                const float slot = n ? gw / n : gw;
                std::vector<D2D1_POINT_2F> vr, vd;
                for (int i = 0; i < n; ++i) {
                    const float px = gx + slot * i + slot / 2;
                    vr.push_back(D2D1::Point2F(px, gy + gh - gh * float(pts[i].received) / float(mx)));
                    vd.push_back(D2D1::Point2F(px, gy + gh - gh * float(pts[i].delivered) / float(mx)));
                    { // hover 命中缓存：整条 slot 都可命中
                        ChartHot h;
                        h.r = D2D1::RectF(gx + slot * i, gy - 6, gx + slot * (i + 1), gy + gh + 24);
                        h.day = pts[i].day;
                        h.recv = pts[i].received;
                        h.done = pts[i].delivered;
                        chartHot_.push_back(std::move(h));
                    }
                }
                drawSmooth(vr, recvB.Get());
                drawSmooth(vd, doneB.Get());
                for (int i = 0; i < n; ++i) {
                    rt->FillEllipse(D2D1::Ellipse(vr[i], 2, 2), recvB.Get());
                    rt->FillEllipse(D2D1::Ellipse(vd[i], 2, 2), doneB.Get());
                    // 日期坐标与柱状图对齐：同样用 slot*(i+0.5) 的中心位置
                    if ((n <= 7 || i % 5 == 0))
                        Text(pts[i].label, gx + slot * i - 6, gy + gh + 6, slot + 12, 16, fSmall.Get(), sub.Get(),
                             DWRITE_TEXT_ALIGNMENT_CENTER);
                }
            }
        }

        // ===== 日期选择浮层（参考图：« ‹ 年 月 › » + 日/周日历或月份宫格） =====
        if (calOpen_) {
            ComPtr<ID2D1SolidColorBrush> calWhite, calGray;
            rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1), calWhite.GetAddressOf());
            rt->CreateSolidColorBrush(D2D1::ColorF(p.text.r, p.text.g, p.text.b, 0.32f), calGray.GetAddressOf());
            rt->FillRoundedRectangle(D2D1::RoundedRect(rCalCard, 10, 10), card.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rCalCard, 10, 10), border.Get(), 1.0f);
            // 标题：年 月（居中）+ 左右四个翻页箭头
            wchar_t ym[32]; swprintf_s(ym, L"%d 年  %02d 月", calYear_, calMon_);
            Text(ym, rCalCard.left + 64, rCalCard.top + 5, rCalCard.right - rCalCard.left - 128, 30,
                 fBody.Get(), text.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
            const wchar_t* arrows[4] = {L"«", L"‹", L"›", L"»"};
            const D2D1_RECT_F* ar[4] = {&rCalPrevYear, &rCalPrev, &rCalNext, &rCalNextYear};
            const int ah[4] = {kCalPrevYear, kCalPrev, kCalNext, kCalNextYear};
            for (int i = 0; i < 4; ++i)
                Text(arrows[i], ar[i]->left, ar[i]->top, ar[i]->right - ar[i]->left, ar[i]->bottom - ar[i]->top,
                     fStatNum.Get(), hover == ah[i] ? accent.Get() : sub.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);

            if (calMode_ == 5) {
                // 月：3 列 × 4 行宫格，选中月蓝底
                for (int i = 0; i < 12; ++i) {
                    const int mon = i + 1;
                    const bool sel = mon == calMon_;
                    const bool hot = hover == kCalMon0 + i;
                    if (sel) rt->FillRoundedRectangle(D2D1::RoundedRect(rCalMonCell[i], 6, 6), accent.Get());
                    else if (hot) rt->FillRoundedRectangle(D2D1::RoundedRect(rCalMonCell[i], 6, 6), hoverBrush.Get());
                    Text(std::to_wstring(mon) + L"月", rCalMonCell[i].left, rCalMonCell[i].top,
                         rCalMonCell[i].right - rCalMonCell[i].left, rCalMonCell[i].bottom - rCalMonCell[i].top,
                         fBody.Get(), sel ? calWhite.Get() : (hot ? text.Get() : sub.Get()), DWRITE_TEXT_ALIGNMENT_CENTER);
                }
            } else {
                // 星期表头（周一起）
                const wchar_t* wd[7] = {L"一", L"二", L"三", L"四", L"五", L"六", L"日"};
                const float cw7 = (rCalDay[6].right - rCalDay[0].left) / 7;
                for (int c = 0; c < 7; ++c)
                    Text(wd[c], rCalDay[0].left + c * cw7, rCalCard.top + 38, cw7, 16,
                         fSmall.Get(), sub.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);

                // 逐格：显示本月 + 上下月补位日期；日模式非本月灰、不铺整周底；周模式两端深绿中间浅绿
                const std::wstring selWeek = calFrom_.empty() ? std::wstring{} : wcn::WeekStart(calFrom_);
                const std::wstring selDay = calFrom_.empty() ? std::wstring{} : calFrom_;
                ComPtr<ID2D1SolidColorBrush> greenSoft, greenMid;
                rt->CreateSolidColorBrush(D2D1::ColorF(p.accent.r, p.accent.g, p.accent.b, 0.28f), greenSoft.GetAddressOf());
                rt->CreateSolidColorBrush(D2D1::ColorF(p.accent.r, p.accent.g, p.accent.b, 0.55f), greenMid.GetAddressOf());
                for (int i = 0; i < 42; ++i) {
                    bool inMonth = false;
                    const std::wstring ds = CalCellDateAny(i, inMonth);
                    const int col = i % 7;                       // 0=周一 ... 6=周日
                    const bool hot = hover == kCalDay0 + i;
                    const bool inRange = calMode_ == 4 || calMode_ == 6; // 周 / 自定义：按区间取选中
                    const bool sel = inRange ? (ds >= calFrom_ && ds <= calTo_) : (ds == selDay);
                    // 日：只有选中日绿实心，不铺整周底
                    // 周：选中周内周一(0)/周日(6)深绿、中间浅绿
                    // 自定义：区间两端（起止）深绿、中间浅绿
                    bool solid = false;
                    if (calMode_ == 3) solid = sel;
                    else if (calMode_ == 4 && sel) solid = (col == 0 || col == 6);
                    else if (calMode_ == 6 && sel) solid = (ds == calFrom_ || ds == calTo_);
                    if (solid) {
                        rt->FillRoundedRectangle(D2D1::RoundedRect(rCalDay[i], 4, 4), accent.Get());
                    } else if (inRange && sel) {
                        rt->FillRoundedRectangle(D2D1::RoundedRect(rCalDay[i], 4, 4), greenSoft.Get());
                    } else if (hot) {
                        rt->FillRoundedRectangle(D2D1::RoundedRect(rCalDay[i], 4, 4), hoverBrush.Get());
                    }
                    const int dd = _wtoi(ds.substr(8, 2).c_str());
                    // 悬停 → 绿字；选中实心 → 白字；区间中间(浅绿底) → 灰字；非本月 → 灰字；其余 → 次文字
                    ID2D1Brush* fg = sub.Get();
                    if (solid) fg = calWhite.Get();
                    else if (hot) fg = accent.Get();
                    else if (inRange && sel) fg = sub.Get();
                    else if (!inMonth) fg = calGray.Get();
                    Text(std::to_wstring(dd), rCalDay[i].left, rCalDay[i].top,
                         rCalDay[i].right - rCalDay[i].left, rCalDay[i].bottom - rCalDay[i].top,
                         fBody.Get(), fg, DWRITE_TEXT_ALIGNMENT_CENTER);
                }
            }
            // 自定义：底部「取消 / 确定」；日/周/月点选即生效不显示按钮
            if (calMode_ == 6) {
                const wchar_t* tip = calDrag_ == 0 ? L"点选起始日期" : L"点选结束日期";
                Text(tip, rCalCard.left + 16, rCalCard.top + rCalCard.bottom - 76, rCalCard.right - rCalCard.left - 32, 18,
                     fSmall.Get(), sub.Get());
                auto calBtn = [&](const D2D1_RECT_F& r, const wchar_t* label, int h, bool primary) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(r, 6, 6), primary ? accent.Get() : ctrlBg.Get());
                    ComPtr<ID2D1SolidColorBrush> fg;
                    rt->CreateSolidColorBrush(primary ? D2D1::ColorF(1, 1, 1) : p.text, fg.GetAddressOf());
                    Text(label, r.left, r.top, r.right - r.left, r.bottom - r.top, fSmall.Get(), fg.Get(),
                         DWRITE_TEXT_ALIGNMENT_CENTER);
                };
                calBtn(rCalCancel, L"取消", hover == kCalCancel, false);
                calBtn(rCalOk, L"确定", hover == kCalOk, true);
            }
        }

        // ===== 热力图月份选择浮层（悬停「年月」按钮弹出）=====
        if (heatMonOpen_) {
            ComPtr<ID2D1SolidColorBrush> monWhite, monGray;
            rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1), monWhite.GetAddressOf());
            rt->CreateSolidColorBrush(D2D1::ColorF(p.text.r, p.text.g, p.text.b, 0.32f), monGray.GetAddressOf());
            rt->FillRoundedRectangle(D2D1::RoundedRect(rHeatMonCard, 10, 10), card.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rHeatMonCard, 10, 10), border.Get(), 1.0f);
            wchar_t ym[32]; swprintf_s(ym, L"%d 年", heatMonYear_);
            Text(ym, rHeatMonCard.left + 40, rHeatMonCard.top + 6, rHeatMonCard.right - rHeatMonCard.left - 80, 30,
                 fBody.Get(), text.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
            const wchar_t* arrows[2] = {L"‹", L"›"};
            const D2D1_RECT_F* ar[2] = {&rHeatMonPrevYear, &rHeatMonNextYear};
            const int ah[2] = {kHeatMonPrevYear, kHeatMonNextYear};
            for (int i = 0; i < 2; ++i)
                Text(arrows[i], ar[i]->left, ar[i]->top, ar[i]->right - ar[i]->left, ar[i]->bottom - ar[i]->top,
                     fStatNum.Get(), hover == ah[i] ? accent.Get() : sub.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
            for (int i = 0; i < 12; ++i) {
                const int mon = i + 1;
                const bool sel = mon == heatMon_ && heatMonYear_ == heatYear_;
                const bool hot = hover == kHeatMon0 + i;
                if (sel) rt->FillRoundedRectangle(D2D1::RoundedRect(rHeatMonCell[i], 6, 6), accent.Get());
                else if (hot) rt->FillRoundedRectangle(D2D1::RoundedRect(rHeatMonCell[i], 6, 6), hoverBrush.Get());
                Text((std::to_wstring(mon) + L"月").c_str(), rHeatMonCell[i].left, rHeatMonCell[i].top,
                     rHeatMonCell[i].right - rHeatMonCell[i].left, rHeatMonCell[i].bottom - rHeatMonCell[i].top,
                     fBody.Get(), sel ? monWhite.Get() : (hot ? text.Get() : sub.Get()), DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }

        // ===== 图表 hover 数据提示：画在最上层（浮层打开时不显示）=====
        if (chartHotSel_ >= 0 && chartHotSel_ < int(chartHot_.size()) && !calOpen_ && !heatMonOpen_) {
            const ChartHot& h = chartHot_[size_t(chartHotSel_)];
            const float TW = 110, TH = 78;
            // 跟随鼠标浮动：默认放鼠标右下，靠近边缘时翻到左上，始终 clamp 在图表卡内
            float tx = chartMouseX_ + 14;
            float ty = chartMouseY_ + 12;
            if (tx + TW > rDailyChart.right - 4) tx = chartMouseX_ - TW - 14;
            if (ty + TH > rDailyChart.bottom - 4) ty = chartMouseY_ - TH - 12;
            tx = std::max<float>(rDailyChart.left + 4, std::min<float>(tx, rDailyChart.right - TW - 4));
            ty = std::max<float>(rDailyChart.top + 2, std::min<float>(ty, rDailyChart.bottom - TH - 4));
            const D2D1_RECT_F tipRect = D2D1::RectF(tx, ty, tx + TW, ty + TH);
            rt->FillRoundedRectangle(D2D1::RoundedRect(tipRect, 8, 8), card.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(tipRect, 8, 8), border.Get(), 1.0f);
            // 日期去掉年份：YYYY-MM-DD → MM-DD
            const std::wstring dayShort = h.day.size() >= 5 ? h.day.substr(5) : h.day;
            Text(dayShort, tx + 10, ty + 8, TW - 20, 18, fSmall.Get(), sub.Get());
            ComPtr<ID2D1SolidColorBrush> tipRecv, tipDone;
            rt->CreateSolidColorBrush(p.accent, tipRecv.GetAddressOf());
            rt->CreateSolidColorBrush(D2D1::ColorF(0x2F/255.0f, 0x80/255.0f, 0xED/255.0f), tipDone.GetAddressOf());
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(tx + 10, ty + 37, tx + 20, ty + 45), 2, 2), tipRecv.Get());
            Text(L"读到 " + std::to_wstring(h.recv), tx + 26, ty + 33, TW - 36, 18, fSmall.Get(), text.Get());
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(tx + 10, ty + 59, tx + 20, ty + 67), 2, 2), tipDone.Get());
            Text(L"通知 " + std::to_wstring(h.done), tx + 26, ty + 55, TW - 36, 18, fSmall.Get(), text.Get());
        }
    } else if (mode == kAbout) {
        // 关于页：正文照搬「实现原理」，版本/作者/项目主页下移；底部三按钮（含打赏榜）。
        const float cardX = ContentX(), cardW = ContentW();
        const float cardTop = 64, cardH = float(H) - cardTop - 16;
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cardX, cardTop, cardX + cardW, cardTop + cardH), 8, 8),
                                 card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cardX, cardTop, cardX + cardW, cardTop + cardH), 8, 8),
                                 border.Get(), 1.0f);

        const float left = cardX + 14, textW = cardW - 28;
        const float lineH = 25, subH = 21; // 14px 正文行高 / 12px 补充行行高
        const float sepBefore = 14, sepAfter = 18; // 两处分隔线前后统一留白
        float y = cardTop + 14;

        // 导语：一句话说清原理，正文色（14px 一行最多约 22 个汉字，手动断行）
        Text(L"通过读取微信列表的会话名、未读数、", left, y, textW, lineH, fBody.Get(), text.Get());
        y += lineH;
        Text(L"消息摘要，实现消息通知。", left, y, textW, lineH, fBody.Get(), text.Get());
        y += lineH + sepBefore;

        // 细分隔线：导语和下面几条注意事项分开
        {
            ComPtr<ID2D1SolidColorBrush> line;
            rt->CreateSolidColorBrush(p.border, line.GetAddressOf());
            rt->DrawLine(D2D1::Point2F(left, y), D2D1::Point2F(left + textW, y), line.Get(), 1.0f);
            y += sepAfter;
        }

        // 注意事项：行首圆点 + 括号里的补充说明降一级（12px / 次要色 / 缩进）
        auto bullet = [&](const wchar_t* line, const wchar_t* note, bool last) {
            ComPtr<ID2D1SolidColorBrush> dot;
            rt->CreateSolidColorBrush(p.accent, dot.GetAddressOf());
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(left + 4, y + lineH / 2 + 1), 2.2f, 2.2f), dot.Get());
            Text(line, left + 14, y, textW - 14, lineH, fBody.Get(), text.Get());
            y += lineH;
            if (note) {
                Text(note, left + 14, y, textW - 14, subH, fSmall.Get(), sub.Get());
                y += subH;
            }
            y += last ? 0 : 18;
        };
        bullet(L"只能获取当前窗口内看得见的会话。", L"（行数随窗口高度变化）", false);
        bullet(L"注意置顶会话不要超过窗口的高度。", L"（减少置顶或拉高窗口）", false);
        bullet(L"读取不到会话列表无法弹出通知时。", L"（托盘图标右键-修复读不到会话...）", true);

        // 分隔线 + 版本/作者 + 项目主页链接：与上方分隔线前后留白一致
        y += sepBefore;
        {
            ComPtr<ID2D1SolidColorBrush> line;
            rt->CreateSolidColorBrush(p.border, line.GetAddressOf());
            rt->DrawLine(D2D1::Point2F(left, y), D2D1::Point2F(left + textW, y), line.Get(), 1.0f);
            y += sepAfter;
        }
        Text(std::wstring(L"版本 v") + WCN_VERSION_WSTR, left, y, 170, 18, fSmall.Get(), text.Get());
        Text(L"作者：阿阿阿默〃", left, y, textW, 18, fSmall.Get(), sub.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
        {
            const std::wstring url = L"github.com/Amo-1212/wechat-notify-pc";
            ComPtr<ID2D1SolidColorBrush> linkBrush;
            rt->CreateSolidColorBrush(hover == kGitHubLink ? D2D1::ColorF(0.30f, 0.62f, 1.0f)
                                                          : D2D1::ColorF(0.12f, 0.45f, 0.90f),
                                      linkBrush.GetAddressOf());
            fSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            ComPtr<IDWriteTextLayout> linkLayout;
            if (SUCCEEDED(dwrite->CreateTextLayout(url.c_str(), UINT(url.size()), fSmall.Get(),
                                                   rGitHubLink.right - rGitHubLink.left,
                                                   rGitHubLink.bottom - rGitHubLink.top,
                                                   linkLayout.GetAddressOf())) && linkLayout) {
                rt->DrawTextLayout(D2D1::Point2F(rGitHubLink.left, rGitHubLink.top), linkLayout.Get(), linkBrush.Get());
            }
        }

        // 底部三按钮：打开日志目录 / 检查更新 / 打赏榜
        auto btn = [&](const D2D1_RECT_F& r, const std::wstring& label, bool hot) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(r, 8, 8), hot ? ctrlBg.Get() : card.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(r, 8, 8), border.Get(), 1.0f);
            Text(label, r.left, r.top, r.right - r.left, r.bottom - r.top, fBody.Get(), text.Get(),
                 DWRITE_TEXT_ALIGNMENT_CENTER);
        };
        btn(rOpenLog, L"打开日志目录", hover == kOpenLog);
        btn(rCheckUpdate, checkUpdatePhase_ == 1 ? L"检查中…" : L"检查更新", hover == kCheckUpdate);
        btn(rDonateRank, L"打赏榜", hover == kDonateRankBtn);

        // 状态行：检查结果就地显示在按钮上方，两行自动折行，不再弹系统 MessageBox。
        if (!updateStatus_.empty()) {
            ComPtr<ID2D1SolidColorBrush> sb;
            rt->CreateSolidColorBrush(updateStatusOk_ ? p.accent : D2D1::ColorF(0.85f, 0.32f, 0.30f), sb.GetAddressOf());
            const float sx = left, sy = rOpenLog.top - 50, sw = cardW - 28;
            ComPtr<IDWriteTextLayout> layout;
            if (SUCCEEDED(dwrite->CreateTextLayout(updateStatus_.c_str(), UINT(updateStatus_.size()),
                                                   fSmall.Get(), sw, 44, layout.GetAddressOf())) && layout) {
                // fSmall 共用格式：作者行会设成 TRAILING，这里必须显式复位，否则状态两行靠右。
                layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                layout->SetWordWrapping(DWRITE_WORD_WRAPPING_CHARACTER);
                ComPtr<IDWriteInlineObject> sign;
                dwrite->CreateEllipsisTrimmingSign(fSmall.Get(), sign.GetAddressOf());
                DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                layout->SetTrimming(&trimming, sign.Get());
                rt->DrawTextLayout(D2D1::Point2F(sx, sy), layout.Get(), sb.Get());
            }
        }
        // 下载进度条：状态文字区底部。updateProgress_=-1 隐藏；0 显示空槽。
        if (updateProgress_ >= 0) {
            const float bx = left, bw = cardW - 28;
            const float by = rOpenLog.top - 12, bh = 5;
            const D2D1_RECT_F track = D2D1::RectF(bx, by, bx + bw, by + bh);
            rt->FillRoundedRectangle(D2D1::RoundedRect(track, bh / 2, bh / 2), ctrlBg.Get());
            const int pct = std::max(0, std::min(100, updateProgress_));
            if (pct > 0) {
                ComPtr<ID2D1SolidColorBrush> fillBrush;
                rt->CreateSolidColorBrush(p.accent, fillBrush.GetAddressOf());
                const D2D1_RECT_F fill = D2D1::RectF(bx, by, bx + bw * pct / 100.0f, by + bh);
                rt->FillRoundedRectangle(D2D1::RoundedRect(fill, bh / 2, bh / 2), fillBrush.Get());
            }
        }

    } else if (mode == kDonateRank) {
        // 打赏榜：目前只放支持者圆角头像 50×50 + 头像下方名字（RCDATA 内嵌 PNG，单文件分发）
        const float cardX = pad, cardW = float(W) - pad * 2;
        const float cardTop = 64, cardH = float(H) - cardTop - 16;
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cardX, cardTop, cardX + cardW, cardTop + cardH), 8, 8),
                                 card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cardX, cardTop, cardX + cardW, cardTop + cardH), 8, 8),
                                 border.Get(), 1.0f);

        // 解码 RCDATA 内嵌 PNG 并用 WIC HighQualityCubic 预缩到目标像素（避免 D2D 实时缩放锯齿）
        auto loadPng = [&](UINT id, ComPtr<ID2D1Bitmap>& out, int& cachedKey, int targetW, const wchar_t* what) {
            if (out && cachedKey == targetW) return;
            out.Reset();
            cachedKey = targetW;
            if (!wic || !rt || targetW <= 0) return;
            if (HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA)) {
                if (HGLOBAL glob = LoadResource(nullptr, res)) {
                    BYTE* data = static_cast<BYTE*>(LockResource(glob));
                    const DWORD size = SizeofResource(nullptr, res);
                    ComPtr<IWICStream> stream;
                    ComPtr<IWICBitmapDecoder> decoder;
                    ComPtr<IWICBitmapFrameDecode> frame;
                    ComPtr<IWICBitmapScaler> scaler;
                    ComPtr<IWICFormatConverter> converter;
                    ComPtr<ID2D1Bitmap> bmp;
                    if (data && size && SUCCEEDED(wic->CreateStream(stream.GetAddressOf())) && stream &&
                        SUCCEEDED(stream->InitializeFromMemory(data, size)) &&
                        SUCCEEDED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand,
                                                               decoder.GetAddressOf())) &&
                        decoder && SUCCEEDED(decoder->GetFrame(0, frame.GetAddressOf())) && frame) {
                        IWICBitmapSource* src = frame.Get();
                        UINT fw = 0, fh = 0;
                        frame->GetSize(&fw, &fh);
                        if (fw > 0 && fh > 0 && static_cast<UINT>(targetW) != fw) {
                            const UINT tw = static_cast<UINT>(targetW);
                            const UINT th = std::max(1U, static_cast<UINT>(std::lround(
                                static_cast<double>(fh) * tw / fw)));
                            if (SUCCEEDED(wic->CreateBitmapScaler(scaler.GetAddressOf())) &&
                                SUCCEEDED(scaler->Initialize(frame.Get(), tw, th,
                                                             WICBitmapInterpolationModeHighQualityCubic)))
                                src = scaler.Get();
                        }
                        if (SUCCEEDED(wic->CreateFormatConverter(converter.GetAddressOf())) && converter &&
                            SUCCEEDED(converter->Initialize(src, GUID_WICPixelFormat32bppPBGRA,
                                                            WICBitmapDitherTypeNone, nullptr, 0.0,
                                                            WICBitmapPaletteTypeCustom))) {
                            const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
                                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                                96.0f, 96.0f);
                            rt->CreateBitmapFromWicBitmap(converter.Get(), &props, bmp.GetAddressOf());
                        }
                    }
                    if (bmp) out = bmp;
                    else Log(L"panel: 打赏榜%s解码失败", what);
                }
            }
        };
        // 从本地缓存文件加载在线头像，同样用 WIC HighQualityCubic 预缩
        auto loadFilePng = [&](const std::wstring& path, ComPtr<ID2D1Bitmap>& out, int targetW,
                               const wchar_t* what) {
            out.Reset();
            if (!wic || !rt || targetW <= 0 || path.empty()) return;
            ComPtr<IWICBitmapDecoder> decoder;
            ComPtr<IWICBitmapFrameDecode> frame;
            ComPtr<IWICBitmapScaler> scaler;
            ComPtr<IWICFormatConverter> converter;
            ComPtr<ID2D1Bitmap> bmp;
            if (SUCCEEDED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                         WICDecodeMetadataCacheOnDemand,
                                                         decoder.GetAddressOf())) &&
                decoder && SUCCEEDED(decoder->GetFrame(0, frame.GetAddressOf())) && frame) {
                IWICBitmapSource* src = frame.Get();
                UINT fw = 0, fh = 0;
                frame->GetSize(&fw, &fh);
                if (fw > 0 && fh > 0 && static_cast<UINT>(targetW) != fw) {
                    const UINT tw = static_cast<UINT>(targetW);
                    const UINT th = std::max(1U, static_cast<UINT>(std::lround(
                        static_cast<double>(fh) * tw / fw)));
                    if (SUCCEEDED(wic->CreateBitmapScaler(scaler.GetAddressOf())) &&
                        SUCCEEDED(scaler->Initialize(frame.Get(), tw, th,
                                                     WICBitmapInterpolationModeHighQualityCubic)))
                        src = scaler.Get();
                }
                if (SUCCEEDED(wic->CreateFormatConverter(converter.GetAddressOf())) && converter &&
                    SUCCEEDED(converter->Initialize(src, GUID_WICPixelFormat32bppPBGRA,
                                                    WICBitmapDitherTypeNone, nullptr, 0.0,
                                                    WICBitmapPaletteTypeCustom))) {
                    const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                        96.0f, 96.0f);
                    rt->CreateBitmapFromWicBitmap(converter.Get(), &props, bmp.GetAddressOf());
                }
            }
            if (bmp) out = bmp;
            else Log(L"panel: 打赏榜%s解码失败：%s", what, path.c_str());
        };
        const UINT crownIds[4] = { IDR_CROWN1_PNG, IDR_CROWN2_PNG, IDR_CROWN3_PNG, IDR_CROWN4_PNG };

        // 按宽度等比预缩皇冠后 1:1 绘制（保持透明背景、无实时缩放锯齿）
        auto drawCrown = [&](int idx, float cx, float bottom, float targetW) {
            loadPng(crownIds[idx], crownBmp_[idx], crownBmpWidth_[idx],
                    static_cast<int>(std::lround(targetW)), L"皇冠");
            ID2D1Bitmap* bmp = crownBmp_[idx].Get();
            if (!bmp) return;
            const D2D1_SIZE_F sz = bmp->GetSize();
            const float x = cx - sz.width / 2, y = bottom - sz.height;
            ComPtr<ID2D1BitmapBrush> bb;
            const D2D1_BITMAP_BRUSH_PROPERTIES bbp =
                D2D1::BitmapBrushProperties(D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP);
            const D2D1_BRUSH_PROPERTIES bp = D2D1::BrushProperties();
            if (SUCCEEDED(rt->CreateBitmapBrush(bmp, &bbp, &bp, bb.GetAddressOf()))) {
                bb->SetTransform(D2D1::Matrix3x2F::Translation(x, y));
                rt->FillRectangle(D2D1::RectF(x, y, x + sz.width, y + sz.height), bb.Get());
            }
        };
        // 在线榜单（拉取失败时自动用内嵌默认榜，始终 9 项）
        const auto snap = wcn::donors::Get();
        // 圆形头像（在线头像 / 内嵌小鱼 / 人形占位）+ 戴在头像上的皇冠 + 下方居中名字
        auto drawSeat = [&](int rank, float cx, float avatarTop, float d, int crownIdx,
                            float crownW, float crownBottom, float nameY, float silDy = 0.0f) {
            const auto& seat = snap.seats[rank - 1];
            const bool occupied = !seat.name.empty() || !seat.avatar.empty();
            const std::wstring label = seat.name.empty() ? L"虚以待位" : seat.name;
            const float cy = avatarTop + d / 2;
            const D2D1_ELLIPSE el = D2D1::Ellipse(D2D1::Point2F(cx, cy), d / 2, d / 2);
            const int tw = static_cast<int>(std::lround(d));
            ID2D1Bitmap* bmp = nullptr;
            if (!seat.avatar.empty()) {
                const std::wstring path = wcn::donors::AvatarPath(seat.avatar);
                if (!path.empty()) {
                    if (donorBmpFile_[rank - 1] != path || donorBmpSize_[rank - 1] != tw) {
                        loadFilePng(path, donorBmp_[rank - 1], tw, L"在线头像");
                        donorBmpFile_[rank - 1] = donorBmp_[rank - 1] ? path : std::wstring{};
                        donorBmpSize_[rank - 1] = donorBmp_[rank - 1] ? tw : 0;
                    }
                    bmp = donorBmp_[rank - 1].Get();
                }
            } else if (seat.name == L"小鱼") {
                loadPng(IDR_SUPPORTER_PNG, supporterBmp_, supporterBmpSize_, tw, L"头像");
                bmp = supporterBmp_.Get();
            }
            if (bmp) {
                const D2D1_SIZE_F sz = bmp->GetSize();
                const float x = cx - sz.width / 2, y = cy - sz.height / 2;
                ComPtr<ID2D1BitmapBrush> bb;
                const D2D1_BITMAP_BRUSH_PROPERTIES bbp =
                    D2D1::BitmapBrushProperties(D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP);
                const D2D1_BRUSH_PROPERTIES bp = D2D1::BrushProperties();
                if (SUCCEEDED(rt->CreateBitmapBrush(bmp, &bbp, &bp, bb.GetAddressOf()))) {
                    bb->SetTransform(D2D1::Matrix3x2F::Translation(x, y));
                    rt->FillEllipse(el, bb.Get());
                }
            } else {
                // 圆形人占位：浅灰圆底 + 头/肩剪影
                rt->FillEllipse(el, ctrlBg.Get());
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy - d * 0.13f + silDy),
                                              d * 0.145f, d * 0.145f), sub.Get());
                rt->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(cx - d * 0.26f, cy + d * 0.06f + silDy,
                                                  cx + d * 0.26f, cy + d * 0.36f + silDy),
                                      d * 0.15f, d * 0.15f), sub.Get());
            }
            rt->DrawEllipse(el, border.Get(), 1.0f);
            // 皇冠像帽子戴在头像上：底边轻压头像上沿，切角自然衔接，下方不留空隙
            drawCrown(crownIdx, cx, crownBottom, crownW);
            Text(label.c_str(), cx - (d + 40) / 2, nameY, d + 40, 18, fSmall.Get(),
                 occupied ? text.Get() : sub.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
        };

        const float cx = cardX + cardW / 2;
        const float row1NameY = cardTop + 146;
        // 第一行 3 位：中间最大（crown-1 宽80），左 crown-2 宽55，右 crown-3 宽48
        drawSeat(2, cx - 126, cardTop + 88, 56, 1, 55, cardTop + 97, row1NameY, -4.0f);
        drawSeat(3, cx + 126, cardTop + 88, 56, 2, 48, cardTop + 97, row1NameY, -4.0f);
        drawSeat(1, cx,       cardTop + 70, 72, 0, 80, cardTop + 85, row1NameY);
        // 第二行 6 位：一样大，统一 crown-4 宽30
        const float row2NameY = cardTop + 244;
        for (int i = 0; i < 6; ++i)
            drawSeat(4 + i, cx + (i - 2.5f) * 73, cardTop + 191, 46, 3, 30, cardTop + 197,
                     row2NameY, 2.0f);

        // 致谢灰字：水平居中、底端对齐卡片底部；纯文字可点，跳转到打赏页（不做按钮外观）
        Text(L"每一份支持都是我更新的动力，非常感谢!", cardX, cardTop + cardH - 30,
             cardW, 20, fSmall.Get(), hover == kDonateLink ? text.Get() : sub.Get(),
             DWRITE_TEXT_ALIGNMENT_CENTER);
    } else if (mode == kDonate) {
        // 打赏页：版式照搬「实现原理」（宽 480 卡片 + 正文 + 分隔线），文案替换 + 二维码
        const float cardX = pad, cardW = float(W) - pad * 2;
        const float cardTop = 64, cardH = float(H) - cardTop - 16;
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cardX, cardTop, cardX + cardW, cardTop + cardH), 8, 8),
                                 card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cardX, cardTop, cardX + cardW, cardTop + cardH), 8, 8),
                                 border.Get(), 1.0f);

        const float left = cardX + 20, textW = cardW - 40;
        const float lineH = 25; // 14px 正文行高，与说明页一致
        float y = cardTop + 20;

        Text(L"如果这个小工具帮到了你，欢迎对作者进行打赏，", left, y, textW, lineH, fBody.Get(), text.Get());
        y += lineH;
        Text(L"你的支持是我继续更新的动力。", left, y, textW, lineH, fBody.Get(), text.Get());
        y += lineH + 14;

        // 细分隔线（说明页同款）
        {
            ComPtr<ID2D1SolidColorBrush> line;
            rt->CreateSolidColorBrush(p.border, line.GetAddressOf());
            rt->DrawLine(D2D1::Point2F(left, y), D2D1::Point2F(left + textW, y), line.Get(), 1.0f);
            y += 18;
        }

        // 打赏码：RCDATA 内嵌 PNG，按渲染目标缓存；等比缩放居中放进卡片
        if (!donateBmp_ && wic && rt) {
            if (HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_DONATE_PNG), RT_RCDATA)) {
                if (HGLOBAL glob = LoadResource(nullptr, res)) {
                    BYTE* data = static_cast<BYTE*>(LockResource(glob)); // 资源数据随进程存活，解码期间一直有效
                    const DWORD size = SizeofResource(nullptr, res);
                    ComPtr<IWICStream> stream;
                    ComPtr<IWICBitmapDecoder> decoder;
                    ComPtr<IWICBitmapFrameDecode> frame;
                    ComPtr<IWICFormatConverter> converter;
                    ComPtr<ID2D1Bitmap> bmp;
                    if (data && size && SUCCEEDED(wic->CreateStream(stream.GetAddressOf())) && stream &&
                        SUCCEEDED(stream->InitializeFromMemory(data, size)) &&
                        SUCCEEDED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand,
                                                               decoder.GetAddressOf())) &&
                        decoder && SUCCEEDED(decoder->GetFrame(0, frame.GetAddressOf())) && frame &&
                        SUCCEEDED(wic->CreateFormatConverter(converter.GetAddressOf())) && converter &&
                        SUCCEEDED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                                                        WICBitmapDitherTypeNone, nullptr, 0.0,
                                                        WICBitmapPaletteTypeCustom))) {
                        const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
                            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                        rt->CreateBitmapFromWicBitmap(converter.Get(), &props, bmp.GetAddressOf());
                    }
                    if (bmp)
                        donateBmp_ = bmp;
                    else
                        Log(L"panel: 打赏码解码失败");
                }
            }
        }
        if (donateBmp_) {
            const D2D1_SIZE_F sz = donateBmp_->GetSize();
            const float drawW = std::min(360.0f, textW);
            const float drawH = drawW * sz.height / std::max(1.0f, sz.width);
            const float x = cardX + (cardW - drawW) / 2;
            rt->DrawBitmap(donateBmp_.Get(), D2D1::RectF(x, y, x + drawW, y + drawH));
        }
    } else if (mode == kPrinciple) {
        // 纯说明页：14px 正文 + 12px 补充说明，手动断行（Text() 是 NO_WRAP）。
        // 宽 480、卡内左右各 20，正文可用 408；14px 一行最多 28 个汉字，写文案时按这个数字断。
        const float cardX = pad, cardW = float(W) - pad * 2;
        const float cardTop = 64, cardH = float(H) - cardTop - 16;
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cardX, cardTop, cardX + cardW, cardTop + cardH), 8, 8),
                                 card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cardX, cardTop, cardX + cardW, cardTop + cardH), 8, 8),
                                 border.Get(), 1.0f);

        const float left = cardX + 20, textW = cardW - 40;
        const float lineH = 25;  // 14px 正文行高
        const float subH = 21;   // 12px 补充行行高
        float y = cardTop + 20;

        // 导语：一句话说清原理，正文色
        Text(L"通过读取微信列表的会话名、未读数、最新消息摘要、", left, y, textW, lineH, fBody.Get(), text.Get());
        y += lineH;
        Text(L"消息免打扰，实现消息通知。", left, y, textW, lineH, fBody.Get(), text.Get());
        y += lineH + 16;

        // 细分隔线：导语和下面几条注意事项分开
        {
            ComPtr<ID2D1SolidColorBrush> line;
            rt->CreateSolidColorBrush(p.border, line.GetAddressOf());
            rt->DrawLine(D2D1::Point2F(left, y), D2D1::Point2F(left + textW, y), line.Get(), 1.0f);
            y += 20;
        }

        // 注意事项：行首圆点 + 括号里的补充说明降一级（12px / 次要色 / 缩进）
        auto bullet = [&](const wchar_t* main, const wchar_t* note, bool last) {
            ComPtr<ID2D1SolidColorBrush> dot;
            rt->CreateSolidColorBrush(p.accent, dot.GetAddressOf());
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(left + 4, y + lineH / 2 + 1), 2.2f, 2.2f), dot.Get());
            Text(main, left + 14, y, textW - 14, lineH, fBody.Get(), text.Get());
            y += lineH;
            if (note) {
                Text(note, left + 14, y, textW - 14, subH, fSmall.Get(), sub.Get());
                y += subH;
            }
            y += last ? 0 : 12;
        };
        bullet(L"会话列表是虚拟列表，只能获取到当前窗口内看得见的那几条。", L"（行数随窗口高度变化）", false);
        bullet(L"所以使用时置顶的会话不要超过当前窗口的高度。", L"（减少置顶或拉高窗口）", false);
        bullet(L"部分电脑上会读取不到会话列表，导致程序无法弹出通知。",
               L"（托盘右键 →「修复读不到会话…」，打完重启微信）", true);
    } else if (mode == kAdvanced) {
        const float cardX = ContentX(), cardW = ContentW();
        auto drawCard = [&](float y, float h) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cardX, y, cardX + cardW, y + h), 8, 8), card.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cardX, y, cardX + cardW, y + h), 8, 8), border.Get(), 1.0f);
        };
        ComPtr<ID2D1SolidColorBrush> off;
        rt->CreateSolidColorBrush(dark ? D2D1::ColorF(0x4A / 255.0f, 0x4A / 255.0f, 0x4A / 255.0f)
                                       : D2D1::ColorF(0xC9 / 255.0f, 0xC9 / 255.0f, 0xC9 / 255.0f),
                                off.GetAddressOf());

        // 卡 0（页面第 1 行）：点击时 —— 标签在左 + 两个互斥选项按钮同一行
        const float gY = 68, oCardH = 9 + 26 + 9;
        rt->FillRoundedRectangle(D2D1::RoundedRect(rOpenCard, 8, 8), card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(rOpenCard, 8, 8), border.Get(), 1.0f);
        Text(L"点击时", rTitleOpen.left, rTitleOpen.top, rTitleOpen.right - rTitleOpen.left,
             rTitleOpen.bottom - rTitleOpen.top, fBody.Get(), text.Get());
        {
            static const wchar_t* openLabels[2] = {L"跳转到微信会话窗口", L"显示独立会话窗口"};
            const D2D1_RECT_F all = D2D1::RectF(rOpenSeg[0].left, rOpenSeg[0].top, rOpenSeg[1].right,
                                                rOpenSeg[0].bottom);
            rt->FillRoundedRectangle(D2D1::RoundedRect(all, 8, 8), ctrlBg.Get());
            for (int i = 0; i < 2; ++i) {
                const D2D1_RECT_F& r = rOpenSeg[i];
                const bool sel = st.clickOpen == i;
                if (sel) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(r, 8, 8), ctrlSel.Get());
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(r, 8, 8), border.Get(), 1.0f);
                }
                ComPtr<ID2D1SolidColorBrush> fg;
                rt->CreateSolidColorBrush(sel ? p.accent : (hover == (i ? kOpenIndep : kOpenLocate) ? p.text : p.sub),
                                          fg.GetAddressOf());
                Text(openLabels[i], r.left, r.top, r.right - r.left, r.bottom - r.top, fSmall.Get(), fg.Get(),
                     DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }

        // 卡 1（页面第 2 行）：消息获取
        //   行 1：实时渲染间隔（输入框 + 毫秒）+ 同一行右侧「GPU 实时渲染」开关（CPU/GPU 切换）
        //   行 2：列表获取间隔（输入框 + 秒）+ 右侧「定时读取」开关
        //   行 3：图标闪烁时立刻抢读 + 右侧开关
        const float oY = gY + oCardH + 8, gPitch = 34, gCardH = 9 + 3 * gPitch + 9;
        drawCard(oY, gCardH);
        Text(L"实时渲染间隔", cardX + 16, oY + 9, 90, gPitch, fBody.Get(), text.Get());
        DrawInput(rRenderField, 11, renderText, p, nullptr, !st.gpuRealtime);
        Text(L"毫秒", rRenderField.right + 4, oY + 9, 26, gPitch, fBody.Get(), sub.Get(),
             DWRITE_TEXT_ALIGNMENT_CENTER);
        DrawToggle(rGpuRealtime.left, (rGpuRealtime.top + rGpuRealtime.bottom) / 2, st.gpuRealtime, p, off.Get());
        Text(L"会话列表获取", cardX + 16, oY + 9 + gPitch, 90, gPitch, fBody.Get(), text.Get());
        DrawInput(rPollField, 4, pollText, p);
        Text(L"秒", rPollField.right + 4, oY + 9 + gPitch, 18, gPitch, fBody.Get(), sub.Get(),
             DWRITE_TEXT_ALIGNMENT_CENTER);
        DrawToggle(rTog[kTogPoll].left, (rTog[kTogPoll].top + rTog[kTogPoll].bottom) / 2, st.pollEnabled, p, off.Get());
        Text(L"图标闪烁时就读取", cardX + 16, oY + 9 + 2 * gPitch, 220, gPitch, fBody.Get(), text.Get());
        DrawToggle(rTog[kTogFlash].left, (rTog[kTogFlash].top + rTog[kTogFlash].bottom) / 2, st.flashGrab, p,
                   off.Get());

        // 卡 2：提醒范围（前 5 项已搬到「通知」页，这里剩 5 项）+ 第 6 行「卡片里可获取头像」
        const float bY = oY + gCardH + 8, rowPitch = 34, cardH = 9 + 6 * rowPitch + 9;
        drawCard(bY, cardH);
        const wchar_t* labels[5] = {L"启动时弹出提示卡", L"提醒已存在的未读", L"静音会话也会提醒", L"微信前台也会提醒",
                                    L"微信红包特别提醒"};
        const bool values[5] = {st.readyCard, st.notifyExisting, st.notifyMuted, st.notifyFocused, st.notifyRedPacket};
        for (int i = 0; i < 5; ++i) {
            const float rowY = bY + 9 + i * rowPitch;
            Text(labels[i], cardX + 16, rowY, 220, rowPitch, fBody.Get(), text.Get());
            DrawToggle(rTog[kRangeIdx[i]].left, (rTog[kRangeIdx[i]].top + rTog[kRangeIdx[i]].bottom) / 2, values[i], p,
                       off.Get());
        }
        Text(L"卡片里可获取头像", cardX + 16, bY + 9 + 5 * rowPitch, 220, rowPitch, fBody.Get(), text.Get());
        DrawToggle(rCardAvatarBtn.left, (rCardAvatarBtn.top + rCardAvatarBtn.bottom) / 2, st.cardAvatarBtn, p, off.Get());

        // 卡 3：开机自启动（放最下面）；单行文字占整卡，高 50 → 文字到卡边 16px
        const float cY = bY + cardH + 8;
        drawCard(cY, 50);
        Text(L"开机自启动", cardX + 16, cY, 200, 50, fBody.Get(), text.Get());
        DrawToggle(rAutoAdv.left, (rAutoAdv.top + rAutoAdv.bottom) / 2, st.autostart, p, off.Get());

    } else if (mode == kAvatars) {
        const float cardX = ContentX(), cardW = ContentW();

        // 卡 1：说明（黑=操作，灰=补充；正文宽 246，一行最多 20 个汉字，长句手动断行）
        rt->FillRoundedRectangle(D2D1::RoundedRect(rAvatarNote, 8, 8), card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(rAvatarNote, 8, 8), border.Get(), 1.0f);
        Text(L"点击会话：自动从微信抓取头像", cardX + 16, rAvatarNote.top + 8, cardW - 32, 18, fSmall.Get(),
             text.Get());
        Text(L"需在设置-通用-关闭掉演示时隐藏微信主窗口", cardX + 16, rAvatarNote.top + 26, cardW - 32, 18,
             fSmall.Get(), sub.Get());
        Text(L"点击头像：手动从本地添加图片", cardX + 16, rAvatarNote.top + 44, cardW - 32, 18, fSmall.Get(),
             text.Get());
        Text(L"图片可直接拖到行上建议从头像文件夹内选择", cardX + 16, rAvatarNote.top + 62, cardW - 32, 18,
             fSmall.Get(), sub.Get());
        // 卡 2：关键词搜索（输入框 + 搜索按钮）：搜到的会话会过滤下方列表
        if (rKwCard.bottom > rKwCard.top) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(rKwCard, 8, 8), card.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rKwCard, 8, 8), border.Get(), 1.0f);
            Text(L"关键词", cardX + 16, rKwCard.top, 52, rKwCard.bottom - rKwCard.top, fBody.Get(), text.Get());
            rt->FillRoundedRectangle(D2D1::RoundedRect(rKwBox, 8, 8), ctrlBg.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rKwBox, 8, 8), editFocused_ ? accent.Get() : border.Get(),
                                     editFocused_ ? 1.6f : 1.0f);
            if (EditIsEmpty())
                Text(L"输入会话名搜索", rKwBox.left + 9, rKwBox.top, rKwBox.right - rKwBox.left - 18,
                     rKwBox.bottom - rKwBox.top, fSmall.Get(), sub.Get());
            const bool hotS = hover == kSearch;
            rt->FillRoundedRectangle(D2D1::RoundedRect(rSearchBtn, 8, 8), hotS ? ctrlBg.Get() : ctrlSel.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rSearchBtn, 8, 8), border.Get(), 1.0f);
            ComPtr<ID2D1SolidColorBrush> fgS;
            rt->CreateSolidColorBrush(hotS ? p.accent : p.text, fgS.GetAddressOf());
            Text(L"搜索", rSearchBtn.left, rSearchBtn.top, rSearchBtn.right - rSearchBtn.left,
                 rSearchBtn.bottom - rSearchBtn.top, fSmall.Get(), fgS.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
        }

        // 状态行：临时提示（抓取结果 / 一键抓取进度），没有就不画
        {
            std::wstring tip;
            ComPtr<ID2D1SolidColorBrush> tipBrush;
            if (!hint_.empty() && GetTickCount64() < hintUntil_) {
                tip = hint_;
                rt->CreateSolidColorBrush(hintOk_ ? accent.Get()->GetColor()
                                                  : D2D1::ColorF(0.82f, 0.28f, 0.25f),
                                          tipBrush.GetAddressOf());
            }
            if (!tip.empty()) {
                if (!tipBrush.Get())
                    rt->CreateSolidColorBrush(sub.Get()->GetColor(), tipBrush.GetAddressOf());
                // 长提示按第一个「，」断成两行（逗号留在第一行行尾），避免溢出面板宽度
                std::wstring line1 = tip, line2;
                if (const size_t pos = tip.find(L'，'); pos != std::wstring::npos && pos + 1 < tip.size()) {
                    line1 = tip.substr(0, pos + 1);
                    line2 = tip.substr(pos + 1);
                }
                Text(line1.c_str(), cardX + 16, rAvatarNote.top + 84, cardW - 32, 18, fSmall.Get(), tipBrush.Get());
                if (!line2.empty())
                    Text(line2.c_str(), cardX + 16, rAvatarNote.top + 102, cardW - 32, 18, fSmall.Get(),
                         tipBrush.Get());
            }
        }

        // 卡 2：会话列表（左边 22px 小头像，右边「已设 / 默认」）
        rt->FillRoundedRectangle(D2D1::RoundedRect(rMuteCard, 8, 8), card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(rMuteCard, 8, 8), border.Get(), 1.0f);
        if (rows_.empty()) {
            Text(L"还没有可列出的会话", cardX, rMuteCard.top + 18, cardW, 24, fBody.Get(), text.Get(),
                 DWRITE_TEXT_ALIGNMENT_CENTER);
            Text(L"请右键托盘图标点击修复读不到会话", cardX, rMuteCard.top + 42, cardW, 20, fSmall.Get(),
                 sub.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
            Text(L"打补丁后强制开启无障碍阅读", cardX, rMuteCard.top + 62, cardW, 20, fSmall.Get(), sub.Get(),
                 DWRITE_TEXT_ALIGNMENT_CENTER);
        } else {
            for (int i = 0; i < int(rMuteRow.size()); ++i) {
                const int index = muteScroll + i;
                if (index >= int(rows_.size()))
                    break;
                const MuteRow& row = rows_[size_t(index)];
                const D2D1_RECT_F& r = rMuteRow[i];
                if (hover == kMuteRow0 + i)
                    rt->FillRoundedRectangle(D2D1::RoundedRect(r, 8, 8), hoverBrush.Get());

                // 左边小头像：绑过就画图片，没绑画一个浅色圆角块占位
                const float mid = (r.top + r.bottom) / 2;
                const D2D1_RECT_F av = D2D1::RectF(r.left + 8, mid - 11, r.left + 30, mid + 11);
                const std::wstring path = AvatarFileOf(st, row.text);
                ID2D1Bitmap* bmp = AvatarBmp(path);
                if (bmp)
                    rt->DrawBitmap(bmp, av, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                else {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(av, 8, 8), ctrlBg.Get());
                    ComPtr<ID2D1SolidColorBrush> glyph;
                    rt->CreateSolidColorBrush(p.sub, glyph.GetAddressOf());
                    const float cx = (av.left + av.right) / 2, cy = (av.top + av.bottom) / 2;
                    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy - 3.5f), 3.0f, 3.0f), glyph.Get());
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 6, cy + 1.5f, cx + 6, cy + 8), 3, 3),
                                             glyph.Get());
                }

                ComPtr<ID2D1SolidColorBrush> fg;
                rt->CreateSolidColorBrush(p.text, fg.GetAddressOf());
                TextClipped(row.text, av.right + 8, r.top, r.right - av.right - 8 - 44, r.bottom - r.top, fBody.Get(),
                            fg.Get());

                if (!path.empty()) {
                    // 已绑定：右侧 ×（点它解除）
                    ComPtr<ID2D1SolidColorBrush> x;
                    rt->CreateSolidColorBrush(hover == kMuteRow0 + i ? p.text : p.sub, x.GetAddressOf());
                    const float cx = r.right - 16, cy = mid;
                    rt->DrawLine(D2D1::Point2F(cx - 4, cy - 4), D2D1::Point2F(cx + 4, cy + 4), x.Get(), 1.4f);
                    rt->DrawLine(D2D1::Point2F(cx + 4, cy - 4), D2D1::Point2F(cx - 4, cy + 4), x.Get(), 1.4f);
                } else {
                    ComPtr<ID2D1SolidColorBrush> dim;
                    rt->CreateSolidColorBrush(p.sub, dim.GetAddressOf());
                    Text(L"默认", r.right - 46, r.top, 40, r.bottom - r.top, fSmall.Get(), dim.Get(),
                         DWRITE_TEXT_ALIGNMENT_TRAILING);
                }
            }
        }

        if (rows_.size() > size_t(avatarRows_)) {
            ComPtr<ID2D1SolidColorBrush> track, th;
            rt->CreateSolidColorBrush(p.border, track.GetAddressOf());
            rt->CreateSolidColorBrush(p.sub, th.GetAddressOf());
            const float tx = rMuteCard.right - 7;
            const float top = rMuteCard.top + 8, bot = rMuteCard.bottom - 8;
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(tx, top, tx + 3, bot), 1.5f, 1.5f), track.Get());
            const float frac = float(avatarRows_) / float(rows_.size());
            const float thumbH = std::max(18.0f, (bot - top) * frac);
            const float span = (bot - top) - thumbH;
            const int maxScroll = std::max(1, int(rows_.size()) - avatarRows_);
            const float ty = top + span * (float(muteScroll) / float(maxScroll));
            rScrollTrack = D2D1::RectF(tx, top, tx + 3, bot);
            rScrollThumb = D2D1::RectF(tx, ty, tx + 3, ty + thumbH);
            scrollTrackTop_ = top;
            scrollTrackBot_ = bot;
            scrollThumbH_ = thumbH;
            scrollSpan_ = span;
            scrollMax_ = maxScroll;
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(tx, ty, tx + 3, ty + thumbH), 1.5f, 1.5f), th.Get());
        } else {
            rScrollTrack = D2D1::RectF(-1, -1, -1, -1);
        }

        // v2.7：说明从页顶挪到列表下方（列表卡底与它隔 8）
        Text(L"滑动微信列表后自动获取会话", cardX + 16, float(H - 82), cardW - 32, 18, fSmall.Get(), sub.Get());

        // 底部：打开头像缓存目录 / 刷新会话列表
        auto btn = [&](const D2D1_RECT_F& r, const std::wstring& label, bool hot) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(r, 8, 8), hot ? ctrlBg.Get() : ctrlSel.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(r, 8, 8), border.Get(), 1.0f);
            ComPtr<ID2D1SolidColorBrush> fg;
            rt->CreateSolidColorBrush(hot ? p.accent : p.text, fg.GetAddressOf());
            Text(label, r.left, r.top, r.right - r.left, r.bottom - r.top, fSmall.Get(), fg.Get(),
                 DWRITE_TEXT_ALIGNMENT_CENTER);
        };
        btn(rAvatarOpen, L"头像文件夹", hover == kAvatarOpenDir);
        if (g_batchBusy)
            btn(rAvatarAll, L"抓取中", false);
        else
            btn(rAvatarAll, L"一键抓取", hover == kAvatarGrabAll);
        btn(rAvatarClear, L"一键清空", hover == kAvatarClear);
    } else if (mode == kMuted || mode == kWatched || mode == kContent || mode == kProcs) {
        const float cardX = ContentX(), cardW = ContentW();

        // v2.0：名单页顶部分段（进程页没有）。v3.0 扩成 3 格：超关注 / 不显示 / 会话中的内容
        if (mode != kProcs) {
            const D2D1_RECT_F all =
                D2D1::RectF(rListSeg[0].left, rListSeg[0].top, rListSeg[2].right, rListSeg[0].bottom);
            rt->FillRoundedRectangle(D2D1::RoundedRect(all, 8, 8), ctrlBg.Get());
            const wchar_t* labels[3] = {L"超关注的会话", L"不显示的会话", L"会话中的内容"};
            for (int i = 0; i < 3; ++i) {
                const bool on = i == 0 ? mode == kWatched : i == 1 ? mode == kMuted : mode == kContent;
                if (on) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(rListSeg[i], 8, 8), ctrlSel.Get());
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(rListSeg[i], 8, 8), border.Get(), 1.0f);
                }
                ComPtr<ID2D1SolidColorBrush> fg;
                rt->CreateSolidColorBrush(on ? p.accent : (hover == kListSeg0 + i ? p.text : p.sub), fg.GetAddressOf());
                Text(labels[i], rListSeg[i].left, rListSeg[i].top, rListSeg[i].right - rListSeg[i].left,
                     rListSeg[i].bottom - rListSeg[i].top, fSmall.Get(), fg.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }

        rt->FillRoundedRectangle(D2D1::RoundedRect(rKwCard, 8, 8), card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(rKwCard, 8, 8), border.Get(), 1.0f);
        if (mode == kProcs) // 名单三页的「关键词」黑字标签已删（输入框拉长），进程页保留
            Text(L"进程名", cardX + 16, rKwCard.top, 48.0f, rKwCard.bottom - rKwCard.top, fBody.Get(), text.Get());
        {
            // 输入框：EDIT 自己填色，这里只画底和边
            rt->FillRoundedRectangle(D2D1::RoundedRect(rKwBox, 8, 8), ctrlBg.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rKwBox, 8, 8), editFocused_ ? accent.Get() : border.Get(),
                                     editFocused_ ? 1.6f : 1.0f);
            if (EditIsEmpty())
                Text(mode == kProcs   ? L"输入进程名可不带.exe"
                     : mode == kContent ? L"请输入关键词"
                                        : L"请输入会话名",
                     rKwBox.left + 9, rKwBox.top, rKwBox.right - rKwBox.left - 18, rKwBox.bottom - rKwBox.top,
                     fSmall.Get(), sub.Get());
            const bool hot = hover == kAddKeyword;
            rt->FillRoundedRectangle(D2D1::RoundedRect(rKwBtn, 8, 8), hot ? ctrlBg.Get() : ctrlSel.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rKwBtn, 8, 8), border.Get(), 1.0f);
            ComPtr<ID2D1SolidColorBrush> fg;
            rt->CreateSolidColorBrush(hot ? p.accent : p.text, fg.GetAddressOf());
            Text(L"添加", rKwBtn.left, rKwBtn.top, rKwBtn.right - rKwBtn.left, rKwBtn.bottom - rKwBtn.top, fSmall.Get(),
                 fg.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
            // 「搜索」按钮（在「添加」左边）：按输入框里的关键词过滤下方名单
            if (mode != kProcs && rSearchBtn.right - rSearchBtn.left > 10) {
                const bool hotS = hover == kSearch;
                rt->FillRoundedRectangle(D2D1::RoundedRect(rSearchBtn, 8, 8), hotS ? ctrlBg.Get() : ctrlSel.Get());
                rt->DrawRoundedRectangle(D2D1::RoundedRect(rSearchBtn, 8, 8), border.Get(), 1.0f);
                ComPtr<ID2D1SolidColorBrush> fgS;
                rt->CreateSolidColorBrush(hotS ? p.accent : p.text, fgS.GetAddressOf());
                Text(L"搜索", rSearchBtn.left, rSearchBtn.top, rSearchBtn.right - rSearchBtn.left,
                     rSearchBtn.bottom - rSearchBtn.top, fSmall.Get(), fgS.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }

        // 卡 1.5：底部开关卡（40 高）：超关注页 =「只弹超关注名单」，内容页 =「免打扰会话也提醒」，
        // 不显示页 =「触发会话中的内容时会提醒」（不显示名单的唯一破例）
        if (mode == kWatched || mode == kContent || mode == kMuted) {
            ComPtr<ID2D1SolidColorBrush> off;
            rt->CreateSolidColorBrush(dark ? D2D1::ColorF(0x4A / 255.0f, 0x4A / 255.0f, 0x4A / 255.0f)
                                           : D2D1::ColorF(0xC9 / 255.0f, 0xC9 / 255.0f, 0xC9 / 255.0f),
                                    off.GetAddressOf());
            rt->FillRoundedRectangle(D2D1::RoundedRect(rWatchCard, 8, 8), card.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rWatchCard, 8, 8), border.Get(), 1.0f);
            const wchar_t* togLabel = mode == kContent   ? L"免打扰会话也提醒"
                                      : mode == kMuted   ? L"收到会话中的内容时会提醒"
                                                          : L"只弹超关注名单";
            Text(togLabel, cardX + 16, rWatchCard.top, 220,
                 rWatchCard.bottom - rWatchCard.top, fBody.Get(), text.Get());
            DrawToggle(rWatchOnly.left, (rWatchOnly.top + rWatchOnly.bottom) / 2,
                       mode == kContent   ? st.superRemind
                       : mode == kMuted   ? st.muteKwNotify
                                          : st.watchOnly, p, off.Get());
        }

        // 卡 2：名单（关键词行 + 会话行）
        rt->FillRoundedRectangle(D2D1::RoundedRect(rMuteCard, 8, 8), card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(rMuteCard, 8, 8), border.Get(), 1.0f);
        if (rows_.empty()) {
            const wchar_t* emptyTitle = mode == kProcs   ? L"还没有添加微信进程"
                                        : mode == kContent ? L"还没有添加关键词"
                                                          : L"还没有可列出的会话";
            const wchar_t* emptyHint = mode == kProcs   ? L"在上面输入多开进程的 exe 名"
                                        : mode == kContent ? L"在上面输入消息里的关键词，出现即提醒"
                                                          : L"也可以直接在上面添加关键词";
            Text(emptyTitle, cardX, (rMuteCard.top + rMuteCard.bottom) / 2 - 12, cardW, 24, fBody.Get(), text.Get(),
                 DWRITE_TEXT_ALIGNMENT_CENTER);
            Text(emptyHint, cardX, rMuteCard.top + 42, cardW, 22, fSmall.Get(), sub.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
        } else {
            for (int i = 0; i < int(rMuteRow.size()); ++i) {
                const int index = muteScroll + i;
                if (index >= int(rows_.size()))
                    break;
                const MuteRow& row = rows_[size_t(index)];
                if (hover == kMuteRow0 + i)
                    rt->FillRoundedRectangle(D2D1::RoundedRect(rMuteRow[i], 8, 8), hoverBrush.Get());

                float left = rMuteRow[i].left + 10;
                if (row.keyword && mode != kProcs) {
                    // 关键词行：一个小标签 + 文字 + 右侧 ×
                    // 标签文字按页区分：超关注 / 不显示匹配的都是会话名 →「会话」；内容页匹配消息正文 →「内容」
                    const wchar_t* tagText = mode == kContent ? L"内容" : L"会话";
                    const D2D1_RECT_F tag = D2D1::RectF(left, (rMuteRow[i].top + rMuteRow[i].bottom) / 2 - 8, left + 44,
                                                        (rMuteRow[i].top + rMuteRow[i].bottom) / 2 + 8);
                    rt->FillRoundedRectangle(D2D1::RoundedRect(tag, 4, 4), ctrlBg.Get());
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(tag, 4, 4), border.Get(), 1.0f);
                    Text(tagText, tag.left, tag.top, tag.right - tag.left, tag.bottom - tag.top, fSmall.Get(), sub.Get(),
                         DWRITE_TEXT_ALIGNMENT_CENTER);
                    left = tag.right + 8;
                }
                ComPtr<ID2D1SolidColorBrush> fg;
                rt->CreateSolidColorBrush(p.text, fg.GetAddressOf());
                TextClipped(row.text, left, rMuteRow[i].top, rMuteRow[i].right - left - 40,
                            rMuteRow[i].bottom - rMuteRow[i].top, fBody.Get(), fg.Get());

                if (row.keyword) {
                    ComPtr<ID2D1SolidColorBrush> x;
                    rt->CreateSolidColorBrush(hover == kMuteRow0 + i ? p.text : p.sub, x.GetAddressOf());
                    const float cx = rMuteRow[i].right - 16, cy = (rMuteRow[i].top + rMuteRow[i].bottom) / 2;
                    rt->DrawLine(D2D1::Point2F(cx - 4, cy - 4), D2D1::Point2F(cx + 4, cy + 4), x.Get(), 1.4f);
                    rt->DrawLine(D2D1::Point2F(cx + 4, cy - 4), D2D1::Point2F(cx - 4, cy + 4), x.Get(), 1.4f);
                } else {
                    DrawCheck(rMuteRow[i].right - 32, (rMuteRow[i].top + rMuteRow[i].bottom) / 2,
                              ChatNameMuted(List(), row.text), p);
                }
            }
        }

        // 名单长了给一根细滚动条，省掉原来那行「共 N 行」的说明
        if (rows_.size() > size_t(MuteRowsOf(mode))) {
            ComPtr<ID2D1SolidColorBrush> track, thumb;
            rt->CreateSolidColorBrush(p.border, track.GetAddressOf());
            rt->CreateSolidColorBrush(p.sub, thumb.GetAddressOf());
            const float tx = rMuteCard.right - 7;
            const float top = rMuteCard.top + 8, bot = rMuteCard.bottom - 8;
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(tx, top, tx + 3, bot), 1.5f, 1.5f), track.Get());
            const float frac = float(kMuteVisible) / float(rows_.size());
            const float thumbH = std::max(18.0f, (bot - top) * frac);
            const float span = (bot - top) - thumbH;
            const int maxScroll = std::max(1, int(rows_.size()) - kMuteVisible);
            const float ty = top + span * (float(muteScroll) / float(maxScroll));
            rScrollTrack = D2D1::RectF(tx, top, tx + 3, bot);
            rScrollThumb = D2D1::RectF(tx, ty, tx + 3, ty + thumbH);
            scrollTrackTop_ = top;
            scrollTrackBot_ = bot;
            scrollThumbH_ = thumbH;
            scrollSpan_ = span;
            scrollMax_ = maxScroll;
            thumb->SetColor(p.sub);
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(tx, ty, tx + 3, ty + thumbH), 1.5f, 1.5f), thumb.Get());
        } else {
            rScrollTrack = D2D1::RectF(-1, -1, -1, -1);
        }

        if (mode == kMuted || mode == kWatched) {
            // 卡 3：获取对话数（输入多少就取多少）——「会话中的内容」页不读会话，没有这张卡
            rt->FillRoundedRectangle(D2D1::RoundedRect(rCountCard, 8, 8), card.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rCountCard, 8, 8), border.Get(), 1.0f);
            Text(L"获取数量", cardX + 16, rCountCard.top, 56, rCountCard.bottom - rCountCard.top, fBody.Get(), text.Get());
            DrawInput(rCountField, 2, rowsText, p);
            Text(L"行", rCountField.right + 6, rCountField.top, 18, rCountField.bottom - rCountField.top, fBody.Get(), sub.Get());
            {
                // 读到了多少条：刷新后数字会变，用户能一眼看出刷新生效没有（0 = 微信没开或读不到）
                const size_t got = size_t(std::ranges::count_if(rows_, [](const MuteRow& r) { return !r.keyword; }));
                const std::wstring hint = L"已读 " + std::to_wstring(got);
                Text(hint, rCountRefresh.left - 64, rCountCard.top, 56, rCountCard.bottom - rCountCard.top, fSmall.Get(),
                     sub.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
            }
            {
                // 刷新：重新读一遍微信的会话列表（不必等自动刷新）
                const bool hot = hover == kCountRefresh;
                const bool busy = GetTickCount64() < refreshUntil_;
                rt->FillRoundedRectangle(D2D1::RoundedRect(rCountRefresh, 8, 8), hot ? ctrlBg.Get() : ctrlSel.Get());
                rt->DrawRoundedRectangle(D2D1::RoundedRect(rCountRefresh, 8, 8), border.Get(), 1.0f);
                ComPtr<ID2D1SolidColorBrush> fg;
                rt->CreateSolidColorBrush(hot ? p.accent : (busy ? p.accent : p.text), fg.GetAddressOf());
                Text(busy ? L"刷新中" : L"刷新", rCountRefresh.left, rCountRefresh.top,
                     rCountRefresh.right - rCountRefresh.left, rCountRefresh.bottom - rCountRefresh.top, fSmall.Get(),
                     fg.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        } else if (mode == kProcs) {
            // 进程页底部说明：默认的两种进程名不用加，永远识别（拆两行，NO_WRAP 不会自动折行）
            Text(L"Weixin.exe / WeChat.exe 默认就认。", cardX + 2, float(H - 52), cardW - 4, 20, fSmall.Get(), sub.Get());
            Text(L"这里只加多开后改名的进程，不用带 .exe。", cardX + 2, float(H - 30), cardW - 4, 20, fSmall.Get(), sub.Get());
        }
    } else if (mode == kPrivacy) {
        const float cardX = ContentX(), cardW = ContentW();
        // 我的昵称卡（从样式页搬来）：认「@昵称」用 + @我时会提醒开关
        rt->FillRoundedRectangle(D2D1::RoundedRect(rMyNamesCard, 8, 8), card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(rMyNamesCard, 8, 8), border.Get(), 1.0f);
        Text(L"我的昵称", cardX + 16, rMyNamesCard.top + 8, 120, 28, fBody.Get(), text.Get());
        Text(L"多个用 | 分隔 打空格即可", cardX + cardW - 16 - 176, rMyNamesCard.top + 8, 176, 28, fSmall.Get(),
             sub.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
        rt->FillRoundedRectangle(D2D1::RoundedRect(rMyNamesBox, 8, 8), ctrlBg.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(rMyNamesBox, 8, 8), editFocused_ ? accent.Get() : border.Get(),
                                 editFocused_ ? 1.6f : 1.0f);
        if (EditIsEmpty())
            Text(L"请输入微信昵称 | 群内昵称", rMyNamesBox.left + 9, rMyNamesBox.top,
                 rMyNamesBox.right - rMyNamesBox.left - 18, rMyNamesBox.bottom - rMyNamesBox.top, fSmall.Get(),
                 sub.Get());
        ComPtr<ID2D1SolidColorBrush> off;
        rt->CreateSolidColorBrush(dark ? D2D1::ColorF(0x4A / 255.0f, 0x4A / 255.0f, 0x4A / 255.0f)
                                       : D2D1::ColorF(0xC9 / 255.0f, 0xC9 / 255.0f, 0xC9 / 255.0f),
                                  off.GetAddressOf());
        Text(L"@我时会提醒", cardX + 16, rMyNamesCard.top + 68, 220, 28, fBody.Get(), text.Get());
        DrawToggle(rTog[3].left, (rTog[3].top + rTog[3].bottom) / 2, st.notifyAtMe, p, off.Get());
        // v2.7：通知显示内容，去掉灰字分区标签，就一张卡
        rt->FillRoundedRectangle(D2D1::RoundedRect(rNotiCard, 8, 8), card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(rNotiCard, 8, 8), border.Get(), 1.0f);
        const wchar_t* labels[3] = {L"显示通知内容", L"显示头像", L"显示消息"};
        const bool values[3] = {st.notifyDetail, st.notifyAvatar, st.notifyContent};
        const int slots[3] = {9, 13, 14};
        for (int i = 0; i < 3; ++i) {
            Text(labels[i], cardX + 16, rNotiCard.top + 9 + i * 40, 220, 40, fBody.Get(), text.Get());
            DrawToggle(rTog[slots[i]].left, (rTog[slots[i]].top + rTog[slots[i]].bottom) / 2, values[i], p, off.Get());
        }
        // 卡 3：提醒范围的前 5 项（从规则页搬来）
        if (rRangeCard.bottom > rRangeCard.top) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(rRangeCard, 8, 8), card.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rRangeCard, 8, 8), border.Get(), 1.0f);
            static const wchar_t* rangeLabels[5] = {L"随系统不显示通知", L"全屏时不显示通知", L"勿扰时@我会通知",
                                                     L"悬停时不消失通知", L"不显示公众号通知"};
            // 注意不能加 static：static 局部数组只在首次 Paint 初始化一次，
            // 之后永远画面板打开那一刻的旧值（通知页 5 开关「点了没反应」的真凶）
            const bool rangeValues[5] = {st.dndSystem,  st.dndFullscreen, st.atMeBreakDnd,
                                         st.pauseOnHover, st.blockOfficial};
            for (int i = 0; i < 5; ++i) {
                const int slot = kNotiRange[i];
                Text(rangeLabels[i], cardX + 16, rRangeCard.top + 9 + i * 40, 220, 40, fBody.Get(), text.Get());
                DrawToggle(rTog[slot].left, (rTog[slot].top + rTog[slot].bottom) / 2, rangeValues[i], p, off.Get());
            }
        }
    } else if (mode == kSources) {
        const float cardX = ContentX(), cardW = ContentW();
        // 卡 0（页面第一行）：名称位置（从样式页搬来）——标题 + 四段按钮
        if (rSourcePosCard.bottom > rSourcePosCard.top) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(rSourcePosCard, 8, 8), card.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rSourcePosCard, 8, 8), border.Get(), 1.0f);
            Text(L"名称位置", rTitleName.left, rTitleName.top, 56, rTitleName.bottom - rTitleName.top, fBody.Get(),
                 text.Get());
            static const wchar_t* nameLabels[4] = {L"会话前", L"会话后", L"标题栏", L"时间旁"};
            const D2D1_RECT_F all =
                D2D1::RectF(rNamePos[0].left, rNamePos[0].top, rNamePos[3].right, rNamePos[0].bottom);
            rt->FillRoundedRectangle(D2D1::RoundedRect(all, 8, 8), ctrlBg.Get());
            for (int i = 0; i < 4; ++i) {
                const D2D1_RECT_F& r = rNamePos[i];
                const bool sel = st.sourceTitlePos == i;
                if (sel) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(r, 8, 8), ctrlSel.Get());
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(r, 8, 8), border.Get(), 1.0f);
                }
                ComPtr<ID2D1SolidColorBrush> fg;
                rt->CreateSolidColorBrush(sel ? p.accent : (hover == kSourcePos0 + i ? p.text : p.sub), fg.GetAddressOf());
                Text(nameLabels[i], r.left, r.top, r.right - r.left, r.bottom - r.top, fSmall.Get(), fg.Get(),
                     DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }
        // 顶部说明卡
        rt->FillRoundedRectangle(D2D1::RoundedRect(rSourceCard, 8, 8), card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(rSourceCard, 8, 8), border.Get(), 1.0f);
        Text(L"自定义微信通知名", cardX + 16, rSourceCard.top + 6, cardW - 120, 18, fBody.Get(), text.Get());
        Text(L"只读取在前台的微信", cardX + 16, rSourceCard.top + 26, cardW - 120, 16,
             fSmall.Get(), sub.Get());
        Text(L"双击列表给微信起名", cardX + 16, rSourceCard.top + 44, cardW - 120, 16, fSmall.Get(), sub.Get());
        Text(L"单击头像可添加图片", cardX + 16, rSourceCard.top + 62, cardW - 120, 16, fSmall.Get(), sub.Get());
        // 识别 / 测试识别两个按钮（右侧竖排）
        {
            const bool hot = hover == kSourceDetect;
            rt->FillRoundedRectangle(D2D1::RoundedRect(rSourceDetect, 8, 8), hot ? ctrlSel.Get() : ctrlBg.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rSourceDetect, 8, 8), border.Get(), 1.0f);
            ComPtr<ID2D1SolidColorBrush> fg;
            rt->CreateSolidColorBrush(hot ? p.accent : p.text, fg.GetAddressOf());
            Text(L"识别微信", rSourceDetect.left, rSourceDetect.top, rSourceDetect.right - rSourceDetect.left,
                 rSourceDetect.bottom - rSourceDetect.top, fSmall.Get(), fg.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
        }
        {
            const bool hot = hover == kSourceTest;
            rt->FillRoundedRectangle(D2D1::RoundedRect(rSourceTest, 8, 8), hot ? ctrlSel.Get() : ctrlBg.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rSourceTest, 8, 8), border.Get(), 1.0f);
            ComPtr<ID2D1SolidColorBrush> fg;
            rt->CreateSolidColorBrush(hot ? p.accent : p.text, fg.GetAddressOf());
            Text(L"识别测试", rSourceTest.left, rSourceTest.top, rSourceTest.right - rSourceTest.left,
                 rSourceTest.bottom - rSourceTest.top, fSmall.Get(), fg.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
        }

        // 来源列表
        rt->FillRoundedRectangle(D2D1::RoundedRect(rMuteCard, 8, 8), card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(rMuteCard, 8, 8), border.Get(), 1.0f);
        if (sources_.empty()) {
            if (!sourceDetectDone_) {
                // 还没识别过：提示先点识别
                Text(L"点击识别微信开始识别", cardX, rMuteCard.top + 18, cardW, 24, fBody.Get(), text.Get(),
                     DWRITE_TEXT_ALIGNMENT_CENTER);
            } else {
                // 识别过了但列表还是空：识别不到的提示
                Text(L"识别不到可列出的微信", cardX, rMuteCard.top + 18, cardW, 24, fBody.Get(), text.Get(),
                     DWRITE_TEXT_ALIGNMENT_CENTER);
                Text(L"请检查微信窗口是否在前台", cardX, rMuteCard.top + 42, cardW, 20, fSmall.Get(), sub.Get(),
                     DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        } else {
            for (int i = 0; i < int(rSourceRow.size()); ++i) {
                const int index = muteScroll + i;
                if (index >= int(sources_.size()))
                    break;
                const SourceEntry& src = sources_[size_t(index)];
                const D2D1_RECT_F& r = rSourceRow[i];
                const bool sel = index == sourceSel_;
                if (sel)
                    rt->FillRoundedRectangle(D2D1::RoundedRect(r, 8, 8), dark ? ctrlSel.Get() : ctrlBg.Get());
                else if (hover == kSourceRow0 + i)
                    rt->FillRoundedRectangle(D2D1::RoundedRect(r, 8, 8), hoverBrush.Get());
                ComPtr<ID2D1SolidColorBrush> fg;
                rt->CreateSolidColorBrush(sel ? p.accent : p.text, fg.GetAddressOf());
                // 行首小头像：头像页给该来源（标题/锚点会话名）绑定了头像就不替换；没绑定才用来源图
                const float mid = (r.top + r.bottom) / 2;
                const D2D1_RECT_F av = D2D1::RectF(r.left + 8, mid - 11, r.left + 30, mid + 11);
                std::wstring avPath = AvatarFileOf(st, !src.title.empty() ? src.title : src.anchor);
                if (avPath.empty())
                    avPath = src.image;
                ID2D1Bitmap* bmp = AvatarBmp(avPath);
                if (bmp) {
                    rt->DrawBitmap(bmp, av, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                } else {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(av, 8, 8), ctrlBg.Get());
                    ComPtr<ID2D1SolidColorBrush> glyph;
                    rt->CreateSolidColorBrush(p.sub, glyph.GetAddressOf());
                    const float acx = (av.left + av.right) / 2, acy = (av.top + av.bottom) / 2;
                    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(acx, acy - 3.5f), 3.0f, 3.0f), glyph.Get());
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(acx - 6, acy + 1.5f, acx + 6, acy + 8), 3, 3),
                                             glyph.Get());
                }
                // 主行：标题（没填就显示 pid / exe）
                std::wstring main = src.title.empty() ? (L"#" + std::to_wstring(src.pid) + L"  " + src.exe) : src.title;
                TextClipped(main, av.right + 8, r.top, r.right - av.right - 8 - 100, r.bottom - r.top, fBody.Get(), fg.Get());
                // 右侧状态：图片✓ / 锚点（勾选框再往左）
                ComPtr<ID2D1SolidColorBrush> dim;
                rt->CreateSolidColorBrush(p.sub, dim.GetAddressOf());
                std::wstring status = src.image.empty() ? L"" : L"图✓";
                if (!src.anchor.empty())
                    status += std::wstring(status.empty() ? L"" : L" ") + L"锚";
                Text(status, r.right - 100, r.top, 44, r.bottom - r.top, fSmall.Get(), dim.Get(),
                     DWRITE_TEXT_ALIGNMENT_TRAILING);
                // 「显示通知」勾选框（× 左边）：勾上才弹这个实例的通知卡。勾 = 绿框对勾，不勾 = 空灰框
                {
                    const float tcx = r.right - 40, tcy = (r.top + r.bottom) / 2, half = 6.0f;
                    const bool on = src.notify;
                    const bool hotTog = hover == kSourceNotif0 + i;
                    ComPtr<ID2D1SolidColorBrush> tB;
                    rt->CreateSolidColorBrush(on ? p.accent : p.sub, tB.GetAddressOf());
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(tcx - half, tcy - half, tcx + half, tcy + half), 3, 3),
                                             tB.Get(), on ? 1.4f : 1.0f);
                    if (on) {
                        rt->DrawLine(D2D1::Point2F(tcx - 3, tcy + 0.5f), D2D1::Point2F(tcx - 1, tcy + 2.5f), tB.Get(), 1.6f);
                        rt->DrawLine(D2D1::Point2F(tcx - 1, tcy + 2.5f), D2D1::Point2F(tcx + 3.5f, tcy - 2.5f), tB.Get(), 1.6f);
                    }
                    if (hotTog)
                        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(tcx - 8, tcy - 8, tcx + 8, tcy + 8), 4, 4),
                                                 border.Get(), 1.0f);
                }
                // 行尾 ×：删除该来源（悬停变绿）
                {
                    const D2D1_RECT_F xr = D2D1::RectF(r.right - 26, r.top + 4, r.right - 8, r.bottom - 4);
                    const bool xhot = hover == kSourceRowX0 + i;
                    ComPtr<ID2D1SolidColorBrush> xf;
                    rt->CreateSolidColorBrush(xhot ? p.accent : (sel ? p.text : p.sub), xf.GetAddressOf());
                    const float xc = (xr.left + xr.right) / 2, yc = (xr.top + xr.bottom) / 2, k = 4.5f;
                    rt->DrawLine(D2D1::Point2F(xc - k, yc - k), D2D1::Point2F(xc + k, yc + k), xf.Get(), 1.6f);
                    rt->DrawLine(D2D1::Point2F(xc - k, yc + k), D2D1::Point2F(xc + k, yc - k), xf.Get(), 1.6f);
                }
            }
        }

        // 「名称位置」四个选项已搬到样式页，这里不再画位置卡

        // 额外进程名卡（页面最下面）：标签行 / 标签行 chips / 输入框行，互不重叠。
        {
            const D2D1_RECT_F& procCard = rSourceProcCard;
            rt->FillRoundedRectangle(D2D1::RoundedRect(procCard, 8, 8), card.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(procCard, 8, 8), border.Get(), 1.0f);
            Text(L"额外进程名", cardX + 8, procCard.top + 6, 100, 16, fSmall.Get(), text.Get());
            Text(L"多开改名时填全称 不带.exe", cardX + 96, procCard.top + 6, cardW - 104, 16, fSmall.Get(),
                 sub.Get());
            // 输入框
            ComPtr<ID2D1SolidColorBrush> ctrlBgB, borderB;
            rt->CreateSolidColorBrush(p.ctrlBg, ctrlBgB.GetAddressOf());
            rt->CreateSolidColorBrush(p.border, borderB.GetAddressOf());
            rt->FillRoundedRectangle(D2D1::RoundedRect(rSourceProcBox, 8, 8), ctrlBgB.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rSourceProcBox, 8, 8), borderB.Get(), 1.0f);
            if (!sourceProcText_.empty()) {
                ComPtr<ID2D1SolidColorBrush> fgB;
                rt->CreateSolidColorBrush(p.text, fgB.GetAddressOf());
                TextClipped(sourceProcText_, rSourceProcBox.left + 6, rSourceProcBox.top,
                            rSourceProcBox.right - rSourceProcBox.left - 12,
                            rSourceProcBox.bottom - rSourceProcBox.top, fSmall.Get(), fgB.Get());
            } else {
                ComPtr<ID2D1SolidColorBrush> dim;
                rt->CreateSolidColorBrush(p.sub, dim.GetAddressOf());
                Text(L"如 Weixi1", rSourceProcBox.left + 6, rSourceProcBox.top,
                     rSourceProcBox.right - rSourceProcBox.left - 12,
                     rSourceProcBox.bottom - rSourceProcBox.top, fSmall.Get(), dim.Get());
            }
            // 添加按钮
            {
                const bool hot = hover == kSourceProcAdd;
                rt->FillRoundedRectangle(D2D1::RoundedRect(rSourceProcAdd, 8, 8), hot ? ctrlSel.Get() : ctrlBg.Get());
                rt->DrawRoundedRectangle(D2D1::RoundedRect(rSourceProcAdd, 8, 8), border.Get(), 1.0f);
                ComPtr<ID2D1SolidColorBrush> fgB;
                rt->CreateSolidColorBrush(hot ? p.accent : p.text, fgB.GetAddressOf());
                Text(L"添加", rSourceProcAdd.left, rSourceProcAdd.top, rSourceProcAdd.right - rSourceProcAdd.left,
                     rSourceProcAdd.bottom - rSourceProcAdd.top, fSmall.Get(), fgB.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
            }
            // 已添加的进程名标签：名字，右侧 × 删除（悬停 × 变红）。超宽可水平滚动，
            // 用裁剪把滚出可视区的部分藏掉，再画 ◀▶ 滚动按钮。
            const float chipRowTop = rProcChip.empty() ? procCard.top + 26 : rProcChip.front().top;
            {
                const D2D1_RECT_F clip = D2D1::RectF(cardX + 4, chipRowTop, procChipRight_ + 4, chipRowTop + 26);
                rt->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_ALIASED);
                for (int i = 0; i < int(rProcChip.size()); ++i) {
                    const D2D1_RECT_F& r = rProcChip[size_t(i)];
                    if (r.right < clip.left || r.left > clip.right)
                        continue;
                    const bool hot = hover == kSourceChipX0 + i;
                    rt->FillRoundedRectangle(D2D1::RoundedRect(r, 8, 8), hot ? hoverBrush.Get() : ctrlBg.Get());
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(r, 8, 8), border.Get(), 1.0f);
                    ComPtr<ID2D1SolidColorBrush> fgB;
                    rt->CreateSolidColorBrush(p.text, fgB.GetAddressOf());
                    Text(st.wechatProcs[size_t(i)], r.left + 6, r.top, r.right - r.left - 20, r.bottom - r.top,
                         fSmall.Get(), fgB.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
                    ComPtr<ID2D1SolidColorBrush> xB;
                    rt->CreateSolidColorBrush(hot ? D2D1::ColorF(0.82f, 0.28f, 0.25f) : p.sub, xB.GetAddressOf());
                    const float xc = r.right - 10, yc = (r.top + r.bottom) / 2;
                    rt->DrawLine(D2D1::Point2F(xc - 3.5f, yc - 3.5f), D2D1::Point2F(xc + 3.5f, yc + 3.5f), xB.Get(), 1.6f);
                    rt->DrawLine(D2D1::Point2F(xc - 3.5f, yc + 3.5f), D2D1::Point2F(xc + 3.5f, yc - 3.5f), xB.Get(), 1.6f);
                }
                rt->PopAxisAlignedClip();
                // ◀▶ 滚动按钮（只有放不下时才出现）
                auto scrollBtn = [&](const D2D1_RECT_F& r, const wchar_t* glyph, int hit, bool dimmed) {
                    const bool hot = hover == hit;
                    ComPtr<ID2D1SolidColorBrush> fgB;
                    rt->CreateSolidColorBrush(dimmed ? p.sub : (hot ? p.accent : p.text), fgB.GetAddressOf());
                    Text(glyph, r.left, r.top, r.right - r.left, r.bottom - r.top, fBody.Get(), fgB.Get(),
                         DWRITE_TEXT_ALIGNMENT_CENTER);
                };
                if (rSourceProcPrev.right > rSourceProcPrev.left)
                    scrollBtn(rSourceProcPrev, L"<", kSourceProcPrev, procScroll_ <= 0.5f);
                if (rSourceProcNext.right > rSourceProcNext.left)
                    scrollBtn(rSourceProcNext, L">", kSourceProcNext, procScroll_ >= procScrollMax_ - 0.5f);
            }
        }

        // 底部绿色状态提示已按用户要求移除（额外进程名卡改成贴底）

        // 标题小窗（模态，一键清空确认框同款风格）：遮罩 + 卡片 + 输入框底 + 取消/保存
        if (sourceModal_) {
            RECT wr{};
            GetClientRect(hwnd, &wr);
            ComPtr<ID2D1SolidColorBrush> veil;
            rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0.45f), veil.GetAddressOf());
            rt->FillRectangle(D2D1::RectF(0, 0, float(wr.right), float(wr.bottom)), veil.Get());
            const float dlgX = rSourceModal.left, dlgY = rSourceModal.top;
            rt->FillRoundedRectangle(D2D1::RoundedRect(rSourceModal, 8, 8), card.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rSourceModal, 8, 8), border.Get(), 1.0f);
            Text(L"给这个微信起通知名", dlgX + 20, dlgY + 16, 220, 28, fTitle.Get(), text.Get());
            ComPtr<ID2D1SolidColorBrush> ctrlBgB, borderB;
            rt->CreateSolidColorBrush(p.ctrlBg, ctrlBgB.GetAddressOf());
            rt->CreateSolidColorBrush(p.border, borderB.GetAddressOf());
            // 两个框的灰色小标签：左边「通知名」左对齐；右边「分隔符」与窄框居中对齐
            Text(L"通知名", rSourceModalField.left + 2, dlgY + 48, 120, 18, fSmall.Get(), sub.Get());
            Text(L"分隔符", rSourceModalSep.left, dlgY + 48, rSourceModalSep.right - rSourceModalSep.left, 18,
                 fSmall.Get(), sub.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
            for (const D2D1_RECT_F& box : {rSourceModalField, rSourceModalSep}) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(box, 8, 8), ctrlBgB.Get());
                rt->DrawRoundedRectangle(D2D1::RoundedRect(box, 8, 8), borderB.Get(), 1.0f);
            }
            // 分隔符框空着且没焦点时，EDIT 是收起的，这里补一个占位提示
            if (st.sourceSep.empty() || st.sourceSep == L" ")
                if (!sepEdit_ || GetFocus() != sepEdit_)
                    Text(L"空格", rSourceModalSep.left, rSourceModalSep.top, rSourceModalSep.right - rSourceModalSep.left,
                         rSourceModalSep.bottom - rSourceModalSep.top, fSmall.Get(), sub.Get(),
                         DWRITE_TEXT_ALIGNMENT_CENTER);
            auto dlgBtn = [&](const D2D1_RECT_F& r, const wchar_t* label, bool hot, bool danger) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(r, 8, 8), hot ? ctrlBg.Get() : card.Get());
                rt->DrawRoundedRectangle(D2D1::RoundedRect(r, 8, 8), border.Get(), 1.0f);
                ComPtr<ID2D1SolidColorBrush> fg;
                rt->CreateSolidColorBrush(danger ? p.accent : p.text, fg.GetAddressOf());
                Text(label, r.left, r.top, r.right - r.left, r.bottom - r.top, fBody.Get(), fg.Get(),
                     DWRITE_TEXT_ALIGNMENT_CENTER);
            };
            dlgBtn(rSourceModalNo, L"取消", hover == kSourceModalNo, false);
            dlgBtn(rSourceModalOk, L"保存", hover == kSourceModalOk, true);
        }
    } else {
        const float cardX = ContentX(), cardW = ContentW();
        auto drawCard = [&](float y, float h) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cardX, y, cardX + cardW, y + h), 8, 8), card.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cardX, y, cardX + cardW, y + h), 8, 8), border.Get(), 1.0f);
        };

        // 大卡：标签在左、按钮在右四组（通知模式/主题模式/通知位置/弹出样式）+ 时间/张数
        // 位置一律从 Layout() 存下的矩形反推：绘制和命中用的是同一套坐标，不会再错行
        const float cardTop = 68;
        drawCard(cardTop, rCards.bottom + 11 - cardTop);

        // 行 1：通知模式（标签在左）
        Text(L"通知模式", rTitleMode.left, rTitleMode.top + 8, rTitleMode.right - rTitleMode.left, 18, fBody.Get(), text.Get());
        // 行 2：卡片 / 胶囊 / 系统 / 自定义（四段铺满整行）
        {
            const D2D1_RECT_F all = D2D1::RectF(rMode[0].left, rMode[0].top, rMode[3].right, rMode[0].bottom);
            rt->FillRoundedRectangle(D2D1::RoundedRect(all, 8, 8), ctrlBg.Get());
            const wchar_t* labels[4] = {L"卡片", L"胶囊", L"系统", L"自定义"};
            const int renderOf[4] = {0, 2, 1, 3}; // 位置 → render 值（Mac 和系统互换了位置）
            for (int i = 0; i < 4; ++i) {
                const bool on = st.render == renderOf[i];
                if (on) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(rMode[i], 8, 8), ctrlSel.Get());
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(rMode[i], 8, 8), border.Get(), 1.0f);
                }
                ComPtr<ID2D1SolidColorBrush> fg;
                rt->CreateSolidColorBrush(on ? p.accent : (hover == kRowCard + i ? p.text : p.sub), fg.GetAddressOf());
                Text(labels[i], rMode[i].left, rMode[i].top, rMode[i].right - rMode[i].left, rMode[i].bottom - rMode[i].top,
                     fSmall.Get(), fg.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }

        // 行 2：主题模式（标签在左）
        Text(L"主题模式", rTitleTheme.left, rTitleTheme.top + 8, rTitleTheme.right - rTitleTheme.left, 18, fBody.Get(), text.Get());
        // 行 4：浅色 / 深色 / 系统 / 随背景（四段铺满整行）
        {
            const D2D1_RECT_F all = D2D1::RectF(rSeg[0].left, rSeg[0].top, rSeg[3].right, rSeg[0].bottom);
            rt->FillRoundedRectangle(D2D1::RoundedRect(all, 8, 8), ctrlBg.Get());
            const wchar_t* labels[4] = {L"浅色", L"深色", L"系统", L"随背景"};
            const int themeOf[4] = {1, 2, 0, 3};
            for (int i = 0; i < 4; ++i) {
                const bool on = st.theme == themeOf[i];
                if (on) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(rSeg[i], 8, 8), ctrlSel.Get());
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(rSeg[i], 8, 8), border.Get(), 1.0f);
                }
                ComPtr<ID2D1SolidColorBrush> fg;
                rt->CreateSolidColorBrush(on ? p.accent : (hover == kSegLight + i ? p.text : p.sub), fg.GetAddressOf());
                Text(labels[i], rSeg[i].left, rSeg[i].top, rSeg[i].right - rSeg[i].left, rSeg[i].bottom - rSeg[i].top,
                     fSmall.Get(), fg.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }

        // 通知位置（标签在左，跨两行垂直居中）
        {
            const float labelY = rTitlePos.top + (rTitlePos.bottom - rTitlePos.top - 18) / 2;
            Text(L"通知位置", rTitlePos.left, labelY, rTitlePos.right - rTitlePos.left, 18, fBody.Get(), text.Get());
        }
        // 两行 7 格：第一行 左上/左下/右上/右下，第二行 中上/中下/任意位置（原「自定义位置」并入此处）
        {
            const D2D1_RECT_F all1 = D2D1::RectF(rCorner[0].left, rCorner[0].top, rCorner[3].right, rCorner[0].bottom);
            const D2D1_RECT_F all2 = D2D1::RectF(rCorner[4].left, rCorner[4].top, rCustomPos.right, rCorner[4].bottom);
            rt->FillRoundedRectangle(D2D1::RoundedRect(all1, 8, 8), ctrlBg.Get());
            rt->FillRoundedRectangle(D2D1::RoundedRect(all2, 8, 8), ctrlBg.Get());
            const wchar_t* labels[6] = {L"左上", L"左下", L"右上", L"右下", L"中上", L"中下"};
            const int cornerOf[6] = {0, 3, 2, 1, 4, 5};
            const bool locked = st.customPos; // 「任意位置」生效时六个位置互斥失效：置灰、不显示选中态
            const D2D1_COLOR_F disabled = D2D1::ColorF(p.sub.r, p.sub.g, p.sub.b, 0.45f * p.sub.a);
            for (int i = 0; i < 6; ++i) {
                const bool on = !locked && st.corner == cornerOf[i];
                if (on) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(rCorner[i], 8, 8), ctrlSel.Get());
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(rCorner[i], 8, 8), border.Get(), 1.0f);
                }
                ComPtr<ID2D1SolidColorBrush> fg;
                rt->CreateSolidColorBrush(on ? p.accent : (locked ? disabled : (hover == kCorner0 + i ? p.text : p.sub)),
                                          fg.GetAddressOf());
                Text(labels[i], rCorner[i].left, rCorner[i].top, rCorner[i].right - rCorner[i].left,
                     rCorner[i].bottom - rCorner[i].top, fSmall.Get(), fg.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
            }
            // 第 7 格「任意位置」：复用 kCustomPos 命中/开关逻辑，样式与其余格一致
            {
                const bool on = st.customPos;
                if (on) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(rCustomPos, 8, 8), ctrlSel.Get());
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(rCustomPos, 8, 8), border.Get(), 1.0f);
                }
                ComPtr<ID2D1SolidColorBrush> fg;
                rt->CreateSolidColorBrush(on ? p.accent : (hover == kCustomPos ? p.text : p.sub), fg.GetAddressOf());
                Text(L"任意位置", rCustomPos.left, rCustomPos.top, rCustomPos.right - rCustomPos.left,
                     rCustomPos.bottom - rCustomPos.top, fSmall.Get(), fg.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }

        // 行 4：弹出样式（平铺展开 / 堆叠翻页）——替代原托盘里的两个堆叠入口
        Text(L"弹出样式", rTitlePopup.left, rTitlePopup.top + 8, rTitlePopup.right - rTitlePopup.left, 18, fBody.Get(), text.Get());
        {
            const D2D1_RECT_F all = D2D1::RectF(rPopup[0].left, rPopup[0].top, rPopup[1].right, rPopup[0].bottom);
            rt->FillRoundedRectangle(D2D1::RoundedRect(all, 8, 8), ctrlBg.Get());
            const wchar_t* labels[2] = {L"平铺展开", L"堆叠翻页"};
            for (int i = 0; i < 2; ++i) {
                const bool on = i ? st.stackPaging : !st.stackPaging;
                if (on) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(rPopup[i], 8, 8), ctrlSel.Get());
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(rPopup[i], 8, 8), border.Get(), 1.0f);
                }
                ComPtr<ID2D1SolidColorBrush> fg;
                rt->CreateSolidColorBrush(on ? p.accent : (hover == kPopupFlat + i ? p.text : p.sub), fg.GetAddressOf());
                Text(labels[i], rPopup[i].left, rPopup[i].top, rPopup[i].right - rPopup[i].left,
                     rPopup[i].bottom - rPopup[i].top, fSmall.Get(), fg.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }

        // 末行：消息显示（右侧是竖着跨两行的「效果测试」）
        Text(L"消息显示", cardX + 16, rSec.top, 150, 28, fBody.Get(), text.Get());
        DrawInput(rSec, 1, secText, p);
        Text(L"秒", rSec.right + 4, rSec.top, 18, rSec.bottom - rSec.top, fBody.Get(), sub.Get());

        // 行 8：同屏最多
        Text(L"同屏最多", cardX + 16, rCards.top, 150, 28, fBody.Get(), text.Get());
        DrawInput(rCards, 3, cardsText, p);
        Text(L"张", rCards.right + 4, rCards.top, 18, rCards.bottom - rCards.top, fBody.Get(), sub.Get());

        // 右侧竖条：效果测试（原上半块「自定义位置」已并入通知位置按钮区）
        {
            const bool hot = hover == kTest;
            rt->FillRoundedRectangle(D2D1::RoundedRect(rTest, 8, 8), hot ? ctrlBg.Get() : ctrlSel.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rTest, 8, 8), border.Get(), 1.0f);
            ComPtr<ID2D1SolidColorBrush> fg;
            rt->CreateSolidColorBrush(hot ? p.accent : p.text, fg.GetAddressOf());
            Text(L"效果测试", rTest.left, rTest.top, rTest.right - rTest.left, rTest.bottom - rTest.top, fSmall.Get(), fg.Get(),
                 DWRITE_TEXT_ALIGNMENT_CENTER);
        }

        // 卡 2：卡片外观（圆角 / 透明 / 模糊 / 阴影 / 高度 / 宽度）——滑块 + 实时数字
        drawCard(rLookCard.top, rLookCard.bottom - rLookCard.top);
        static const wchar_t* kSlideLabels[kSlideCount] = {L"圆角", L"透明", L"模糊", L"阴影", L"高度", L"宽度"};
        for (int i = 0; i < kSlideCount; ++i) {
            const float pitch = rSlideRow[i].bottom - rSlideRow[i].top;
            const int val = SlideValue(st, i);
            const bool mac = IsMacStyle(st);
            const int lo = SliderMin(i, mac), hi = SliderMax(i, mac);
            const D2D1_RECT_F& tr = rSlideTrack[i];
            Text(kSlideLabels[i], rSlideRow[i].left, rSlideRow[i].top, 56, pitch, fBody.Get(), text.Get());
            rt->FillRoundedRectangle(D2D1::RoundedRect(tr, 2, 2), ctrlBg.Get());
            const float t = float(val - lo) / float(std::max(1, hi - lo));
            const float kx = tr.left + t * (tr.right - tr.left);
            if (kx > tr.left)
                rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(tr.left, tr.top, kx, tr.bottom), 2, 2),
                                         accent.Get());
            const D2D1_POINT_2F kc = D2D1::Point2F(kx, (tr.top + tr.bottom) / 2);
            rt->FillEllipse(D2D1::Ellipse(kc, 7, 7), accent.Get());
            ComPtr<ID2D1SolidColorBrush> knob;
            rt->CreateSolidColorBrush(p.card, knob.GetAddressOf());
            rt->FillEllipse(D2D1::Ellipse(kc, 4.5f, 4.5f), knob.Get());
            // 数值可点击手动输入（focusField 5–10）：平时就是默认的尾部对齐文字，
            // 点到数字上才在原地弹一个小输入框（默认字体），单位始终画在框外右侧。
            if (focusField != 5 + i)
                slideText[i] = std::to_wstring(val);
            if (focusField == 5 + i) {
                DrawInput(rSlideVal[i], 5 + i, slideText[i], p);
                Text((i == 0 || i >= 4) ? L"px" : L"%", rSlideVal[i].right + 2, rSlideRow[i].top, 14, pitch,
                     fSmall.Get(), sub.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
            } else {
                const std::wstring shown = std::to_wstring(val) + ((i == 0 || i >= 4) ? L" px" : L" %");
                Text(shown, tr.right + 6, rSlideRow[i].top, rSlideRow[i].right - tr.right - 6, pitch, fSmall.Get(),
                     text.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
            }
        }

        // 卡 3（我的昵称）已搬到「通知」页

    }

    // 确认弹窗：半透明遮罩 + 居中卡片（关于页风格：card 底、8px 圆角、卡片色按钮）
    // 两种：清空头像 / 一键抓取；文案、高度、按钮字都按类型走，矩形在画的时候现算（HitTest 同步用）
    if (confirmWhat_ == 3) {
        // 通用更新确认：标题 + 正文（\n 分行）+ 左右两按钮，样式沿用面板内确认弹窗
        std::vector<std::wstring> lines;
        size_t from = 0;
        while (true) {
            const size_t at = confirmBody_.find(L'\n', from);
            lines.push_back(confirmBody_.substr(from, at == std::wstring::npos ? std::wstring::npos : at - from));
            if (at == std::wstring::npos)
                break;
            from = at + 1;
        }
        const float dlgW = W - 24, dlgH = 116.f + float(lines.size()) * 20.f;
        const float dlgX = (W - dlgW) / 2, dlgY = (H - dlgH) / 2;
        rConfirmCard = D2D1::RectF(dlgX, dlgY, dlgX + dlgW, dlgY + dlgH);
        rConfirmNo = D2D1::RectF(dlgX + 16, dlgY + dlgH - 46, dlgX + dlgW / 2 - 5, dlgY + dlgH - 14);
        rConfirmYes = D2D1::RectF(dlgX + dlgW / 2 + 5, dlgY + dlgH - 46, dlgX + dlgW - 16, dlgY + dlgH - 14);
        const float txtW = dlgW - 40;
        ComPtr<ID2D1SolidColorBrush> veil;
        rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0.45f), veil.GetAddressOf());
        if (veil)
            rt->FillRectangle(D2D1::RectF(0, 0, W, H), veil.Get());
        rt->FillRoundedRectangle(D2D1::RoundedRect(rConfirmCard, 8, 8), card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(rConfirmCard, 8, 8), border.Get(), 1.0f);
        auto dlgBtn = [&](const D2D1_RECT_F& r, const std::wstring& label, bool hot, bool danger) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(r, 8, 8), hot ? ctrlBg.Get() : card.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(r, 8, 8), border.Get(), 1.0f);
            ComPtr<ID2D1SolidColorBrush> fg;
            rt->CreateSolidColorBrush(danger ? p.accent : p.text, fg.GetAddressOf());
            Text(label, r.left, r.top, r.right - r.left, r.bottom - r.top, fBody.Get(), fg.Get(),
                 DWRITE_TEXT_ALIGNMENT_CENTER);
        };
        Text(confirmTitle_, dlgX + 20, dlgY + 16, 260, 28, fTitle.Get(), text.Get());
        for (size_t i = 0; i < lines.size(); ++i)
            TextClipped(lines[i], dlgX + 20, dlgY + 52 + 20.f * i, txtW, 20, fBody.Get(), i == 0 ? text.Get() : sub.Get());
        dlgBtn(rConfirmNo, confirmNo_, hover == kConfirmNo, false);
        dlgBtn(rConfirmYes, confirmYes_, hover == kConfirmYes, true);
    } else if (confirmWhat_) {
        const bool clearDlg = confirmWhat_ == 1;
        const float dlgW = W - 24, dlgH = clearDlg ? 148.f : 168.f;
        const float dlgX = (W - dlgW) / 2, dlgY = (H - dlgH) / 2;
        rConfirmCard = D2D1::RectF(dlgX, dlgY, dlgX + dlgW, dlgY + dlgH);
        rConfirmNo = D2D1::RectF(dlgX + 16, dlgY + dlgH - 46, dlgX + dlgW / 2 - 5, dlgY + dlgH - 14);
        rConfirmYes = D2D1::RectF(dlgX + dlgW / 2 + 5, dlgY + dlgH - 46, dlgX + dlgW - 16, dlgY + dlgH - 14);
        const float txtW = dlgW - 40;
        ComPtr<ID2D1SolidColorBrush> veil;
        rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0.45f), veil.GetAddressOf());
        if (veil)
            rt->FillRectangle(D2D1::RectF(0, 0, W, H), veil.Get());
        rt->FillRoundedRectangle(D2D1::RoundedRect(rConfirmCard, 8, 8), card.Get());
        rt->DrawRoundedRectangle(D2D1::RoundedRect(rConfirmCard, 8, 8), border.Get(), 1.0f);
        auto dlgBtn = [&](const D2D1_RECT_F& r, const wchar_t* label, bool hot, bool danger) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(r, 8, 8), hot ? ctrlBg.Get() : card.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(r, 8, 8), border.Get(), 1.0f);
            ComPtr<ID2D1SolidColorBrush> fg;
            rt->CreateSolidColorBrush(danger ? p.accent : p.text, fg.GetAddressOf());
            Text(label, r.left, r.top, r.right - r.left, r.bottom - r.top, fBody.Get(), fg.Get(),
                 DWRITE_TEXT_ALIGNMENT_CENTER);
        };
        if (clearDlg) {
            Text(L"清空会话头像", dlgX + 20, dlgY + 16, 200, 28, fTitle.Get(), text.Get());
            Text(L"将解除列表中全部头像绑定；", dlgX + 20, dlgY + 52, txtW, 20, fBody.Get(), text.Get());
            Text(L"头像文件夹内的图片将移入回收站。", dlgX + 20, dlgY + 72, txtW, 20, fBody.Get(), sub.Get());
            dlgBtn(rConfirmNo, L"取消", hover == kConfirmNo, false);
            dlgBtn(rConfirmYes, L"清空", hover == kConfirmYes, true);
        } else {
            Text(L"一键抓取头像", dlgX + 20, dlgY + 16, 200, 28, fTitle.Get(), text.Get());
            Text(L"将抓取 " + std::to_wstring(confirmGrabCount_) + L" 个未绑定头像的会话。", dlgX + 20, dlgY + 52,
                 txtW, 20, fBody.Get(), text.Get());
            Text(L"建议先将「显示缩放」改大后再抓取，", dlgX + 20, dlgY + 72, txtW, 20, fBody.Get(), sub.Get());
            Text(L"以便获取更高清的头像。", dlgX + 20, dlgY + 92, txtW, 20, fBody.Get(), sub.Get());
            dlgBtn(rConfirmNo, L"取消", hover == kConfirmNo, false);
            dlgBtn(rConfirmYes, L"抓取", hover == kConfirmYes, true);
        }
    }

    if (helpHit != kNone)
        DrawHelp(p);

    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    const HRESULT hr = rt->EndDraw();
    if (FAILED(hr)) {
        // 任何 EndDraw 失败都重建渲染目标（不只 D2DERR_RECREATE_TARGET）：
        // 一旦失败，目标会停留在错误状态，后续 EndDraw 全部失败、页面永远不刷新。
        // 位图缓存一并清掉（下帧在重建的目标里重新加载），实现自愈。
        rt.Reset();
        icon.Reset();
        iconTried = false;
        avatarBmps_.clear();
        donateBmp_.Reset();
        supporterBmp_.Reset();
        supporterBmpSize_ = 0;
        for (auto& c : crownBmp_) c.Reset();
        std::fill(std::begin(crownBmpWidth_), std::end(crownBmpWidth_), 0);
        for (int i = 0; i < 9; ++i) {
            donorBmp_[i].Reset();
            donorBmpSize_[i] = 0;
            donorBmpFile_[i].clear();
        }
        Log(L"panel: EndDraw 失败 0x%08X，重建渲染目标", hr);
    }
    // HwndRenderTarget 是整块提交的，会把上面的 EDIT 子窗口一起盖掉（换页回来昵称框变空白、
    // 点一下才出现文字）。所以每次画完都把可见的输入框重画一遍，让它盖回最上层。
    if (edit_ && IsWindowVisible(edit_)) {
        InvalidateRect(edit_, nullptr, TRUE);
        UpdateWindow(edit_);
    }
    if (numEdit_ && IsWindowVisible(numEdit_)) {
        InvalidateRect(numEdit_, nullptr, TRUE);
        UpdateWindow(numEdit_);
    }
}

std::wstring* Panel::ActiveText()
{
    if (focusField == 1)
        return &secText;
    if (focusField == 2)
        return &rowsText;
    if (focusField == 3)
        return &cardsText;
    if (focusField == 4)
        return &pollText;
    if (focusField == 11)
        return &renderText;
    if (focusField >= 5 && focusField <= 10)
        return &slideText[focusField - 5];
    return nullptr;
}

void Panel::DrawInput(const D2D1_RECT_F& r, int field, const std::wstring& value, const Palette& p, const wchar_t* unit,
                      bool disabled)
{
    ComPtr<ID2D1SolidColorBrush> ctrlBg, border, accent, text, caret;
    rt->CreateSolidColorBrush(p.ctrlBg, ctrlBg.GetAddressOf());
    rt->CreateSolidColorBrush(p.border, border.GetAddressOf());
    rt->CreateSolidColorBrush(p.accent, accent.GetAddressOf());
    rt->CreateSolidColorBrush(disabled ? D2D1::ColorF(dark ? 0.55f : 0.72f, 0.55f, 0.55f) : p.text,
                              text.GetAddressOf());
    rt->CreateSolidColorBrush(p.text, caret.GetAddressOf());

    const bool focused = focusField == field && !disabled;
    // 原生 EDIT 盖在框里时，数字和光标都由它画，这里只留底色和边框，免得叠字
    const bool native = focused && numEdit_ && numField_ == field && IsWindowVisible(numEdit_);
    rt->FillRoundedRectangle(D2D1::RoundedRect(r, 8, 8), ctrlBg.Get());
    rt->DrawRoundedRectangle(D2D1::RoundedRect(r, 8, 8), focused ? accent.Get() : border.Get(), focused ? 1.6f : 1.0f);
    // 有单位（秒/行）时把数字区右边界收进来，免得三位数压到单位上
    const float numRight = unit ? r.right - 15 : r.right;
    if (!native)
        Text(value, r.left, r.top, numRight - r.left, r.bottom - r.top, fNum.Get(), text.Get(),
             DWRITE_TEXT_ALIGNMENT_CENTER);
    if (unit) {
        ComPtr<ID2D1SolidColorBrush> sub;
        rt->CreateSolidColorBrush(p.sub, sub.GetAddressOf());
        Text(unit, r.right - 14, r.top, 12, r.bottom - r.top, fSmall.Get(), sub.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    if (!focused || !caretOn || native)
        return;
    float tw = 0;
    if (!value.empty()) {
        ComPtr<IDWriteTextLayout> tl;
        if (SUCCEEDED(dwrite->CreateTextLayout(value.c_str(), UINT(value.size()), fNum.Get(), 100, 24, tl.GetAddressOf())) && tl) {
            DWRITE_TEXT_METRICS m{};
            tl->GetMetrics(&m);
            tw = m.width;
        }
    }
    const float cx = (r.left + numRight) / 2 + tw / 2 + 1;
    rt->DrawLine(D2D1::Point2F(cx, r.top + 8), D2D1::Point2F(cx, r.bottom - 8), caret.Get(), 1.4f);
}

// 悬停 1 秒后的说明浮层：贴着那一项的下方（放不下就上方），盖住别的地方但也只盖自己。
void Panel::DrawHelp(const Palette& p)
{
    const HelpTip* tip = HelpFor(helpHit, mode);
    if (!tip)
        return;

    ComPtr<ID2D1SolidColorBrush> text, sub, card, border, accent, shadow;
    rt->CreateSolidColorBrush(p.text, text.GetAddressOf());
    rt->CreateSolidColorBrush(p.sub, sub.GetAddressOf());
    rt->CreateSolidColorBrush(p.card, card.GetAddressOf());
    rt->CreateSolidColorBrush(p.border, border.GetAddressOf());
    rt->CreateSolidColorBrush(p.accent, accent.GetAddressOf());
    rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, dark ? 0.5f : 0.14f), shadow.GetAddressOf());

    const float maxBoxW = ContentW(), textW = maxBoxW - 30;
    // 全局字体是 NO_WRAP（为了保证单行控件不折行），说明浮层必须自己开折行：
    // 否则超过一行宽度的文案会直接顶出右边框、被窗口裁掉半句。
    const UINT bodyLen = UINT(wcslen(tip->body));
    auto makeLayout = [&](float w, float h, ComPtr<IDWriteTextLayout>& tl) {
        if (FAILED(dwrite->CreateTextLayout(tip->body, bodyLen, fSmall.Get(), w, h, tl.GetAddressOf())) || !tl)
            return false;
        tl->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        tl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        return true;
    };

    float bodyH = 0, bodyW = 0;
    {
        ComPtr<IDWriteTextLayout> tl;
        if (makeLayout(textW, 2000, tl)) {
            DWRITE_TEXT_METRICS m{};
            tl->GetMetrics(&m);
            bodyH = m.height;
            bodyW = m.width;
        }
    }
    if (bodyH <= 0)
        bodyH = 34;
    // 只显示正文（标题和左边的绿色竖线已去掉），上下各留 13
    const float boxH = 13 + bodyH + 13;
    // 气泡宽度按正文自适应收窄（用户 2026-12-05）：全宽会盖住下方行的开关列，
    // 收窄后（正文最长行 + 左右各 15）多数说明不再压到开关
    const float boxW = std::min(maxBoxW, std::max(140.0f, bodyW + 30.0f));

    const D2D1_RECT_F anchor = RectOfHit(helpHit);
    // Layout 会把本页用不到的矩形清成 (-1,-1,-1,-1)。这时锚点是空的，
    // 按它定位会把浮层顶到标题栏（表现为「说明错位」），直接不画。
    if (anchor.right <= anchor.left || anchor.bottom <= anchor.top)
        return;
    float top = anchor.bottom + 10;
    if (top + boxH > H - 12)
        top = anchor.top - 10 - boxH;
    top = std::clamp(top, 12.0f, std::max(12.0f, float(H) - 12 - boxH));
    // 横向避让：气泡右缘不越过锚点（开关列）左界 -16，正对开关下方时不遮下一行的开关。
    // 关于页三个按钮在右下角，正文气泡较宽：沿按钮左缘靠右放，尖角才会落到按钮上（否则气泡贴最左，尖角被
    // clamp 到气泡右端，离按钮很远——就是「检查更新」说明错位的原因）。
    float bx = ContentX();
    const bool aboutButton = helpHit == kOpenLog || helpHit == kCheckUpdate || helpHit == kDonateRankBtn;
    if (aboutButton)
        bx = std::clamp(anchor.left - 8, ContentX(), std::max(ContentX(), float(W) - 16 - boxW));
    else if (bx + boxW > anchor.left - 16)
        bx = std::max(ContentX(), anchor.left - 16 - boxW);
    rHelp = D2D1::RectF(bx, top, bx + boxW, top + boxH);

    rt->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(rHelp.left + 3, rHelp.top + 4, rHelp.right + 3, rHelp.bottom + 4), 10, 10),
        shadow.Get());
    rt->FillRoundedRectangle(D2D1::RoundedRect(rHelp, 10, 10), card.Get());
    rt->DrawRoundedRectangle(D2D1::RoundedRect(rHelp, 10, 10), border.Get(), 1.0f);

    // 指向被说明的那一项：框在下面就把尖朝上指，框在上面就朝下指。
    // 不加这个指针的话，浮层盖住相邻行，看不出它在说哪一项。
    {
        const bool below = rHelp.top > anchor.bottom;
        const float ay = below ? rHelp.top : rHelp.bottom;
        const float dir = below ? -1.0f : 1.0f;
        const float ax = std::clamp((anchor.left + anchor.right) / 2, rHelp.left + 20, rHelp.right - 20);
        ComPtr<ID2D1PathGeometry> g;
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(d2d->CreatePathGeometry(g.GetAddressOf())) &&
            SUCCEEDED(g->Open(sink.GetAddressOf()))) {
            sink->BeginFigure(D2D1::Point2F(ax - 7, ay), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(D2D1::Point2F(ax, ay + dir * 7));
            sink->AddLine(D2D1::Point2F(ax + 7, ay));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            rt->FillGeometry(g.Get(), card.Get()); // 先用底色盖掉框线
            rt->DrawLine(D2D1::Point2F(ax - 7, ay), D2D1::Point2F(ax, ay + dir * 7), border.Get(), 1.0f);
            rt->DrawLine(D2D1::Point2F(ax, ay + dir * 7), D2D1::Point2F(ax + 7, ay), border.Get(), 1.0f);
        }
    }

    // 只显示正文：标题和左边的绿色竖线都去掉；用同一个折行布局画，避免与量高不一致
    {
        ComPtr<IDWriteTextLayout> tl;
        if (makeLayout(boxW - 30, bodyH + 2, tl))
            rt->DrawTextLayout(D2D1::Point2F(rHelp.left + 15, rHelp.top + 13), tl.Get(), sub.Get());
    }
}

void Panel::CommitField()
{
    if (!focusField)
        return;
    std::wstring text;
    if (numEdit_ && numField_ == focusField) {
        wchar_t buf[16]{};
        GetWindowTextW(numEdit_, buf, int(std::size(buf)));
        text = buf;
    } else if (std::wstring* t = ActiveText()) {
        text = *t;
    }
    if (focusField >= 5 && focusField <= 10) {
        const int si = focusField - 5;
        const bool mac = IsMacStyle(st);
        const int lo = SliderMin(si, mac), hi = SliderMax(si, mac);
        const int old = SlideValue(st, si);
        const int value = text.empty() ? old : std::clamp(_wtoi(text.c_str()), lo, hi);
        if (value != old && st.render != kRenderCustom)
            PromoteToCustom(st); // 与拖动滑块一致：手动改数值也切到「自定义」档
        SlideRef(st, si) = value;
        slideText[si] = std::to_wstring(value);
        focusField = 0;
        numField_ = 0;
        if (numEdit_) {
            ShowWindow(numEdit_, SW_HIDE);
            if (GetFocus() == numEdit_ && hwnd)
                SetFocus(hwnd);
        }
        KillTimer(hwnd, 1);
        if (value != old && changed)
            changed(st);
        InvalidateRect(hwnd, nullptr, FALSE);
        return;
    }
    int* target = focusField == 1    ? &st.seconds
                  : focusField == 2  ? &st.rows
                  : focusField == 3  ? &st.maxCards
                  : focusField == 4  ? &st.pollSeconds
                                     : &st.renderIntervalMs;
    const int hi = focusField == 1 ? 120 : (focusField == 2 ? 100 : (focusField == 3 ? 20 :
                   (focusField == 4 ? 60 : 200)));
    const int lo = focusField == 11 ? 20 : 1;
    const int old = *target;
    const int value = text.empty() ? old : std::clamp(_wtoi(text.c_str()), lo, hi);
    if (std::wstring* t = ActiveText())
        *t = std::to_wstring(value);
    *target = value;
    focusField = 0;
    numField_ = 0;
    if (numEdit_) {
        ShowWindow(numEdit_, SW_HIDE);
        if (GetFocus() == numEdit_ && hwnd)
            SetFocus(hwnd);
    }
    KillTimer(hwnd, 1);
    if (value != old && changed)
        changed(st);
}

// 滚动条拖动：把滑块顶边放到 thumbTop（已夹进轨道），反推 muteScroll 并重排
void Panel::DragScrollTo(float thumbTop)
{
    if (rScrollTrack.right <= rScrollTrack.left || scrollSpan_ <= 0 || scrollMax_ <= 0)
        return;
    thumbTop = std::clamp(thumbTop, scrollTrackTop_, scrollTrackBot_ - scrollThumbH_);
    const int next = std::clamp(
        int(std::lround((thumbTop - scrollTrackTop_) / scrollSpan_ * float(scrollMax_))), 0, scrollMax_);
    if (next != muteScroll) {
        muteScroll = next;
        Layout();
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

void Panel::OnPaint()
{
    UiMarker mk(L"OnPaint");
    PAINTSTRUCT ps;
    BeginPaint(hwnd, &ps);
    Paint();
    EndPaint(hwnd, &ps);
}

// 显示/收起说明浮层。EDIT 是真实子窗口，永远盖在 D2D 绘制之上，所以出浮层时先把它藏起来，
// 否则浮层压到输入框上会被输入框挡住（「有人@我」挪进昵称卡后碰到的就是这个）。
void Panel::SetHelp(int hit)
{
    if (helpHit == hit)
        return;
    helpHit = hit;
    if (hit != kNone) {
        // 数字框有焦点就先落盘再藏，否则浮层会被子窗口盖住，而打字又进了看不见的框
        if (focusField)
            CommitField();
        if (edit_)
            ShowWindow(edit_, SW_HIDE);
        if (numEdit_)
            ShowWindow(numEdit_, SW_HIDE);
        if (sepEdit_)
            ShowWindow(sepEdit_, SW_HIDE);
    } else {
        SyncEdit();
    }
    if (hwnd)
        InvalidateRect(hwnd, nullptr, FALSE);
}

void Panel::OnMouseMove(int px, int py)
{
    const float x = px / s, y = py / s;
    // 正在拖滑块：跟着鼠标走，先不回 hover/说明，等松手再落盘
    if (const int si = SliderIndex(pressed); si >= 0) {
        SetSliderValue(st, si, x, rSlideTrack[si]);
        InvalidateRect(hwnd, nullptr, FALSE);
        return;
    }
    // 拖滚动条：跟着鼠标走
    if (scrollDrag_) {
        DragScrollTo(y - scrollGrabOff_);
        return;
    }
    // 悬停判定用宽范围（整行都算），只用来出说明；点击仍按 HitTest。
    const int hh = HitTestHelp(x, y);
    if (hh != helpHover) {
        helpHover = hh;
        KillTimer(hwnd, kHelpTimer);
        if (helpHit != kNone)
            SetHelp(kNone);
        if (HelpFor(hh, mode))
            SetTimer(hwnd, kHelpTimer, kHelpDelayMs, nullptr);
    }
    // 拖动标题栏
    const int hit = HitTest(x, y);
    if (hit != hover) {
        hover = hit;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    // 每日统计：悬停「周/月/自定义」按钮 → 延迟弹日历；离开则取消（点击已在 OnDown/OnUp 取消）
    // 热力图视图下第二行是「收到/通知 + 切月」，不弹日历
    if (mode == kDailyStats && !calOpen_ && dailyView_ != 2) {
        int wantHoverCal = 0;
        if (hit == kDailyRange + 2) wantHoverCal = 4; // 周（按钮 index 2 → r=4）
        else if (hit == kDailyRange + 3) wantHoverCal = 5; // 月（按钮 index 3 → r=5）
        else if (hit == kDailyRange + 4) wantHoverCal = 6; // 自定义（按钮 index 4 → r=6）
        if (wantHoverCal != calHoverMode_) {
            calHoverMode_ = wantHoverCal;
            KillTimer(hwnd, kCalHoverTimer);
            if (wantHoverCal)
                SetTimer(hwnd, kCalHoverTimer, kCalHoverMs, nullptr);
        }
    } else if (calHoverMode_) {
        calHoverMode_ = 0;
        KillTimer(hwnd, kCalHoverTimer);
    }
    // 热力图：悬停「年月」按钮延迟弹月份浮层；浮层开着且鼠标移开 → 1 秒自动关闭
    if (mode == kDailyStats && dailyView_ == 2) {
        const bool onMonBtn = InRect(rHeatThisMon, x, y);
        if (!heatMonOpen_) {
            const int want = onMonBtn ? 1 : 0;
            if (want != heatMonHover_) {
                heatMonHover_ = want;
                KillTimer(hwnd, kHeatMonHoverTimer);
                if (want)
                    SetTimer(hwnd, kHeatMonHoverTimer, kCalHoverMs, nullptr);
            }
        } else if (heatMonAutoClose_) {
            const bool onFloat = InRect(rHeatMonCard, x, y) || onMonBtn;
            if (onFloat) KillTimer(hwnd, kHeatMonAutoCloseTimer);
            else SetTimer(hwnd, kHeatMonAutoCloseTimer, kCalAutoCloseMs, nullptr);
        }
    } else {
        heatMonHover_ = 0;
        KillTimer(hwnd, kHeatMonHoverTimer);
    }
    // 悬停弹出的浮层：移到另一个「周/月/自定义」按钮 → 立即切换对应日历
    if (mode == kDailyStats && dailyView_ != 2 && calOpen_ && calAutoClose_ && !InRect(rCalCard, x, y)) {
        int want = 0;
        if (InRect(rDailyRange[2], x, y)) want = 4;
        else if (InRect(rDailyRange[3], x, y)) want = 5;
        else if (InRect(rDailyRange[4], x, y)) want = 6;
        if (want && want != calMode_)
            CalOpenForMode(want, true); // 立即切换浮层内容（仍保持悬停自动关闭）
    }
    // 悬停弹出的浮层：移到「7天/30天」按钮 → 立即关闭日历（这两个按钮无对应日历）
    if (mode == kDailyStats && dailyView_ != 2 && calOpen_ && calAutoClose_ &&
        (InRect(rDailyRange[0], x, y) || InRect(rDailyRange[1], x, y))) {
        calOpen_ = false;
        calAutoClose_ = false;
        calDrag_ = 0;
        KillTimer(hwnd, kCalAutoCloseTimer);
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    // 悬停弹出的浮层：鼠标在浮层卡片或三个日历按钮上 → 保持；移开 → 1 秒后自动关闭
    if (mode == kDailyStats && dailyView_ != 2 && calOpen_ && calAutoClose_) {
        const bool onCal = InRect(rCalCard, x, y) ||
                           InRect(rDailyRange[2], x, y) || InRect(rDailyRange[3], x, y) ||
                           InRect(rDailyRange[4], x, y); // 周/月/自定义 index 2/3/4
        if (onCal)
            KillTimer(hwnd, kCalAutoCloseTimer); // 回到范围内：取消关闭
        else
            SetTimer(hwnd, kCalAutoCloseTimer, kCalAutoCloseMs, nullptr); // 移开：1 秒倒计时
    }
    // 图表 hover：命中缓存里的数据点 → 记录索引与鼠标位置并重绘 tooltip（跟随鼠标浮动）
    if (mode == kDailyStats) {
        int sel = -1;
        if (!calOpen_ && !heatMonOpen_ && InRect(rDailyChart, x, y)) {
            for (size_t i = 0; i < chartHot_.size(); ++i)
                if (InRect(chartHot_[i].r, x, y)) { sel = int(i); break; }
        }
        if (sel >= 0) {
            chartMouseX_ = x;
            chartMouseY_ = y;
            InvalidateRect(hwnd, nullptr, FALSE); // 位置变了也要重绘，tooltip 才跟手
        }
        if (sel != chartHotSel_) {
            chartHotSel_ = sel;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }
    const bool hand = hit == kClose || hit == kMore || hit == kBack || hit == kTest || hit == kCustomPos || hit == kAutostart ||
                      (hit >= kDashStart && hit <= kDashSettings) ||
                      (hit >= kDailyView0 && hit <= kDailyRange + 4) ||
                      (hit >= kHeatRecv && hit <= kHeatNextMon) ||
                      (hit >= kCalPrev && hit <= kCalCancel) ||
                      hit == kCardAvatarBtn || hit == kGpuRealtime ||
                      hit == kOpenLog || hit == kCheckUpdate || hit == kDonateRankBtn || hit == kGitHubLink ||
                      hit == kDonateLink ||
                      hit == kMuteNav || hit == kWatchNav ||
                      hit == kAddKeyword || hit == kWatchOnly || hit == kCountRefresh || hit == kListScroll ||
                      hit == kAvatarOpenDir || hit == kAvatarGrabAll || hit == kAvatarClear ||
                      hit == kOpenLocate || hit == kOpenIndep ||
                      (hit >= kRowCard && hit <= kRowCustom) || (hit >= kSegLight && hit <= kSegAdaptive) ||
                      (hit >= kPopupFlat && hit <= kPopupStack) ||
                      (hit >= kCorner0 && hit < kCorner0 + 6) || (hit >= kTog0 && hit < kTog0 + 17) ||
                      (hit >= kSliderRadius && hit <= kSliderWidth) ||
                      (hit >= kMuteRow0 && hit < kMuteRow0 + int(rMuteRow.size()));
    if (hand)
        SetCursor(LoadCursorW(nullptr, IDC_HAND));
    else
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
    if (hover == kSeconds || hover == kCardsField || hover == kMuteCountField || hover == kMuteField ||
        hover == kPollSeconds || (hover == kRenderMs && st.gpuRealtime) ||
        (hover >= kSliderVal0 && hover <= kSliderVal0 + 5))
        SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
}

void Panel::OnDown(int px, int py)
{
    const float x = px / s, y = py / s;
    // 鼠标按下说明是点击而非纯悬停：取消「周/月」悬停弹日历定时器
    if (calHoverMode_) {
        calHoverMode_ = 0;
        KillTimer(hwnd, kCalHoverTimer);
    }
    if (heatMonHover_) {
        heatMonHover_ = 0;
        KillTimer(hwnd, kHeatMonHoverTimer);
    }
    // 返回箭头也在标题栏范围内，先排除它，否则点它会变成拖动窗口。
    const bool onBack =
        (mode == kAdvanced || mode == kMuted || mode == kWatched || mode == kContent || mode == kProcs ||
         mode == kAvatars) &&
        InRect(rBack, x, y);
    if (y < 56 && !InRect(rClose, x, y) && !onBack) {
        // 标题栏拖动
        ReleaseCapture();
        SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
        return;
    }
    if (helpHit != kNone) {
        // 浮层开着时点它：只关掉，这次点击照常往下走命中控件（用户 2026-12-05：
        // 气泡盖住下面几行开关，吞点击会表现为「开关点不动」）
        helpHover = kNone;
        SetHelp(kNone);
        KillTimer(hwnd, kHelpTimer);
    }
    pressed = HitTest(x, y);
    if (const int si = SliderIndex(pressed); si >= 0) {
        // 拖样式滑块 → 自动切到「自定义」（用户要求：滑块一调就跳到自定义档）
        if (st.render != kRenderCustom) {
            PromoteToCustom(st);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        SetSliderValue(st, si, x, rSlideTrack[si]);
        InvalidateRect(hwnd, nullptr, FALSE);
        return;
    }
    if (pressed == kListScroll) {
        if (focusField)
            CommitField();
        // 点在滑块上：记住按点偏移；点在空轨道上：把滑块中心挪到点击处
        scrollGrabOff_ = (y >= rScrollThumb.top && y <= rScrollThumb.bottom)
                             ? y - rScrollThumb.top
                             : (rScrollThumb.bottom - rScrollThumb.top) / 2;
        scrollDrag_ = true;
        SetCapture(hwnd);
        DragScrollTo(y - scrollGrabOff_);
        return;
    }
    if (pressed == kMuteField || pressed == kMyNamesField) {
        if (edit_)
            ShowWindow(edit_, SW_SHOW); // 空框时是收起的，先显出来再接焦点
        SetFocus(edit_);
        return;
    }
    if (pressed == kSourceModalSep) {
        CreateSepEdit();
        if (sepEdit_) {
            ShowWindow(sepEdit_, SW_SHOW); // 空框时是收起的，先显出来再接焦点
            SetFocus(sepEdit_);
        }
        return;
    }
    // 标题小窗开着时别抢焦点：点「取消」要靠失焦提交还没发生，才能还原成原标题
    if (edit_ && GetFocus() == edit_ && !(mode == kSources && sourceModal_))
        SetFocus(hwnd);
    int field = 0;
    if (pressed == kSeconds)
        field = 1;
    else if (pressed == kMuteCountField)
        field = 2;
    else if (pressed == kCardsField)
        field = 3;
    else if (pressed == kPollSeconds)
        field = 4;
    else if (pressed == kRenderMs && st.gpuRealtime)
        field = 11;
    else if (pressed >= kSliderVal0 && pressed <= kSliderVal0 + 5)
        field = 5 + (pressed - kSliderVal0);
    if (field) {
        OpenNumField(field);
        return;
    }
    if ((focusField || (numEdit_ && GetFocus() == numEdit_)))
        CommitField();
    InvalidateRect(hwnd, nullptr, FALSE);
}

std::wstring Panel::CalCellDate(int idx) const
{
    // 周一列 0 .. 周日列 6，6 行。根据 calYear_/calMon_ 算每格日期（非本月返回空）。
    const int y = calYear_, m = calMon_;
    const std::wstring first = [&] {
        wchar_t b[32]; swprintf_s(b, L"%04d-%02d-01", y, m); return std::wstring(b);
    }();
    SYSTEMTIME st{};
    st.wYear = WORD(y); st.wMonth = WORD(m); st.wDay = 1;
    FILETIME ft{}; SystemTimeToFileTime(&st, &ft);
    SYSTEMTIME d1{}; FileTimeToSystemTime(&ft, &d1);
    const int dow = d1.wDayOfWeek;               // 0=周日
    const int lead = (dow == 0) ? 6 : (dow - 1); // 月初前面空出的格数（周一起）
    const int cellDay = idx - lead + 1;
    if (cellDay < 1)
        return {};
    const int dim = _wtoi(wcn::MonthEnd(first).substr(8, 2).c_str());
    if (cellDay > dim)
        return {};
    wchar_t b[32];
    swprintf_s(b, L"%04d-%02d-%02d", y, m, cellDay);
    return b;
}

std::wstring Panel::CalCellDateAny(int idx, bool& inMonth) const
{
    // 周一列 0 .. 周日列 6，42 格。第 0 格 = 本月 1 号往前 lead 天，可能落在上月；
    // 第 41 格可能落在下月。返回真实日期，inMonth 标记是否属于当前显示月。
    wchar_t b[32];
    swprintf_s(b, L"%04d-%02d-01", calYear_, calMon_);
    const std::wstring first = b;                 // 本月 1 号
    const int dim = _wtoi(wcn::MonthEnd(first).substr(8, 2).c_str());
    SYSTEMTIME st{};
    st.wYear = WORD(calYear_); st.wMonth = WORD(calMon_); st.wDay = 1;
    FILETIME ft{}; SystemTimeToFileTime(&st, &ft);
    SYSTEMTIME d1{}; FileTimeToSystemTime(&ft, &d1);
    const int dow = d1.wDayOfWeek;                       // 0=周日
    const int lead = (dow == 0) ? 6 : (dow - 1);         // 月初前面空出的格数（周一起）
    const int dayNum = idx - lead + 1;                   // 相对本月 1 号的天数，1..dim 为本月
    inMonth = (dayNum >= 1 && dayNum <= dim);
    // 以本月 1 号为基准加减天数，FILETIME 自动跨月归一（0→上月、32→下月）
    return wcn::DateAdd(first, dayNum - 1);
}

void Panel::CalOpenForMode(int mode, bool fromHover)
{
    calMode_ = mode;
    calOpen_ = true;
    calDrag_ = 0;
    calAutoClose_ = fromHover; // 悬停弹出→移开后 3 秒自动关；点击弹出（自定义）→常驻
    KillTimer(hwnd, kCalAutoCloseTimer);
    const std::wstring today = wcn::TodayString();
    // 打开时按「今天」预填选中态：日=今天 / 周=本周 / 月=本月 / 自定义=已有区间或今天
    if (mode == 3) { calFrom_ = calTo_ = today; }
    else if (mode == 4) { calFrom_ = wcn::WeekStart(today); calTo_ = wcn::DateAdd(calFrom_, 6); }
    else if (mode == 5) { calFrom_ = wcn::MonthStart(today); calTo_ = wcn::MonthEnd(today); }
    else {
        // 自定义：沿用已有区间；没有则从今天起，等待第二次点选
        if (dailyCustomRange_ && !dailyFrom_.empty()) { calFrom_ = dailyFrom_; calTo_ = dailyTo_; }
        else { calFrom_ = calTo_ = today; }
    }
    calYear_ = _wtoi(today.substr(0, 4).c_str());
    calMon_ = _wtoi(today.substr(5, 2).c_str());
    Layout();
    InvalidateRect(hwnd, nullptr, FALSE);
}

void Panel::SetDailyRange(int r)
{
    dailyRange_ = r;
    const std::wstring today = wcn::TodayString();
    switch (r) {
    case 0: dailyFrom_ = dailyTo_ = today; dailyCustomRange_ = false; break;             // 实时
    case 1: dailyFrom_ = wcn::DateAdd(today, -6); dailyTo_ = today; dailyCustomRange_ = false; break;
    case 2: dailyFrom_ = wcn::DateAdd(today, -29); dailyTo_ = today; dailyCustomRange_ = false; break;
    default: // 3 日 / 4 周 / 5 月 / 6 自定义：弹日历选，未选前先按今天
        dailyFrom_ = dailyTo_ = today;
        dailyCustomRange_ = (r == 6);
        CalOpenForMode(r);
        break;
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

void Panel::CalApply()
{
    if (calFrom_.empty() || calTo_.empty())
        return;
    dailyFrom_ = calFrom_;
    dailyTo_ = calTo_;
    dailyCustomRange_ = true;
    calOpen_ = false;
    calAutoClose_ = false;
    calDrag_ = 0;
    KillTimer(hwnd, kCalAutoCloseTimer);
    InvalidateRect(hwnd, nullptr, FALSE);
}

void Panel::OnUp(int px, int py)
{
    const float x = px / s, y = py / s;
    // 热力图月份浮层模态
    if (mode == kDailyStats && heatMonOpen_) {
        const int hit = HitTest(x, y);
        if (hit == kHeatMonPrevYear) { --heatMonYear_; InvalidateRect(hwnd, nullptr, FALSE); return; }
        if (hit == kHeatMonNextYear) { ++heatMonYear_; InvalidateRect(hwnd, nullptr, FALSE); return; }
        if (hit >= kHeatMon0 && hit <= kHeatMonLast) {
            const int mon = hit - kHeatMon0 + 1;
            heatYear_ = heatMonYear_; heatMon_ = mon;
            heatMonOpen_ = false; heatMonAutoClose_ = false; heatMonHover_ = 0;
            KillTimer(hwnd, kHeatMonAutoCloseTimer); KillTimer(hwnd, kHeatMonHoverTimer);
            InvalidateRect(hwnd, nullptr, FALSE);
            return;
        }
        // 点浮层外：关闭
        heatMonOpen_ = false; heatMonAutoClose_ = false; heatMonHover_ = 0;
        KillTimer(hwnd, kHeatMonAutoCloseTimer); KillTimer(hwnd, kHeatMonHoverTimer);
        InvalidateRect(hwnd, nullptr, FALSE);
        return;
    }
    // 日历浮层模态
    if (mode == kDailyStats && calOpen_) {
        const int hit = HitTest(x, y);
        if (hit == kCalPrevYear || hit == kCalPrev || hit == kCalNextYear || hit == kCalNext) {
            if (hit == kCalPrevYear) calYear_ -= 1;
            else if (hit == kCalNextYear) calYear_ += 1;
            else if (hit == kCalPrev) {
                if (--calMon_ < 1) { calMon_ = 12; --calYear_; }
            } else {
                if (++calMon_ > 12) { calMon_ = 1; ++calYear_; }
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return;
        }
        if (hit == kCalCancel) { calOpen_ = false; calAutoClose_ = false; calDrag_ = 0; KillTimer(hwnd, kCalAutoCloseTimer); InvalidateRect(hwnd, nullptr, FALSE); return; }
        if (hit == kCalOk) { CalApply(); return; }
        // 月：3×4 宫格，点选即生效
        if (hit >= kCalMon0 && hit < kCalMon0 + 12) {
            const int mon = hit - kCalMon0 + 1;
            wchar_t b[32];
            swprintf_s(b, L"%04d-%02d-01", calYear_, mon);
            calFrom_ = wcn::MonthStart(b);
            calTo_ = wcn::MonthEnd(b);
            CalApply(); // 日/周/月点选立即生效
            return;
        }
            if (hit >= kCalDay0 && hit < kCalDay0 + 42) {
                const std::wstring day = CalCellDate(hit - kCalDay0);
                if (day.empty())
                    return;
                if (calMode_ == 3) { // 日：单选
                    calFrom_ = calTo_ = day;
                    CalApply();
                } else if (calMode_ == 4) { // 周：点选日所在周（周一~周日）
                    calFrom_ = wcn::WeekStart(day);
                    calTo_ = wcn::DateAdd(calFrom_, 6);
                    CalApply();
                } else if (calMode_ == 6) { // 6 自定义：两次点选起止
                    if (calDrag_ == 0) {
                        calFrom_ = day; calTo_ = day; calDrag_ = 1; // 第一次：定起点
                    } else {
                        calTo_ = day;                              // 第二次：定终点
                        if (calTo_ < calFrom_) std::swap(calFrom_, calTo_);
                        calDrag_ = 0;
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return;
            }
            // 点浮层外：关闭浮层（日/周/月没有取消按钮，给个退出途径）
            if (hit == kNone && !InRect(rCalCard, x, y)) {
                calOpen_ = false; calAutoClose_ = false; calDrag_ = 0;
                KillTimer(hwnd, kCalAutoCloseTimer);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return;
        }
    if (scrollDrag_) {
        scrollDrag_ = false;
        if (GetCapture() == hwnd)
            ReleaseCapture();
        return;
    }
    const int hit = HitTest(x, y);
    // 每日统计：5 个时间范围按钮（7天/30天/周/月/自定义）
    if (mode == kDailyStats && hit >= kDailyRange && hit <= kDailyRange + 4) {
        KillTimer(hwnd, kCalHoverTimer); // 点击优先：取消悬停弹日历
        KillTimer(hwnd, kCalAutoCloseTimer);
        calHoverMode_ = 0; calAutoClose_ = false;
        const int i = hit - kDailyRange;
        const int r = kRangeBtnR[i];
        const std::wstring today = wcn::TodayString();
        if (r == 4) { // 周：点击直接应用「当前周」，不弹日历
            dailyRange_ = r;
            dailyFrom_ = wcn::WeekStart(today);
            dailyTo_ = wcn::DateAdd(dailyFrom_, 6);
            dailyCustomRange_ = false;
            calOpen_ = false;
        } else if (r == 5) { // 月：点击直接应用「当前月」
            dailyRange_ = r;
            dailyFrom_ = wcn::MonthStart(today);
            dailyTo_ = wcn::MonthEnd(today);
            dailyCustomRange_ = false;
            calOpen_ = false;
        } else {
            SetDailyRange(r);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return;
    }
    // 标题小窗打开时点窗外来：提交并关闭（输入框/确定除外）
    if (mode == kSources && sourceModal_ && hit != kSourceModalField && hit != kSourceModalSep &&
        hit != kSourceModalOk && hit != kSourceModalNo) {
        CommitSourceTitle();
        CommitSourceSep();
        SaveSourcesToConfig();
        sourceModal_ = false;
        if (edit_)
            SetFocus(hwnd); // 先提交再收框，别让焦点留在即将隐藏的输入框里
        SyncEdit();
        Layout();
        InvalidateRect(hwnd, nullptr, FALSE);
        return;
    }
    const int was = pressed;
    pressed = kNone;
    if (const int si = SliderIndex(was); si >= 0) {
        SetSliderValue(st, si, x, rSlideTrack[si]);
        if (changed)
            changed(st); // 拖动过程中只重绘，松手才存盘
        InvalidateRect(hwnd, nullptr, FALSE);
        return;
    }
    if (was == kNone || was != hit)
        return;

    switch (hit) {
    case kClose: Close(); return;
    case kDashStart:
    case kDashStop:
    case kDashLaunch:
    case kDashSettings:
        if (g_dashboardAction)
            g_dashboardAction(hit - kDashStart); // 0 启动通知 1 停止通知 2 启动微信 3 设置
        if (g_dashboard && g_dashboard->hwnd)
            InvalidateRect(g_dashboard->hwnd, nullptr, FALSE);
        return;
    case kDashStats:
        OpenDailyStats(hwnd); // 仪表盘右上角「消息统计」
        return;
    case kDailyView0:
    case kDailyView0 + 1:
    case kDailyView0 + 2:
        dailyView_ = hit - kDailyView0;
        // 切视图：关掉所有浮层与 hover 提示，避免残留
        heatMonOpen_ = false; heatMonAutoClose_ = false; heatMonHover_ = 0;
        calOpen_ = false; calAutoClose_ = false; calHoverMode_ = 0; calDrag_ = 0;
        chartHotSel_ = -1;
        KillTimer(hwnd, kHeatMonHoverTimer); KillTimer(hwnd, kHeatMonAutoCloseTimer);
        KillTimer(hwnd, kCalHoverTimer); KillTimer(hwnd, kCalAutoCloseTimer);
        InvalidateRect(hwnd, nullptr, FALSE);
        return;
    case kHeatRecv:
    case kHeatNotify:
        heatMetric_ = hit - kHeatRecv; // 0 收到 1 通知
        InvalidateRect(hwnd, nullptr, FALSE);
        return;
    case kHeatPrevMon:
    case kHeatThisMon:
    case kHeatNextMon: {
        const std::wstring today = wcn::TodayString();
        const int ty = _wtoi(today.substr(0, 4).c_str()), tm = _wtoi(today.substr(5, 2).c_str());
        if (hit == kHeatThisMon) {
            // 月：一键回到当前月
            heatYear_ = ty; heatMon_ = tm;
        } else {
            if (heatYear_ == 0 || heatMon_ == 0) { heatYear_ = ty; heatMon_ = tm; }
            if (hit == kHeatPrevMon) {
                if (--heatMon_ < 1) { heatMon_ = 12; --heatYear_; }
            } else {
                if (++heatMon_ > 12) { heatMon_ = 1; ++heatYear_; }
            }
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return;
    }
    case kTab0:
    case kTab0 + 1:
    case kTab0 + 2:
    case kTab0 + 3:
    case kTab0 + 4:
    case kTab0 + 5:
    case kTab0 + 6: {
        // 同一格（名单页两段算一格）点了不跳，避免在「不显示」页点名单被弹回「超关注」
        const int t = kTabModes[hit - kTab0];
        if (TabIndexOf(t) != TabIndexOf(mode))
            SwitchMode(t);
        return;
    }
    case kSourceDetect:
        DetectSources();
        break;
    case kSourceTest: {
        // 测试识别：选中行（没选就用第一行）弹一条带 [来源标题] 和头像的假通知
        if (sources_.empty()) {
            SetHint(L"先点「识别微信」再测试", false, 4000);
            break;
        }
        const int idx = sourceSel_ >= 0 && sourceSel_ < int(sources_.size()) ? sourceSel_ : 0;
        CommitSourceTitle();
        if (g_testSource) {
            g_testSource(sources_[size_t(idx)]);
            SetHint(L"已弹一条测试通知，看标题和头像", true, 4000);
            Log(L"sources: 测试识别 pid=%lu exe=%s", sources_[size_t(idx)].pid, sources_[size_t(idx)].exe.c_str());
        }
        break;
    }
    case kSourceField:
        // 点标题框：先提交当前编辑框，再切换 edit_ 目标到标题框
        if (sourceEditWhich_ == 1)
            CommitSourceProc();
        sourceEditWhich_ = 0;
        sourceTitleLoaded_ = false;
        SyncEdit();
        if (edit_) {
            SetFocus(edit_);
            ShowWindow(edit_, SW_SHOW);
            SendMessageW(edit_, EM_SETSEL, 0, -1);
        }
        break;
    case kSourceProcField:
        // 点进程名框：先提交标题框，再切换 edit_ 目标到进程名框
        CommitSourceTitle();
        sourceEditWhich_ = 1;
        sourceProcLoaded_ = false;
        SyncEdit();
        if (edit_) {
            SetFocus(edit_);
            ShowWindow(edit_, SW_SHOW);
            SendMessageW(edit_, EM_SETSEL, 0, -1);
        }
        break;
    case kSourceProcAdd:
        AddSourceProc();
        break;
    case kSourceProcPrev:
        procScroll_ = std::max(0.0f, procScroll_ - 90.0f);
        Layout();
        InvalidateRect(hwnd, nullptr, FALSE);
        break;
    case kSourcePos0 + 0:
    case kSourcePos0 + 1:
    case kSourcePos0 + 2:
    case kSourcePos0 + 3:
        st.sourceTitlePos = hit - kSourcePos0;
        changed(st); // 回传主程序：落盘 + 刷新卡片选项
        SetHint(L"已切换显示位置", true, 2500);
        Log(L"sources: 显示位置 -> %d", st.sourceTitlePos);
        InvalidateRect(hwnd, nullptr, FALSE);
        break;
    case kSourceProcNext:
        procScroll_ = std::min(procScrollMax_, procScroll_ + 90.0f);
        Layout();
        InvalidateRect(hwnd, nullptr, FALSE);
        break;
    case kSourceModalOk:
        CommitSourceTitle();
        CommitSourceSep();
        SaveSourcesToConfig();
        sourceModal_ = false;
        if (edit_ || sepEdit_)
            SetFocus(hwnd); // 收框前交还焦点（失焦提交的是同一个标题，无害）
        SyncEdit();
        Layout();
        SetHint(L"标题已保存", true, 3000);
        InvalidateRect(hwnd, nullptr, FALSE);
        break;
    case kSourceModalNo:
        // 取消：不保存，把输入框还原成该行原标题（还原后再交还焦点，失焦提交的是还原值）
        sourceModal_ = false;
        if (edit_ && sourceSel_ >= 0 && sourceSel_ < int(sources_.size()))
            SetWindowTextW(edit_, sources_[size_t(sourceSel_)].title.c_str());
        if (sepEdit_)
            SetWindowTextW(sepEdit_, (st.sourceSep == L" " ? std::wstring() : st.sourceSep).c_str());
        sourceTitleLoaded_ = false;
        sourceSepLoaded_ = false;
        if (edit_ || sepEdit_)
            SetFocus(hwnd);
        SyncEdit();
        Layout();
        InvalidateRect(hwnd, nullptr, FALSE);
        break;
    case kSourcePickImage:
        PickImageFor(sourceSel_);
        break;
    case kSourceDelete:
        DeleteSourceAt(sourceSel_);
        break;
    case kListSeg0:
    case kListSeg1:
    case kListSeg2: {
        const int t = hit == kListSeg0 ? kWatched : hit == kListSeg1 ? kMuted : kContent;
        if (t != mode)
            SwitchMode(t);
        return;
    }
    case kRowCard:
    case kRowMac:
    case kRowToast:
    case kRowCustom: {
        // 分段控件第 2、3 格已互换：位置 1 = 胶囊，位置 2 = 系统；第 4 格 = 自定义
        static const int renderOf[4] = {0, 2, 1, 3};
        const int want = renderOf[hit - kRowCard];
        const AppSettings def{};
        bool dirty = false;
        if (want == kRenderCustom) {
            // 「自定义」：形态跟当前所在模式走（胶囊→胶囊形，卡片→卡片形）；
            // 滑块值用自定义那套——还是出厂值就说明没单独调过，把当前这套搬过来。
            if (st.render != kRenderCustom) {
                PromoteToCustom(st);
                dirty = true;
            }
        } else {
            if (st.render != want) {
                st.render = want;
                dirty = true;
            }
            // 点哪种就用哪种的默认值，两套互不干扰：卡片 8/95/0/50，胶囊 24/97/0/50。
            // 重复点同一种也重置（当成「外观恢复默认」）。
            if (want == kRenderCard &&
                (st.cardRadius != def.cardRadius || st.cardOpacity != def.cardOpacity || st.cardBlur != def.cardBlur ||
                 st.cardShadow != def.cardShadow || st.cardWidth != def.cardWidth ||
                 st.cardHeight != def.cardHeight)) {
                st.cardRadius = def.cardRadius;
                st.cardOpacity = def.cardOpacity;
                st.cardBlur = def.cardBlur;
                st.cardShadow = def.cardShadow;
                st.cardWidth = def.cardWidth;
                st.cardHeight = def.cardHeight;
                dirty = true;
            } else if (want == kRenderMac && (st.macRadius != def.macRadius || st.macOpacity != def.macOpacity ||
                                             st.macBlur != def.macBlur || st.macShadow != def.macShadow ||
                                             st.macWidth != def.macWidth || st.macHeight != def.macHeight)) {
                st.macRadius = def.macRadius;
                st.macOpacity = def.macOpacity;
                st.macBlur = def.macBlur;
                st.macShadow = def.macShadow;
                st.macWidth = def.macWidth;
                st.macHeight = def.macHeight;
                dirty = true;
            }
        }
        // 高度有下限（卡片放不下标题+正文就没意义），切到新形态后夹一次
        {
            const int before = SlideValue(st, 4);
            ClampCardHeight(st);
            if (SlideValue(st, 4) != before)
                dirty = true;
        }
        if (dirty && changed)
            changed(st);
        break;
    }
    case kPopupFlat:
    case kPopupStack: {
        const bool want = hit == kPopupStack;
        if (st.stackPaging != want) {
            st.stackPaging = want;
            if (changed)
                changed(st);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        break;
    }
    case kTest:
        if (preview)
            preview();
        break;
    case kCustomPos:
        st.customPos = !st.customPos;
        if (changed)
            changed(st); // 先把开关推给卡片宿主，再弹测试卡（否则宿主还不知道要开拖）
        if (st.customPos && preview)
            preview();   // 点击「自定义位置」立刻弹测试卡，省得再点一次「效果测试」
        InvalidateRect(hwnd, nullptr, FALSE);
        break;
    case kSegLight:
    case kSegDark:
    case kSegAuto:
    case kSegAdaptive: {
        const int themeOf[4] = {1, 2, 0, 3};
        const int theme = themeOf[hit - kSegLight];
        if (st.theme != theme) {
            st.theme = theme;
            dark = st.theme == 1 ? false : (st.theme == 2 ? true : SystemUsesDark());
            ApplyDwm();
            if (changed) changed(st);
            // 已打开的独立页面同步切换主题
            for (Panel* q : {g_about.get(), g_donate.get(), g_donateRank.get(), g_principle.get(),
                             g_dashboard.get(), g_dailyStats.get()}) {
                if (q && q->hwnd) {
                    q->st.theme = theme;
                    q->dark = theme == kThemeLight ? false
                            : theme == kThemeDark ? true : SystemUsesDark();
                    q->ApplyDwm();
                    InvalidateRect(q->hwnd, nullptr, FALSE);
                }
            }
        }
        break;
    }
    case kCardAvatarBtn:
        st.cardAvatarBtn = !st.cardAvatarBtn;
        Log(L"panel: 卡片里可获取头像 = %d", int(st.cardAvatarBtn));
        if (changed) changed(st);
        break;
    case kGpuRealtime:
        // 关闭 GPU 实时渲染会禁用「实时渲染间隔」输入框：若正在编辑先提交，避免残留 EDIT 覆盖灰显框
        if (st.gpuRealtime && focusField == 11)
            CommitField();
        st.gpuRealtime = !st.gpuRealtime;
        Log(L"panel: GPU 实时渲染 = %d", int(st.gpuRealtime));
        if (changed) changed(st);
        break;
    case kAutostart:
        st.autostart = !st.autostart;
        if (changed) changed(st);
        break;
    case kOpenLocate:
    case kOpenIndep: {
        // 「点击通知时」两个互斥选项：点了就切到那一档
        const int val = hit == kOpenIndep ? kClickOpenIndep : kClickOpenLocate;
        if (st.clickOpen != val) {
            st.clickOpen = val;
            Log(L"panel: 点击通知时 = %s", val == kClickOpenIndep ? L"显示独立会话窗口" : L"跳转到微信会话窗口");
            if (changed) changed(st);
        }
        break;
    }
    case kTog0 + 9:
        st.notifyDetail = !st.notifyDetail;
        if (!st.notifyDetail) {
            // 关「显示通知内容」= 整组关：头像/消息一并关掉
            st.notifyAvatar = false;
            st.notifyContent = false;
            Log(L"panel: 显示通知内容 = 0（头像/消息一并关闭）");
        } else
            Log(L"panel: 显示通知内容 = 1");
        if (changed) changed(st);
        break;
    case kTog0 + 13:
        st.notifyAvatar = !st.notifyAvatar;
        if (st.notifyAvatar && !st.notifyDetail) {
            // 打开下方任意开关时先把「显示通知内容」带上
            st.notifyDetail = true;
            Log(L"panel: 显示通知内容 随显示头像一并开启");
        }
        Log(L"panel: 显示头像 = %d", int(st.notifyAvatar));
        if (changed) changed(st);
        break;
    case kTog0 + 14:
        st.notifyContent = !st.notifyContent;
        if (st.notifyContent && !st.notifyDetail) {
            st.notifyDetail = true;
            Log(L"panel: 显示通知内容 随显示消息一并开启");
        }
        Log(L"panel: 显示消息 = %d", int(st.notifyContent));
        if (changed) changed(st);
        break;    case kMore:
        SwitchMode(kAdvanced);
        return;
    case kMuteNav:
        SwitchMode(kWatched); // v2.3 名单页左格是「超关注」，默认停这里
        return;
    case kWatchNav:
        SwitchMode(kWatched);
        return;
    case kAvatarNav:
        SwitchMode(kAvatars);
        return;
    case kAddKeyword:
        AddKeyword();
        break;
    case kSearch:
        DoSearch();
        break;
    case kCountRefresh:
        RefreshChats();
        break;
    case kAvatarGrabAll: {
        // 面板内确认弹窗（跟一键清空同款）：把「待抓几个」的判断放进弹窗文案里显示
        int todoN = 0;
        for (const MuteRow& r : rows_)
            if (!r.keyword && AvatarFileOf(st, r.text).empty()) // 绑定还在但文件被删的也算没绑
                ++todoN;
        hover = pressed = kNone;
        if (todoN == 0) {
            SetHint(L"列表里的会话都已绑定头像", true, 4000);
        } else {
            confirmWhat_ = 2;
            confirmGrabCount_ = todoN;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        break;
    }
    case kAvatarClear:
        // 面板内确认弹窗（关于页风格）：解除全部绑定 + 图片移入回收站
        confirmWhat_ = 1;
        hover = pressed = kNone;
        InvalidateRect(hwnd, nullptr, FALSE);
        break;
    case kConfirmYes: {
        const int what = confirmWhat_;
        confirmWhat_ = 0;
        hover = pressed = kNone;
        if (what == 3) {
            auto cb = std::move(confirmCb_);
            confirmCb_ = nullptr;
            if (cb)
                cb(true);
        } else if (what == 2)
            BatchGrabAll();
        else
            ClearAvatars();
        break;
    }
    case kConfirmNo: {
        const int what = confirmWhat_;
        confirmWhat_ = 0;
        hover = pressed = kNone;
        if (what == 3) {
            auto cb = std::move(confirmCb_);
            confirmCb_ = nullptr;
            if (cb)
                cb(false);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        break;
    }
    case kAvatarOpenDir: {
        CreateDirectoryW(AvatarDir().c_str(), nullptr);
        std::wstring dir = AvatarDir();
        Log(L"avatar: 打开头像目录 %s", dir.c_str());
        if (!dir.empty())
            ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        break;
    }
    case kBack:
        if (mode == kProcs)
            Close(); // 进程面板是独立入口，返回即关闭
        else
            SwitchMode(kSettings); // 其余子页（含会话头像）都回设置页
        return;
    case kCorner0:
    case kCorner0 + 1:
    case kCorner0 + 2:
    case kCorner0 + 3:
    case kCorner0 + 4:
    case kCorner0 + 5: {
        const int cornerOf[6] = {0, 3, 2, 1, 4, 5};
        const int corner = cornerOf[hit - kCorner0];
        bool dirty = false;
        if (st.customPos) {
            st.customPos = false; // 与「自定义位置」互斥：点六段即退出自定义模式
            dirty = true;
        }
        if (st.corner != corner) {
            st.corner = corner;
            dirty = true;
        }
        if (dirty && changed)
            changed(st);
        break;
    }
    case kTog0:
        st.pauseOnHover = !st.pauseOnHover;
        if (changed) changed(st);
        break;
    case kTog0 + 1:
        st.dndSystem = !st.dndSystem;
        if (changed) changed(st);
        break;
    case kTog0 + 2:
        st.dndFullscreen = !st.dndFullscreen;
        if (changed) changed(st);
        break;
    case kTog0 + 3:
        st.notifyAtMe = !st.notifyAtMe;
        if (changed) changed(st);
        break;
    case kTog0 + 4:
        st.blockOfficial = !st.blockOfficial;
        if (changed) changed(st);
        break;
    case kTog0 + 5:
        st.readyCard = !st.readyCard;
        if (changed) changed(st);
        break;
    case kTog0 + 6:
        st.notifyExisting = !st.notifyExisting;
        if (changed) changed(st);
        break;
    case kTog0 + 7:
        st.notifyMuted = !st.notifyMuted;
        if (changed) changed(st);
        break;
    case kTog0 + 11:
        st.notifyRedPacket = !st.notifyRedPacket;
        if (changed) changed(st);
        break;
    case kTog0 + 10:
        st.atMeBreakDnd = !st.atMeBreakDnd;
        if (changed) changed(st);
        break;
    case kTog0 + 8:
        st.notifyFocused = !st.notifyFocused;
        if (changed) changed(st);
        break;
    case kTog0 + kTogPoll:
        st.pollEnabled = !st.pollEnabled;
        Log(L"panel: 定时读取 = %d（间隔 %d 秒）", int(st.pollEnabled), st.pollSeconds);
        if (changed) changed(st);
        break;
    case kTog0 + kTogFlash:
        st.flashGrab = !st.flashGrab;
        Log(L"panel: 闪烁秒读 = %d", int(st.flashGrab));
        if (changed) changed(st);
        break;
    case kWatchOnly:
        if (mode == kContent) {
            st.superRemind = !st.superRemind;
            Log(L"panel: 免打扰会话也提醒 = %d（关键词 %zu 个）", int(st.superRemind), st.contentKeywords.size());
        } else if (mode == kMuted) {
            st.muteKwNotify = !st.muteKwNotify;
            Log(L"panel: 收到会话中的内容时会提醒 = %d（不显示名单 %zu 个）", int(st.muteKwNotify), st.muteChats.size());
        } else {
            st.watchOnly = !st.watchOnly;
            Log(L"panel: 只弹超关注名单 = %d（关注名单 %zu 个）", int(st.watchOnly), st.watchChats.size());
        }
        if (changed) changed(st);
        InvalidateRect(hwnd, nullptr, FALSE);
        break;
    case kOpenLog:
        ShellExecuteW(nullptr, L"open", AppDataDir().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case kGitHubLink:
        ShellExecuteW(nullptr, L"open", L"https://github.com/Amo-1212/wechat-notify-pc", nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case kDonateRankBtn:
        OpenDonateRank(hwnd);
        break;
    case kDonateLink:
        OpenDonate(hwnd);
        break;
    case kCheckUpdate:
        if (checkUpdatePhase_ == 1)
            break; // 检查中防连点
        checkUpdatePhase_ = 1;
        updateStatus_.clear();
        updateProgress_ = -1;
        InvalidateRect(hwnd, nullptr, FALSE);
        if (g_updateCheck)
            g_updateCheck(hwnd);
        break;
    default:
        // 「来源」页：点行首头像 = 给该来源选图片
        if (mode == kSources && hit >= kSourceAvatar0 && hit < kSourceAvatar0 + int(rSourceRow.size())) {
            const int index = muteScroll + (hit - kSourceAvatar0);
            if (index >= 0 && index < int(sources_.size())) {
                sourceSel_ = index;
                sourceTitleLoaded_ = false;
                PickImageFor(index);
            }
            break;
        }
        // 「来源」页：点行尾 × = 删除该来源
        if (mode == kSources && hit >= kSourceRowX0 && hit < kSourceRowX0 + int(rSourceRow.size())) {
            const int index = muteScroll + (hit - kSourceRowX0);
            if (index >= 0 && index < int(sources_.size()))
                DeleteSourceAt(index);
            break;
        }
        // 「来源」页：点进程名标签右侧的 × = 删除该进程名
        if (mode == kSources && hit >= kSourceChipX0 && hit < kSourceChipX0 + int(rProcChip.size())) {
            const int idx = hit - kSourceChipX0; // 注意：× 命中值以 kSourceChipX0 为基，别用 kSourceProcChip0（差 kProcChipMax）
            if (idx >= 0 && idx < int(st.wechatProcs.size())) {
                Log(L"sources: 删除进程名 [%s]", st.wechatProcs[size_t(idx)].c_str());
                st.wechatProcs.erase(st.wechatProcs.begin() + idx);
                if (changed)
                    changed(st);
                Layout();
                SetHint(L"已删除进程名", true, 3000);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            break;
        }
        // 「来源」页：点行内「显示通知」勾选框 = 翻转该实例是否弹通知卡
        if (mode == kSources && hit >= kSourceNotif0 && hit < kSourceNotif0 + int(rSourceRow.size())) {
            const int index = muteScroll + (hit - kSourceNotif0);
            if (index >= 0 && index < int(sources_.size())) {
                sources_[size_t(index)].notify = !sources_[size_t(index)].notify;
                Log(L"sources: 显示通知 pid=%lu 标题[%s] = %d", sources_[size_t(index)].pid,
                    sources_[size_t(index)].title.c_str(), int(sources_[size_t(index)].notify));
                SaveSourcesToConfig();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            break;
        }
        // 「来源」页：点行 = 选中；双击同一行 = 弹出标题小窗（给这个微信起名）。
        if (mode == kSources && hit >= kSourceRow0 && hit < kSourceRow0 + int(rSourceRow.size())) {
            const int index = muteScroll + (hit - kSourceRow0);
            if (index >= 0 && index < int(sources_.size())) {
                const bool dbl = (index == lastSourceRow_) && (GetTickCount64() - lastSourceClickAt_ < 500);
                lastSourceRow_ = index;
                lastSourceClickAt_ = GetTickCount64();
                if (sourceSel_ != index) {
                    CommitSourceTitle();
                    sourceSel_ = index;
                    sourceTitleLoaded_ = false;
                    sourceTitleText_.clear();
                    SyncEdit();
                }
                if (dbl) {
                    // 双击行：先把对应的微信窗口弹到最前面（辨认是哪个实例），再弹标题小窗
                    ActivateWeChat(sources_[size_t(index)].pid);
                    sourceModal_ = true;
                    sourceEditWhich_ = 0;
                    sourceTitleLoaded_ = false;
                    sourceSepLoaded_ = false; // 分隔符框进窗时回填一次
                    Layout(); // 现算小窗矩形
                    SyncEdit();
                    if (edit_)
                        ShowWindow(edit_, SW_SHOW);
                    // 微信弹出抢了前台，立即 SetFocus 会被吞：延迟 450ms 等微信窗口起来后，
                    // 把面板拉回前台并把光标还给标题输入框（用户要求：弹出后可直接打字）
                    SetTimer(hwnd, kModalFocusTimer, 450, nullptr);
                    Log(L"sources: 双击行 pid=%lu，弹标题小窗", sources_[size_t(index)].pid);
                }
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        }
        // 「会话头像」页：点名称 = 自动抓取，点左侧头像 = 手动选图，点右侧 × = 解除（一键抓取进行中先忽略行点击）
        if (mode == kAvatars && hit >= kMuteRow0 && hit < kMuteRow0 + int(rMuteRow.size())) {
            if (g_batchBusy)
                break;
            const int index = muteScroll + (hit - kMuteRow0);
            if (index >= 0 && index < int(rows_.size())) {
                const std::wstring chat = rows_[size_t(index)].text;
                const D2D1_RECT_F& rowRect = rMuteRow[size_t(hit - kMuteRow0)];
                const bool bound = !AvatarFileOf(st, chat).empty(); // 文件被删的绑定不算数
                const bool onAvatar = x >= rowRect.left + 4 && x <= rowRect.left + 36 && y >= rowRect.top &&
                                      y <= rowRect.bottom;
                if (bound && x >= rowRect.right - 34) {
                    const std::wstring oldPath = AvatarPathOf(st, chat);
                    EraseAvatarPath(st, chat);
                    avatarBmps_.erase(oldPath); // 缓存一起清，别再显示旧图
                    avatarBad_.erase(oldPath);
                    Log(L"avatar: 解除 [%s]", chat.c_str());
                    if (changed)
                        changed(st);
                    ReloadChats();
                } else if (onAvatar) {
                    ManualAvatar(chat);
                } else {
                    PickAvatar(chat);
                }
            }
            break;
        }
        // 「不显示的会话」页：关键词行点 = 删除，会话行点 = 勾选/取消
        if (hit >= kMuteRow0 && hit < kMuteRow0 + int(rMuteRow.size())) {
            const int index = muteScroll + (hit - kMuteRow0);
            if (index >= 0 && index < int(rows_.size())) {
                const MuteRow row = rows_[size_t(index)];
                if (row.keyword) {
                    std::erase_if(List(),
                                  [&](const std::wstring& e) { return _wcsicmp(e.c_str(), row.text.c_str()) == 0; });
                    if (changed)
                        changed(st);
                    ReloadChats();
                } else {
                    ToggleRow(row.text);
                }
            }
        }
        break;
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

void Panel::OnKey(WPARAM key)
{
    // 「自定义位置」开着时方向键微调测试卡（面板有焦点；Shift = 1px 精细，默认 10px）。
    // 卡窗口带 WS_EX_NOACTIVATE 拿不到键盘焦点，统一从面板这里转发给宿主。
    if (mode == kSettings && st.customPos && g_previewMove) {
        const int step = (GetKeyState(VK_SHIFT) < 0) ? 1 : 10;
        int dx = 0, dy = 0;
        switch (key) {
        case VK_LEFT: dx = -step; break;
        case VK_RIGHT: dx = step; break;
        case VK_UP: dy = -step; break;
        case VK_DOWN: dy = step; break;
        default: break;
        }
        if (dx || dy) {
            g_previewMove(dx, dy);
            return;
        }
    }
    if (key == VK_ESCAPE) {
        // 日期浮层开着：ESC 只关浮层
        if (mode == kDailyStats && calOpen_) {
            calOpen_ = false;
            calAutoClose_ = false;
            calDrag_ = 0;
            KillTimer(hwnd, kCalAutoCloseTimer);
            InvalidateRect(hwnd, nullptr, FALSE);
            return;
        }
        // 标题小窗开着：ESC 只取消小窗，别把整个面板关了
        if (mode == kSources && sourceModal_) {
            sourceModal_ = false;
            if (edit_ && sourceSel_ >= 0 && sourceSel_ < int(sources_.size()))
                SetWindowTextW(edit_, sources_[size_t(sourceSel_)].title.c_str());
            // 分隔符没点保存，还原成原值（空格显示成空框，占位提示由 Paint 补）
            if (sepEdit_)
                SetWindowTextW(sepEdit_, (st.sourceSep == L" " ? std::wstring() : st.sourceSep).c_str());
            sourceTitleLoaded_ = false;
            sourceSepLoaded_ = false;
            if (edit_ || sepEdit_)
                SetFocus(hwnd);
            SyncEdit();
            Layout();
            InvalidateRect(hwnd, nullptr, FALSE);
            return;
        }
        if (mode == kMuted || mode == kContent) {
            SwitchMode(kAdvanced);
            return;
        }
        if (mode == kAdvanced) {
            SwitchMode(kSettings);
            return;
        }
        Close();
        return;
    }
    std::wstring* text = ActiveText();
    if (!text)
        return;
    if (key == VK_RETURN) {
        CommitField();
        InvalidateRect(hwnd, nullptr, FALSE);
        return;
    }
    if (key == VK_BACK) {
        if (!text->empty())
            text->pop_back();
        replaceOnType = false;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

void Panel::OnChar(wchar_t ch)
{
    std::wstring* text = ActiveText();
    if (!text || ch < L'0' || ch > L'9')
        return;
    if (replaceOnType) {
        text->clear();
        replaceOnType = false;
    }
    if (text->size() >= 3)
        return;
    *text += ch;
    InvalidateRect(hwnd, nullptr, FALSE);
}

// 关键词输入框：用真正的 EDIT 子窗口，中文输入法/粘贴/光标全交给系统，
// 自己画的 D2D 文本框做不了 IME。外观由 WM_CTLCOLOREDIT 上色，外面那圈圆角框照旧用 D2D 画。
void Panel::CreateEdit()
{
    if (edit_ || !hwnd)
        return;
    edit_ = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL | ES_LEFT, 0, 0, 10, 10, hwnd,
                            reinterpret_cast<HMENU>(1001), GetModuleHandleW(nullptr), nullptr);
    if (!edit_) {
        Log(L"panel: 建立输入框失败 err=%lu", GetLastError());
        return;
    }
    editFont_ = CreateFontW(-int(14 * s), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                            CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
    SendMessageW(edit_, WM_SETFONT, reinterpret_cast<WPARAM>(editFont_), TRUE);
    SendMessageW(edit_, EM_SETLIMITTEXT, 32, 0);
    editOldProc_ =
        reinterpret_cast<WNDPROC>(SetWindowLongPtrW(edit_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(EditProc)));
    SetWindowLongPtrW(edit_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    ShowWindow(edit_, SW_HIDE);
}

void Panel::CreateSepEdit()
{
    if (sepEdit_ || !hwnd)
        return;
    // 居中：分隔符通常只有一个字符，居中更像一个「符号框」
    sepEdit_ = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL | ES_CENTER, 0, 0, 10, 10, hwnd,
                               reinterpret_cast<HMENU>(1003), GetModuleHandleW(nullptr), nullptr);
    if (!sepEdit_) {
        Log(L"panel: 建立分隔符输入框失败 err=%lu", GetLastError());
        return;
    }
    if (!editFont_)
        editFont_ = CreateFontW(-int(14 * s), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                                CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
    SendMessageW(sepEdit_, WM_SETFONT, reinterpret_cast<WPARAM>(editFont_), TRUE);
    SendMessageW(sepEdit_, EM_SETLIMITTEXT, 3, 0);
    sepOldProc_ = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(sepEdit_, GWLP_WNDPROC,
                                                              reinterpret_cast<LONG_PTR>(EditProc)));
    SetWindowLongPtrW(sepEdit_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    ShowWindow(sepEdit_, SW_HIDE);
}

void Panel::CommitSourceSep()
{
    if (!sepEdit_ || mode != kSources)
        return;
    wchar_t buf[16]{};
    GetWindowTextW(sepEdit_, buf, int(std::size(buf)));
    // 不做 Trim：用户可以填「 · 」这种两侧带空格的分隔符；只有全空才回退成单个空格
    std::wstring sep = buf;
    if (sep.empty())
        sep = L" ";
    if (sep == st.sourceSep)
        return;
    st.sourceSep = sep;
    Log(L"sources: 分隔符 -> 「%s」", sep.c_str());
    if (changed)
        changed(st); // 回传主程序：落盘 + 刷新卡片选项
}

// 小窗里的分隔符框：只在小窗打开时贴到 rSourceModalSep 上，其余时候收起
void Panel::SyncSepEdit()
{
    if (!sepEdit_) {
        if (mode == kSources && sourceModal_)
            CreateSepEdit();
        if (!sepEdit_)
            return;
    }
    const bool want = mode == kSources && sourceModal_ && (rSourceModalSep.right - rSourceModalSep.left) > 10;
    if (!want) {
        ShowWindow(sepEdit_, SW_HIDE);
        return;
    }
    if (!sourceSepLoaded_) {
        sourceSepLoaded_ = true;
        const std::wstring v = (st.sourceSep == L" ") ? std::wstring() : st.sourceSep;
        wchar_t cur[16]{};
        GetWindowTextW(sepEdit_, cur, int(std::size(cur)));
        if (v != cur)
            SetWindowTextW(sepEdit_, v.c_str());
    }
    const int x = int((rSourceModalSep.left + 5) * s);
    const int y = int((rSourceModalSep.top + 4) * s);
    const int w = std::max(10, int((rSourceModalSep.right - rSourceModalSep.left - 10) * s));
    const int h = std::max(10, int((rSourceModalSep.bottom - rSourceModalSep.top - 8) * s));
    SetWindowPos(sepEdit_, HWND_TOP, x, y, w, h, SWP_NOACTIVATE);
    wchar_t buf[2]{};
    const bool empty = GetWindowTextW(sepEdit_, buf, 2) == 0;
    ShowWindow(sepEdit_, (!empty || GetFocus() == sepEdit_) ? SW_SHOW : SW_HIDE);
}

void Panel::SyncEdit()
{
    SyncNumEdit(); // 数字框独立于关键词框，跟着每次 Layout/换页重新贴位
    SyncSepEdit(); // 小窗的分隔符框独立于上面那个共用输入框
    if (!edit_)
        return;
    // 五个页面共用一个输入框：两个名单页（关键词）+ 设置页（我的昵称）+ 进程页（进程名）+ 来源页（标题）。
    // 只判断 mode != kMuted 会把「关注的会话」页的输入框藏起来（表现为「打字进去看不到」）。
    if (mode != kMuted && mode != kWatched && mode != kPrivacy && mode != kProcs && mode != kSources &&
        mode != kAvatars) {
        ShowWindow(edit_, SW_HIDE);
        return;
    }
    D2D1_RECT_F box = rKwBox;
    int limit = 32;
    if (mode == kSources) {
        if (sourceEditWhich_ == 1) {
            box = rSourceProcBox;
            limit = 32;
            if (!sourceProcLoaded_) {
                sourceProcLoaded_ = true;
                wchar_t cur[128]{};
                GetWindowTextW(edit_, cur, int(std::size(cur)));
                if (sourceProcText_ != cur)
                    SetWindowTextW(edit_, sourceProcText_.c_str());
            }
        } else {
            box = rSourceModalField;
            limit = 24;
            // 选中行变化时回填标题；已经回填过就别再动，免得 Layout 冲掉正在打的字
            if (!sourceTitleLoaded_) {
                sourceTitleLoaded_ = true;
                sourceTitleText_ = (sourceSel_ >= 0 && sourceSel_ < int(sources_.size())) ? sources_[size_t(sourceSel_)].title : L"";
                wchar_t cur[128]{};
                GetWindowTextW(edit_, cur, int(std::size(cur)));
                if (sourceTitleText_ != cur)
                    SetWindowTextW(edit_, sourceTitleText_.c_str());
            }
        }
    } else if (mode == kAvatars) { // 头像页的输入框是搜索框：回填上次的搜索词
        box = rKwBox;
        limit = 32;
        if (!avatarSearchLoaded_) {
            avatarSearchLoaded_ = true;
            wchar_t cur[128]{};
            GetWindowTextW(edit_, cur, int(std::size(cur)));
            if (avatarSearch_ != cur)
                SetWindowTextW(edit_, avatarSearch_.c_str());
        }
    } else if (mode == kPrivacy) { // 我的昵称卡已搬到通知页，输入框跟着走
        box = rMyNamesBox;
        limit = 160; // 昵称可能有多个，比关键词长
        // 进页时回填 my_names；已经回填过就别再动，否则 Layout 会把用户正在打的字冲掉
        if (!myNamesLoaded_) {
            myNamesLoaded_ = true;
            const std::wstring joined = JoinChatNames(st.myNames);
            wchar_t cur[256]{};
            GetWindowTextW(edit_, cur, int(std::size(cur)));
            if (joined != cur)
                SetWindowTextW(edit_, joined.c_str());
        }
    }
    SendMessageW(edit_, EM_SETLIMITTEXT, WPARAM(limit), 0);
    // 目标框是空矩形（来源页小窗已关等）：直接收起，别让输入框悬在左上角
    if (box.right - box.left < 10) {
        ShowWindow(edit_, SW_HIDE);
        return;
    }
    const int x = int((box.left + 5) * s), y = int((box.top + 4) * s);
    const int w = std::max(10, int((box.right - box.left - 10) * s));
    const int h = std::max(10, int((box.bottom - box.top - 8) * s));
    SetWindowPos(edit_, HWND_TOP, x, y, w, h, SWP_NOACTIVATE);
    // 空框且没焦点时收起子窗口，让自绘的灰色提示露出来（EDIT 没法画占位文字）
    ShowWindow(edit_, (!EditIsEmpty() || GetFocus() == edit_) ? SW_SHOW : SW_HIDE);
}

// 数字框：自绘版本只能「全删重打」，没法移动光标、没法框选，所以换成真的 EDIT 子窗口，
// 只铺在圆角框内部（边框和单位仍由 D2D 画）。
bool Panel::EditIsEmpty()
{
    if (!edit_)
        return true;
    wchar_t buf[2]{};
    return GetWindowTextW(edit_, buf, 2) == 0;
}

void Panel::CreateNumEdit()
{
    if (numEdit_ || !hwnd)
        return;
    numEdit_ = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL | ES_CENTER | ES_NUMBER, 0, 0, 10, 10, hwnd,
                               reinterpret_cast<HMENU>(1002), GetModuleHandleW(nullptr), nullptr);
    if (!numEdit_) {
        Log(L"panel: 建立数字框失败 err=%lu", GetLastError());
        return;
    }
    numFont_ = CreateFontW(-int(15 * s), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                           CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
    slideFont_ = CreateFontW(-int(12 * s), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                             CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
    SendMessageW(numEdit_, WM_SETFONT, reinterpret_cast<WPARAM>(numFont_), TRUE);
    SendMessageW(numEdit_, EM_SETLIMITTEXT, 3, 0);
    numOldProc_ =
        reinterpret_cast<WNDPROC>(SetWindowLongPtrW(numEdit_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(EditProc)));
    SetWindowLongPtrW(numEdit_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    ShowWindow(numEdit_, SW_HIDE);
}

void Panel::SyncNumEdit()
{
    if (!numEdit_)
        return;
    D2D1_RECT_F box{};
    if (focusField == 1)
        box = rSec;
    else if (focusField == 2)
        box = rCountField;
    else if (focusField == 3)
        box = rCards;
    else if (focusField == 4)
        box = rPollField;
    else if (focusField == 11)
        box = rRenderField;
    else if (focusField >= 5 && focusField <= 10)
        box = rSlideVal[focusField - 5];
    else {
        ShowWindow(numEdit_, SW_HIDE);
        numField_ = 0;
        return;
    }
    if (numField_ != focusField) { // 换了框：把缓存里的值灌进去，并全选（打字即替换）
        numField_ = focusField;
        std::wstring* t = ActiveText();
        wchar_t cur[16]{};
        GetWindowTextW(numEdit_, cur, int(std::size(cur)));
        if (t && *t != cur)
            SetWindowTextW(numEdit_, t->c_str());
        SendMessageW(numEdit_, EM_SETSEL, 0, -1);
    }
    const int x = int((box.left + 3) * s), y = int((box.top + 3) * s);
    const int w = std::max(10, int((box.right - box.left - 6) * s));
    const int h = std::max(10, int((box.bottom - box.top - 6) * s));
    SetWindowPos(numEdit_, HWND_TOP, x, y, w, h, SWP_NOACTIVATE);
    // 滑块数值用默认的 12pt 常规字体，其余数字框维持 15pt 半粗
    SendMessageW(numEdit_, WM_SETFONT,
                 reinterpret_cast<WPARAM>(focusField >= 5 && focusField <= 10 ? slideFont_ : numFont_), TRUE);
    ShowWindow(numEdit_, SW_SHOW);
}

void Panel::OpenNumField(int field)
{
    if (!field)
        return;
    if (focusField && focusField != field)
        CommitField();
    focusField = field;
    caretOn = true;
    SyncNumEdit();
    SetTimer(hwnd, 1, 500, nullptr);
    if (numEdit_) {
        SetFocus(numEdit_);
        SendMessageW(numEdit_, EM_SETSEL, 0, -1); // 点进来就整段选中，直接打字=替换
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

LRESULT CALLBACK Panel::EditProc(HWND h, UINT msg, WPARAM w, LPARAM l)
{
    Panel* self = reinterpret_cast<Panel*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (!self)
        return DefWindowProcW(h, msg, w, l);
    // 数字框：左右方向键/点击定位/Shift 框选都是原生行为，这里只补 Ctrl+A（原生不认）与回车、失焦落盘。
    // C/X/V 不要手动接管：原生 EDIT 已支持，若这里 SendMessage(WM_PASTE) 再 return 0，
    // 系统随后发出的 WM_CHAR(0x16) 仍会到原生 EDIT 再粘贴一次，导致粘贴两遍。
    if (h == self->numEdit_) {
        switch (msg) {
        case WM_KEYDOWN:
            if (GetKeyState(VK_CONTROL) < 0) {
                const int ch = (w >= 'a' && w <= 'z') ? int(w) - 32 : int(w);
                switch (ch) {
                case 'A': SendMessageW(h, EM_SETSEL, 0, -1); return 0;
                default: break;
                }
            }
            if (w == VK_RETURN || w == VK_ESCAPE || w == VK_TAB) {
                self->CommitField();
                if (self->hwnd)
                    SetFocus(self->hwnd);
                return 0;
            }
            break;
        case WM_CHAR:
            if (w == 1) { // Ctrl+A 走成字符时的兜底
                SendMessageW(h, EM_SETSEL, 0, -1);
                return 0;
            }
            break;
        case WM_KILLFOCUS: {
            const LRESULT r = CallWindowProcW(self->numOldProc_, h, msg, w, l);
            self->CommitField();
            return r;
        }
        default:
            break;
        }
        return CallWindowProcW(self->numOldProc_, h, msg, w, l);
    }
    if (h == self->sepEdit_) {
        // 分隔符框：回车 = 保存并关小窗；ESC = 取消。失焦不提交（点「取消」时还没提交，才能还原）
        switch (msg) {
        case WM_KEYDOWN:
            if (GetKeyState(VK_CONTROL) < 0) {
                const int ch = (w >= 'a' && w <= 'z') ? int(w) - 32 : int(w);
                if (ch == 'A') {
                    SendMessageW(h, EM_SETSEL, 0, -1);
                    return 0;
                }
            }
            if (w == VK_RETURN) {
                self->CommitSourceTitle();
                self->CommitSourceSep();
                self->SaveSourcesToConfig();
                self->sourceModal_ = false;
                if (self->hwnd)
                    SetFocus(self->hwnd);
                self->SyncEdit();
                self->Layout();
                if (self->hwnd)
                    InvalidateRect(self->hwnd, nullptr, FALSE);
                return 0;
            }
            if (w == VK_ESCAPE) {
                self->OnKey(VK_ESCAPE);
                return 0;
            }
            if (w == VK_TAB) { // Tab 回到通知名框
                self->SyncEdit();
                if (self->edit_)
                    SetFocus(self->edit_);
                return 0;
            }
            break;
        case WM_CHAR:
            if (w == 1) {
                SendMessageW(h, EM_SETSEL, 0, -1);
                return 0;
            }
            break;
        default:
            break;
        }
        return CallWindowProcW(self->sepOldProc_, h, msg, w, l);
    }
    if (!self->editOldProc_)
        return DefWindowProcW(h, msg, w, l);
    switch (msg) {
    case WM_KEYDOWN:
        // 只补 Ctrl+A（原生 EDIT 不认）；C/X/V 交给原生处理，避免手动 WM_PASTE 与
        // 随后 WM_CHAR(0x16) 的原生粘贴叠加成两次粘贴。
        if (GetKeyState(VK_CONTROL) < 0) {
            const int ch = (w >= 'a' && w <= 'z') ? int(w) - 32 : int(w); // 大写化，按不按 Shift 都一样
            switch (ch) {
            case 'A': SendMessageW(h, EM_SETSEL, 0, -1); return 0;
            default: break;
            }
        }
        if (w == VK_RETURN) {
            if (self->mode == kSettings || self->mode == kPrivacy)
                self->CommitMyNames(); // 昵称框在通知页（kPrivacy）；样式页仅兜底
            else if (self->mode == kAvatars)
                self->DoSearch(); // 头像页的输入框是搜索框：回车 = 搜索
            else if (self->mode == kSources) {
                if (self->sourceEditWhich_ == 1) {
                    self->CommitSourceProc();
                } else {
                    // 标题小窗里按回车：提交并关闭小窗
                    self->CommitSourceTitle();
                    self->SaveSourcesToConfig();
                    self->sourceModal_ = false;
                    self->SyncEdit();
                    self->Layout();
                }
                SetFocus(self->hwnd);
            } else
                self->AddKeyword();
            return 0;
        }
        if (w == VK_ESCAPE) {
            self->OnKey(VK_ESCAPE);
            return 0;
        }
        break;
    case WM_CHAR:
        // 兜底：Ctrl+A 若走成 WM_CHAR(0x01) 也能全选（不同输入法/键盘状态下的差异）
        if (w == 1) {
            SendMessageW(h, EM_SETSEL, 0, -1);
            return 0;
        }
        // 昵称框：打空格就当打分隔符（省得切换输入法找 |）
        // 昵称卡已从样式页搬到通知页（kPrivacy），钩子跟着走；样式页现在的 EDIT 是数字框，不能转
        if (self->mode == kPrivacy && w == L' ') {
            SendMessageW(h, WM_CHAR, WPARAM(L'|'), l);
            return 0;
        }
        break;
    case WM_SETFOCUS:
    case WM_KILLFOCUS: {
        const LRESULT result = CallWindowProcW(self->editOldProc_, h, msg, w, l);
        self->editFocused_ = msg == WM_SETFOCUS;
        // 昵称框/来源标题框失焦就落盘，用户点别处不用再按回车（昵称框在通知页）
        if (msg == WM_KILLFOCUS && self->mode == kPrivacy)
            self->CommitMyNames();
        if (msg == WM_KILLFOCUS && self->mode == kSources) {
            self->CommitSourceTitle();
            self->SaveSourcesToConfig();
        }
        if (msg == WM_SETFOCUS)
            ShowWindow(h, SW_SHOW); // 空框点进来要立刻显出来，接住输入
        else
            self->SyncEdit(); // 失焦后按「空不空」决定显示还是收起（让灰色提示露出来）
        if (self->hwnd)
            InvalidateRect(self->hwnd, nullptr, FALSE);
        return result;
    }
    default:
        break;
    }
    return CallWindowProcW(self->editOldProc_, h, msg, w, l);
}

LRESULT CALLBACK Panel::Proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    Panel* self = nullptr;
    if (msg == WM_NCCREATE)
        self = static_cast<Panel*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
    else
        self = reinterpret_cast<Panel*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        self->hwnd = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (!self)
        return DefWindowProcW(hwnd, msg, wParam, lParam);

    switch (msg) {
    case WM_CTLCOLOREDIT: {
        HWND child = reinterpret_cast<HWND>(lParam);
        if (!child || (child != self->edit_ && child != self->numEdit_ && child != self->sepEdit_))
            break;
        const Palette p = self->dark ? DarkPalette() : LightPalette();
        HDC dc = reinterpret_cast<HDC>(wParam);
        const COLORREF fg = RGB(int(p.text.r * 255), int(p.text.g * 255), int(p.text.b * 255));
        const COLORREF bg = RGB(int(p.ctrlBg.r * 255), int(p.ctrlBg.g * 255), int(p.ctrlBg.b * 255));
        SetTextColor(dc, fg);
        SetBkColor(dc, bg);
        if (!self->editBrush_ || self->editBrushDark_ != self->dark) {
            if (self->editBrush_)
                DeleteObject(self->editBrush_);
            self->editBrush_ = CreateSolidBrush(bg);
            self->editBrushDark_ = self->dark;
        }
        return reinterpret_cast<LRESULT>(self->editBrush_);
    }
    case WM_PAINT:
        self->OnPaint();
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_MOUSEMOVE:
        self->OnMouseMove(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
        }
        return 0;
    case WM_MOUSELEAVE:
        KillTimer(hwnd, kHelpTimer);
        KillTimer(hwnd, kCalHoverTimer);
        self->calHoverMode_ = 0;
        self->helpHover = kNone;
        self->SetHelp(kNone);
        self->hover = kNone;
        // 悬停浮层：鼠标直接移出窗口也启动 1 秒自动关闭
        if (self->mode == kDailyStats && self->calOpen_ && self->calAutoClose_)
            SetTimer(hwnd, kCalAutoCloseTimer, kCalAutoCloseMs, nullptr);
        KillTimer(hwnd, kHeatMonHoverTimer);
        self->heatMonHover_ = 0;
        if (self->mode == kDailyStats && self->heatMonOpen_ && self->heatMonAutoClose_)
            SetTimer(hwnd, kHeatMonAutoCloseTimer, kCalAutoCloseMs, nullptr);
        if (self->mode == kDailyStats)
            self->chartHotSel_ = -1;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_LBUTTONDOWN:
        self->OnDown(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        return 0;
    case WM_LBUTTONUP: {
        UiMarker mk(L"WM_LBUTTONUP");
        self->OnUp(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        return 0;
    }
    case WM_KEYDOWN:
        self->OnKey(wParam);
        return 0;
    case WM_CHAR:
        self->OnChar(wchar_t(wParam));
        return 0;
    case Panel::kBatchStep: {
        // 一键抓取：后台线程每抓完一个发一条；这里绑定落盘 + 更新进度，抓完弹回面板
        BatchItem it;
        {
            std::lock_guard lock(g_batchMutex);
            it = std::move(g_batchDone.front());
            g_batchDone.erase(g_batchDone.begin());
        }
        if (!it.path.empty()) {
            self->BindAvatarFile(it.chat, it.path);
            ++g_batchOk;
            if (it.redDot)
                ++g_batchRed;
        } else if (it.fail == GrabFailProtected) {
            ++g_batchProtected;
        } else if (it.fail == GrabFailCovered) {
            ++g_batchCovered;
        } else if (it.fail == GrabFailNoWindow) {
            ++g_batchNoWin;
        }
        const int fin = g_batchFinished, total = g_batchTotal;
        if (fin >= total && total > 0) {
            g_batchBusy = false;
            if (g_batchRed > 0) {
                // 有红点的头像角标印在图上了，提示等红点没了重抓
                self->SetHint(L"一键抓取完成：成功 " + std::to_wstring(g_batchOk) + L"/" + std::to_wstring(total) +
                                  L"，" + std::to_wstring(g_batchRed) + L" 个有红点，建议先清理红点后再抓取",
                              false, 10000);
            } else if (g_batchOk == total) {
                self->SetHint(L"一键抓取完成：" + std::to_wstring(total) + L" 个全部抓到了", true, 8000);
            } else {
                // 没抓到的按原因给准确文案：显示保护 ≠ 被挡 ≠ 微信不可见
                std::wstring tail;
                if (g_batchProtected > 0)
                    tail = L"，" + std::to_wstring(g_batchProtected) +
                           L" 个没抓到：开了演示时隐藏主窗口，关后再试";
                if (g_batchNoWin > 0 && g_batchCovered > 0)
                    tail += L"，" + std::to_wstring(g_batchNoWin + g_batchCovered) +
                            L" 个没抓到：微信窗口不可见或被挡住，调到前台后重试";
                else if (g_batchNoWin > 0)
                    tail += L"，" + std::to_wstring(g_batchNoWin) + L" 个没抓到：微信窗口不可见，调到前台后重试";
                else if (g_batchCovered > 0)
                    tail += L"，" + std::to_wstring(g_batchCovered) + L" 个没抓到：头像被其他窗口挡住，移开后再试";
                self->SetHint(L"一键抓取完成：成功 " + std::to_wstring(g_batchOk) + L"/" + std::to_wstring(total) + tail,
                              false, 10000);
            }
            Log(L"avatar: 一键抓取结束，成功 %d / %d，红点 %d，微信不可见 %d，被挡 %d，显示保护 %d", g_batchOk, total,
                g_batchRed, g_batchNoWin, g_batchCovered, g_batchProtected);
            ShowWindow(self->hwnd, SW_SHOWNOACTIVATE);
            SetForegroundWindow(self->hwnd);
        } else {
            self->SetHint(L"一键抓取 " + std::to_wstring(fin) + L"/" + std::to_wstring(total) + L"…", false, 600000);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case Panel::kUpdateProgress:
        self->updateProgress_ = int(wParam);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case Panel::kDonorsRefresh:
        for (int i = 0; i < 9; ++i) {
            self->donorBmp_[i].Reset();
            self->donorBmpFile_[i].clear();
            self->donorBmpSize_[i] = 0;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case Panel::kScanDone: {
        std::vector<std::wstring> names;
        {
            std::lock_guard lock(g_scanMutex);
            names = std::move(g_scanNames);
            g_scanNames.clear();
            g_scanReady = false;
        }
        self->scanned_ = std::move(names);
        self->refreshUntil_ = 0;
        self->ReloadChats();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_TIMER: {
        UiMarker mk(L"WM_TIMER");
        if (wParam == 1) {
            self->caretOn = !self->caretOn;
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (wParam == 2) {
            // 搜索词跟随输入框自动更新：打字即过滤、删空即恢复，不用再点「搜索」。
            // 「搜索」按钮仍保留，点一下可立即刷新（不等这个 1.2s 定时）。
            if (self->edit_) {
                wchar_t buf[128]{};
                GetWindowTextW(self->edit_, buf, int(std::size(buf)));
                const std::wstring kw = Trim(buf);
                if (self->mode == kMuted || self->mode == kWatched) {
                    if (kw != self->listSearch_) {
                        self->listSearch_ = kw;
                        self->muteScroll = 0;
                    }
                } else if (self->mode == kAvatars && kw != self->avatarSearch_) {
                    self->avatarSearch_ = kw;
                }
            }
            if (self->mode == kAvatars || self->mode == kMuted || self->mode == kWatched)
                self->ReloadChats(); // 名单页 / 头像页：微信列表会变，定期对齐
        } else if (wParam == 3) {
            // 点「刷新」之后的快读：读取线程要一两秒才把新快照放出来，多抓几次
            if (self->mode == kMuted || self->mode == kWatched)
                self->ReloadChats();
            InvalidateRect(hwnd, nullptr, FALSE);
            if (++self->refreshTries_ >= 10) {
                self->refreshTries_ = 0;
                KillTimer(hwnd, 3);
            }
        } else if (wParam == kModalFocusTimer) {
            KillTimer(hwnd, kModalFocusTimer);
            if (self->mode == kSources && self->sourceModal_ && self->edit_) {
                SetForegroundWindow(hwnd); // 从微信手里要回前台，光标才能真正进输入框
                SetFocus(self->edit_);
                SendMessageW(self->edit_, EM_SETSEL, 0, -1);
            }
        } else if (wParam == kCalHoverTimer) {
            KillTimer(hwnd, kCalHoverTimer);
            const int m = self->calHoverMode_;
            self->calHoverMode_ = 0;
            // 悬停到点：仍在该按钮上才弹日历（周=4 / 月=5 / 自定义=6）
            if (self->mode == kDailyStats && !self->calOpen_ && (m == 4 || m == 5 || m == 6))
                self->CalOpenForMode(m, true); // 悬停弹出：标记需自动关闭
        } else if (wParam == kCalAutoCloseTimer) {
            KillTimer(hwnd, kCalAutoCloseTimer);
            // 鼠标已移开 1 秒：关闭悬停弹出的浮层
            if (self->mode == kDailyStats && self->calOpen_ && self->calAutoClose_) {
                self->calOpen_ = false;
                self->calAutoClose_ = false;
                self->calDrag_ = 0;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        } else if (wParam == kHeatMonHoverTimer) {
            KillTimer(hwnd, kHeatMonHoverTimer);
            const int want = self->heatMonHover_;
            self->heatMonHover_ = 0;
            // 悬停到点：仍在「年月」按钮上才弹月份浮层
            if (self->mode == kDailyStats && self->dailyView_ == 2 && want && !self->heatMonOpen_) {
                self->heatMonOpen_ = true;
                self->heatMonAutoClose_ = true;
                {
                    const std::wstring today = wcn::TodayString();
                    self->heatMonYear_ = self->heatYear_ ? self->heatYear_ : _wtoi(today.substr(0, 4).c_str());
                }
                self->chartHotSel_ = -1; // 与图表 tooltip 互斥
                KillTimer(hwnd, kHeatMonAutoCloseTimer);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        } else if (wParam == kHeatMonAutoCloseTimer) {
            KillTimer(hwnd, kHeatMonAutoCloseTimer);
            if (self->mode == kDailyStats && self->heatMonOpen_ && self->heatMonAutoClose_) {
                self->heatMonOpen_ = false;
                self->heatMonAutoClose_ = false;
                self->heatMonHover_ = 0;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        } else if (wParam == kHelpTimer) {
            KillTimer(hwnd, kHelpTimer);
            const HelpTip* tip = HelpFor(self->helpHover, self->mode);
            if (tip && self->helpHit != self->helpHover) {
                Log(L"panel: 显示说明 %s", tip->title);
                self->SetHelp(self->helpHover);
            }
        }
        return 0;
    }
    case WM_DROPFILES: {
        if (self->mode != kAvatars) {
            DragFinish(reinterpret_cast<HDROP>(wParam));
            return 0;
        }
        auto drop = reinterpret_cast<HDROP>(wParam);
        POINT pt{};
        DragQueryPoint(drop, &pt);
        wchar_t file[MAX_PATH]{};
        const UINT got = DragQueryFileW(drop, 0, file, UINT(std::size(file)));
        DragFinish(drop);
        const float x = float(pt.x) / self->s, y = float(pt.y) / self->s;
        int row = -1;
        for (int i = 0; i < int(self->rMuteRow.size()); ++i)
            if (InRect(self->rMuteRow[size_t(i)], x, y))
                row = self->muteScroll + i;
        if (got > 0 && row >= 0 && row < int(self->rows_.size())) {
            Log(L"avatar: 拖入 %s -> [%s]", file, self->rows_[size_t(row)].text.c_str());
            self->BindAvatarFile(self->rows_[size_t(row)].text, file);
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        // 光标在滑块行上：滚轮微调 ±1（Ctrl ±10）。拖动每像素约 2-3，精确值靠滚轮或点数值手动输入。
        {
            POINT cpt;
            cpt.x = (short)LOWORD(lParam);
            cpt.y = (short)HIWORD(lParam);
            ScreenToClient(hwnd, &cpt);
            if (const int si = SliderIndex(self->HitTest(cpt.x / self->s, cpt.y / self->s)); si >= 0) {
                if (self->st.render != kRenderCustom)
                    PromoteToCustom(self->st);
                const bool mac = IsMacStyle(self->st);
                const int step = (GET_KEYSTATE_WPARAM(wParam) & MK_CONTROL) ? 10 : 1;
                const int dir = GET_WHEEL_DELTA_WPARAM(wParam) > 0 ? 1 : -1;
                int& ref = SlideRef(self->st, si);
                const int nv = std::clamp(ref + dir * step, SliderMin(si, mac), SliderMax(si, mac));
                if (nv != ref) {
                    ref = nv;
                    if (self->changed)
                        self->changed(self->st);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
        }
        if (self->mode == kMuted || self->mode == kWatched || self->mode == kAvatars) {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            const int visible = self->mode == kAvatars ? self->avatarRows_ : kMuteVisible;
            const int maxScroll = std::max(0, int(self->rows_.size()) - visible);
            const int next = std::clamp(self->muteScroll + (delta > 0 ? -1 : 1), 0, maxScroll);
            if (next != self->muteScroll) {
                self->muteScroll = next;
                self->Layout();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        }
        return 0;
    case WM_SETTINGCHANGE:
        if (self->st.theme == 0) {
            self->dark = SystemUsesDark();
            self->ApplyDwm();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd, 1);
        KillTimer(hwnd, 2);
        KillTimer(hwnd, kHelpTimer);
        KillTimer(hwnd, kCalHoverTimer);
        KillTimer(hwnd, kCalAutoCloseTimer);
        KillTimer(hwnd, kHeatMonHoverTimer);
        KillTimer(hwnd, kHeatMonAutoCloseTimer);
        self->hwnd = nullptr;
        self->edit_ = nullptr; // 子窗口随父窗口一起销毁
        self->numEdit_ = nullptr;
        self->numField_ = 0;
        if (self->numFont_) {
            DeleteObject(self->numFont_);
            self->numFont_ = nullptr;
        }
        if (self->slideFont_) {
            DeleteObject(self->slideFont_);
            self->slideFont_ = nullptr;
        }
        if (self->editFont_) {
            DeleteObject(self->editFont_);
            self->editFont_ = nullptr;
        }
        if (self->editBrush_) {
            DeleteObject(self->editBrush_);
            self->editBrush_ = nullptr;
        }
        self->rt.Reset();
        // 关窗只销毁了窗口，全局 unique_ptr 仍持有这个 Panel 对象。
        // 重资源不清的话会一直常驻，直到下次打开同类面板 make_unique 覆盖才析构——
        // 四个面板各有自己的一份，叠加起来很可观（实测关窗后 Private 不回落）。
        // 下次打开是全新对象 + Create() 里重建工厂/字体，所以这里清掉是安全的。
        self->d2d.Reset();
        self->dwrite.Reset();
        self->wic.Reset();
        self->fTitle.Reset();
        self->fBody.Reset();
        self->fSmall.Reset();
        self->fNum.Reset();
        self->fRadio.Reset();
        self->icon.Reset();
        self->iconTried = false;
        self->avatarBmps_.clear();
        self->avatarBad_.clear();
        self->rows_.clear();
        self->rMuteRow.clear();
        self->scanned_.clear();
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

bool SettingsPanelOpen()
{
    return g_settings && g_settings->hwnd;
}

void OpenSettings(HWND owner, const AppSettings& initial, SettingsChanged onChange, SettingsPreview onPreview,
                  SettingsChats onChats, SettingsDeepScan onDeepScan)
{
    if (g_settings && g_settings->hwnd) {
        SetForegroundWindow(g_settings->hwnd);
        return;
    }
    g_settings = std::make_unique<Panel>();
    // --advanced / --avatars / --sources 直开对应页（自检截图用）
    const wchar_t* cmd = GetCommandLineW();
    const int mode = cmd ? (wcsstr(cmd, L"--advanced") ? kAdvanced
                            : (wcsstr(cmd, L"--avatars") ? kAvatars : (wcsstr(cmd, L"--sources") ? kSources : kSettings)))
                         : kSettings;
    if (!g_settings->Create(mode, owner, initial, std::move(onChange), std::move(onPreview), std::move(onChats),
                            std::move(onDeepScan))) {
        g_settings.reset();
        Log(L"panel: 创建设置窗口失败");
    }
    // 自检截图用：--confirm 直带出「一键清空」确认弹窗，--confirmgrab 直带出「一键抓取」确认弹窗
    if (g_settings && cmd && wcsstr(cmd, L"--confirm"))
        g_settings->confirmWhat_ = wcsstr(cmd, L"--confirmgrab") ? 2 : 1;
}

void RefreshSettingsMutes(const std::vector<std::wstring>& names)
{
    if (!g_settings || !g_settings->hwnd)
        return;
    g_settings->st.muteChats = names;
    g_settings->ReloadChats();
    InvalidateRect(g_settings->hwnd, nullptr, FALSE);
}

void RefreshSettingsAvatars(const std::vector<std::pair<std::wstring, std::wstring>>& avatars)
{
    if (!g_settings || !g_settings->hwnd)
        return;
    g_settings->st.avatars = avatars;
    InvalidateRect(g_settings->hwnd, nullptr, FALSE);
}

void RefreshSettingsChats(std::vector<std::wstring> names)
{
    Panel* p = g_settings.get();
    if (!p || !p->hwnd)
        return;
    {
        std::lock_guard lock(g_scanMutex);
        g_scanNames = std::move(names);
        g_scanReady = true;
    }
    PostMessageW(p->hwnd, Panel::kScanDone, 0, 0);
}

void SetUpdateCheck(UpdateCheck fn)
{
    g_updateCheck = std::move(fn);
}

void SetDashboardProvider(DashboardProvider fn) { g_dashboardProvider = std::move(fn); }
void SetDashboardAction(DashboardAction fn) { g_dashboardAction = std::move(fn); }

void SetUpdateStatus(const std::wstring& text, bool ok)
{
    if (!g_about || !g_about->hwnd)
        return; // 关于页没开：状态行没人看，不强行弹面板
    g_about->checkUpdatePhase_ = 0;
    g_about->updateStatus_ = text;
    g_about->updateStatusOk_ = ok;
    InvalidateRect(g_about->hwnd, nullptr, FALSE);
}

void SetUpdateProgress(int percent)
{
    if (!g_about || !g_about->hwnd)
        return;
    PostMessageW(g_about->hwnd, Panel::kUpdateProgress, WPARAM(percent), 0);
}

void ShowUpdateConfirm(const std::wstring& title, const std::vector<std::wstring>& lines,
                       const std::wstring& yesText, const std::wstring& noText, std::function<void(bool)> cb)
{
    // 下载完成时用户可能已经关掉关于页：决策弹窗必须可见，所以必要时重新打开。
    if (!g_about || !g_about->hwnd)
        OpenAbout(nullptr);
    if (!g_about || !g_about->hwnd) {
        if (cb)
            cb(false); // 面板都开不出来就当取消，别把 job / 文件链路留在半路
        return;
    }
    g_about->checkUpdatePhase_ = 0;
    g_about->updateStatus_.clear();
    g_about->updateProgress_ = -1;
    g_about->confirmWhat_ = 3;
    g_about->confirmTitle_ = title;
    g_about->confirmBody_.clear();
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i)
            g_about->confirmBody_ += L'\n';
        g_about->confirmBody_ += lines[i];
    }
    g_about->confirmYes_ = yesText;
    g_about->confirmNo_ = noText;
    g_about->confirmCb_ = std::move(cb);
    g_about->hover = g_about->pressed = kNone;
    SetForegroundWindow(g_about->hwnd);
    InvalidateRect(g_about->hwnd, nullptr, FALSE);
}

// 独立页面沿用主配置的主题模式（否则默认 kThemeAuto 只跟随系统，不跟随用户选的浅色/深色/随背景）
static AppSettings StandaloneSettings()
{
    AppSettings s;
    const std::wstring path = wcn::AppDataDir() + L"\\config.ini";
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return s;
    std::string raw;
    char buf[4096];
    DWORD read = 0;
    while (ReadFile(f, buf, sizeof(buf), &read, nullptr) && read > 0)
        raw.append(buf, read);
    CloseHandle(f);
    std::wstring text;
    if (!raw.empty()) {
        const int n = MultiByteToWideChar(CP_UTF8, 0, raw.data(), static_cast<int>(raw.size()), nullptr, 0);
        text.resize(n);
        MultiByteToWideChar(CP_UTF8, 0, raw.data(), static_cast<int>(raw.size()), text.data(), n);
    }
    std::wstring theme;
    size_t p = std::wstring::npos;
    if (const size_t at = text.find(L"\ntheme="); at != std::wstring::npos)
        p = at + 7;
    else if (text.starts_with(L"theme="))
        p = 6;
    if (p != std::wstring::npos) {
        const size_t e = text.find(L'\n', p);
        theme = text.substr(p, e == std::wstring::npos ? std::wstring::npos : e - p);
        while (!theme.empty() && (theme.back() == L'\r' || theme.back() == L' '))
            theme.pop_back();
    }
    s.theme = theme == L"light" ? kThemeLight
            : theme == L"dark" ? kThemeDark
            : theme == L"adaptive" ? kThemeAdaptive : kThemeAuto;
    return s;
}

void OpenDashboard(HWND owner)
{
    if (g_dashboard && g_dashboard->hwnd) {
        SetForegroundWindow(g_dashboard->hwnd);
        InvalidateRect(g_dashboard->hwnd, nullptr, FALSE);
        return;
    }
    g_dashboard = std::make_unique<Panel>();
    if (!g_dashboard->Create(kDashboard, owner, StandaloneSettings(), nullptr, {}, {}, {})) {
        g_dashboard.reset();
        Log(L"panel: 创建仪表盘窗口失败");
    }
}

void RefreshDashboard()
{
    if (g_dashboard && g_dashboard->hwnd)
        InvalidateRect(g_dashboard->hwnd, nullptr, FALSE);
}

void OpenDailyStats(HWND owner)
{
    if (g_dailyStats && g_dailyStats->hwnd) {
        SetForegroundWindow(g_dailyStats->hwnd);
        InvalidateRect(g_dailyStats->hwnd, nullptr, FALSE);
        return;
    }
    g_dailyStats = std::make_unique<Panel>();
    if (!g_dailyStats->Create(kDailyStats, owner, StandaloneSettings(), nullptr, {}, {}, {})) {
        g_dailyStats.reset();
        Log(L"panel: 创建每日统计窗口失败");
    }
}

void ShowDashboardConfirm(const std::wstring& title, const std::vector<std::wstring>& lines,
                          const std::wstring& yesText, const std::wstring& noText, std::function<void(bool)> cb)
{
    if (!g_dashboard || !g_dashboard->hwnd)
        OpenDashboard(nullptr);
    if (!g_dashboard || !g_dashboard->hwnd) {
        if (cb)
            cb(false);
        return;
    }
    g_dashboard->confirmWhat_ = 3;
    g_dashboard->confirmTitle_ = title;
    g_dashboard->confirmBody_.clear();
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i)
            g_dashboard->confirmBody_ += L'\n';
        g_dashboard->confirmBody_ += lines[i];
    }
    g_dashboard->confirmYes_ = yesText;
    g_dashboard->confirmNo_ = noText;
    g_dashboard->confirmCb_ = std::move(cb);
    g_dashboard->hover = g_dashboard->pressed = kNone;
    SetForegroundWindow(g_dashboard->hwnd);
    InvalidateRect(g_dashboard->hwnd, nullptr, FALSE);
}

void OpenAbout(HWND owner)
{
    if (g_about && g_about->hwnd) {
        SetForegroundWindow(g_about->hwnd);
        return;
    }
    g_about = std::make_unique<Panel>();
    if (!g_about->Create(kAbout, owner, StandaloneSettings(), nullptr, {}, {}, {})) {
        g_about.reset();
        Log(L"panel: 创建关于窗口失败");
    }
}

void OpenDonate(HWND owner)
{
    if (g_donate && g_donate->hwnd) {
        SetForegroundWindow(g_donate->hwnd);
        return;
    }
    g_donate = std::make_unique<Panel>();
    if (!g_donate->Create(kDonate, owner, StandaloneSettings(), nullptr, {}, {}, {})) {
        g_donate.reset();
        Log(L"panel: 创建打赏窗口失败");
    }
}

void OpenDonateRank(HWND owner)
{
    if (g_donateRank && g_donateRank->hwnd) {
        SetForegroundWindow(g_donateRank->hwnd);
        wcn::donors::RequestRefresh(g_donateRank->hwnd);
        return;
    }
    g_donateRank = std::make_unique<Panel>();
    if (!g_donateRank->Create(kDonateRank, owner, StandaloneSettings(), nullptr, {}, {}, {})) {
        g_donateRank.reset();
        Log(L"panel: 创建打赏榜窗口失败");
        return;
    }
    wcn::donors::RequestRefresh(g_donateRank->hwnd);
}

void OpenPrinciple(HWND owner)
{
    if (g_principle && g_principle->hwnd) {
        SetForegroundWindow(g_principle->hwnd);
        return;
    }
    g_principle = std::make_unique<Panel>();
    if (!g_principle->Create(kPrinciple, owner, StandaloneSettings(), nullptr, {}, {}, {})) {
        g_principle.reset();
        Log(L"panel: 创建实现原理窗口失败");
    }
}

void OpenProcs(HWND owner, const std::vector<std::wstring>& initial, SettingsChanged onChange)
{
    if (g_procs && g_procs->hwnd) {
        SetForegroundWindow(g_procs->hwnd);
        return;
    }
    g_procs = std::make_unique<Panel>();
    AppSettings s;
    s.wechatProcs = initial;
    // 进程面板只用一个改动回调把 wechatProcs 带出去；其它字段保持默认
    if (!g_procs->Create(kProcs, owner, s, std::move(onChange), {}, {}, {})) {
        g_procs.reset();
        Log(L"panel: 创建添加微信进程窗口失败");
    }
}

bool PanelsOpen()
{
    return (g_settings && g_settings->hwnd) || (g_about && g_about->hwnd) || (g_procs && g_procs->hwnd) ||
           (g_principle && g_principle->hwnd) || (g_donateRank && g_donateRank->hwnd) ||
           (g_dashboard && g_dashboard->hwnd) || (g_dailyStats && g_dailyStats->hwnd);
}

void CloseAllPanels()
{
    if (g_settings && g_settings->hwnd)
        g_settings->Close();
    if (g_about && g_about->hwnd)
        g_about->Close();
    if (g_procs && g_procs->hwnd)
        g_procs->Close();
    if (g_principle && g_principle->hwnd)
        g_principle->Close();
    if (g_donateRank && g_donateRank->hwnd)
        g_donateRank->Close();
    if (g_dashboard && g_dashboard->hwnd)
        g_dashboard->Close();
    if (g_dailyStats && g_dailyStats->hwnd)
        g_dailyStats->Close();
}

} // namespace wcn