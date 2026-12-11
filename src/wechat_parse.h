// WeChat 消息行解析与差异计算（纯逻辑，无 Win32 依赖，可单测）。
// 算法取自 atrium-desktop 的 native/core/shell/wechat_source.cpp（MIT），
// 保留其“行名分行解析 + 未读数上升判定”的思路，去掉了与本程序无关的部分。
#pragma once

#include <string>
#include <vector>
#include <map>

namespace wcn {

// 来源：多开微信里某个实例的自定义标识。存 sources.txt，一行一条。
// 匹配优先级：pid 精确 → 锚点会话名命中 → exe 名唯一时兜底。
struct SourceEntry {
    unsigned long pid = 0;   // 识别时的 pid（本次运行精确匹配；重启会变）
    std::wstring exe;        // exe 进程名（Weixin.exe / Weixi1.exe），跨重启兜底用
    std::wstring anchor;     // 专属会话名：消息来自这个会话就认作该来源（重启后 pid 变了也能认）
    std::wstring title;      // 自定义标题，卡片显示成 [标题] 会话名
    std::wstring image;      // 自定义图片路径，覆盖卡片头像
    bool notify = true;      // 「显示通知」勾选（行内勾选框）：false = 该实例只识别不弹通知卡
    bool operator==(const SourceEntry&) const = default;
};

struct Notice {
    std::wstring chat;    // 会话名
    std::wstring summary; // 最新一条消息的摘要
    std::wstring exe;     // Weixin.exe 完整路径（用于取图标）
    unsigned long pid = 0;
    int unread = 0;       // 当前该会话未读数
    bool rose = false;    // true: 新消息；false: 已被读掉
    bool muted = false;   // 微信里设了「消息免打扰」（@我 可破例放行）
    bool atMe = false;    // 摘要命中 @我（纯文本判断，不管开关；由调用方决定信不信）
    std::wstring sourceTitle; // 命中的来源标题（命中没有就为空）
    std::wstring sourceImage; // 命中的来源图片路径（覆盖卡片头像，没有就为空）
    bool drag = false;        // true: 测试卡（效果测试），开了「自定义位置」可按住左键拖到任意位置
    bool demoHold = false;    // true: 演示卡（堆叠翻页），不自动消失
};

struct WeChatRow {
    std::wstring chat;
    std::wstring summary;
    int unread = 0;
    bool muted = false;
    bool collapsed = false;
    bool official = false; // 公众号/订阅号/服务号 聚合行
    std::wstring time;     // 会话行右侧的消息时间（14:35 / 昨天 / 星期三…）：
                           // 摘要固定为 [有人@我] 且未读为 0 时，时间变化是唯一能识别「又一次 @我」的信号
};

struct ChatState {
    int unread = 0;
    std::wstring summary;
    std::wstring time;
};

bool IsWeChatTime(const std::wstring& s);
bool IsCollapsedWeChatRow(const std::wstring& chat);
bool IsOfficialWeChatRow(const std::wstring& chat);
WeChatRow ParseWeChatRow(const std::wstring& name, const std::wstring& fallbackText = {}, const std::wstring& itemStatus = {});
std::wstring Trim(const std::wstring& s);

// baseline=false 时只建立基线、不出卡；emitExisting=true 时首次建立基线也把已存在的未读当新消息抛出。
// 静音会话仍生成候选并打上 Notice.muted，实际放行交给 DecideNotifyGate 的 quiet 参数：
// 默认静音一律拦，只有 @我（notify_at_me）才放行；blockOfficial 时公众号行忽略。
// atMeEnabled + myNames：摘要变化且命中 @我 时算新消息，不受 allowSummaryOnly（微信前台宽限）限制——
// 免打扰群未读常卡在 99+ 不涨，@我 只能靠摘要变化识别；「[有人@我]」是微信系统标记，不可能是自己打字产生的。
// redPacketEnabled：摘要变成红包时同样算新消息（发红包不会让未读涨，只能靠摘要识别）。
std::vector<Notice> DiffWeChatRows(const std::vector<std::pair<std::wstring, WeChatRow>>& rows, bool baseline, bool blockOfficial,
                                   std::map<std::wstring, ChatState>& states, bool allowOpenSummary = true,
                                   bool emitExisting = false, bool notifyMuted = false, bool allowSummaryOnly = true,
                                   bool atMeEnabled = false, const std::vector<std::wstring>& myNames = {},
                                   bool redPacketEnabled = false);
// 未读总数（含静音会话，与微信托盘角标一致）。
int SumWeChatUnread(const std::vector<std::pair<std::wstring, WeChatRow>>& rows, bool blockOfficial);

// 会话名是否在“不显示”名单里（不区分大小写、忽略首尾空白）。
bool ChatNameMuted(const std::vector<std::wstring>& names, const std::wstring& chat);

// 群消息摘要里的发送者名：「勿念: 测试2」-> 「勿念」。单聊/认不出来时返回空。
std::wstring SenderOf(const std::wstring& summary);

// 摘要里是否像「有人@我」：群里被 @ 时微信会把摘要写成 [有人@我]，或者直接写 @<我的昵称>。
// myNames 是配置里的 my_names（我的昵称/别名），用来认「@阿阿阿默」这种写法。
// 只是文本判断，可能被「有人真的打了 @我 三个字」误命中，所以只在开了 notify_at_me 时用。
bool SummaryLooksAtMe(const std::wstring& summary, const std::vector<std::wstring>& myNames = {});

// 摘要里是否像微信红包：[微信红包] / [红包] / [微信红包] 恭喜发财…。
// 红包特别提醒开关打开时，静音群/不显示名单里的红包也破例放行。
bool SummaryLooksRedPacket(const std::wstring& summary);

// 一条消息该不该出卡（纯逻辑，可单测）。
// 超关注名单用精确匹配：会话名或群消息发送者名必须与名单里的整名一致（忽略大小写/首尾空白）；
// 短名不再包含长名，也不再拿整条摘要兜底。名单只负责「命中就放行（能破微信免打扰，破不了不显示名单）」，
// 其余照常按不显示名单判断。
// quiet=true 表示该会话是微信「消息免打扰」且 notify_muted=0；默认一律跳过，
// 命中关注名单、红包特别提醒且摘要是红包、或 atMeEnabled 且摘要命中 @我 时才破例。
// 优先级：不显示名单（绝对屏蔽，唯一破例 = mute_kw_notify 开且内容关键词命中）
// > watch_only > 关注命中 / 内容关键词命中（免打扰会话也提醒）/ 红包特别提醒（可破静音）> 微信免打扰（@我 可破）> @我。
enum class NotifyGate { Notify, SkipMuted, SkipWatchOnly, SkipQuiet };
NotifyGate DecideNotifyGate(const std::wstring& chat, const std::wstring& summary,
                            const std::vector<std::wstring>& watch, const std::vector<std::wstring>& mute,
                            bool atMeEnabled, const std::vector<std::wstring>& myNames = {},
                            bool watchOnly = false, bool quiet = false, bool redPacketEnabled = false,
                            const std::vector<std::wstring>& contentKw = {}, bool muteKwNotify = false);

// 配置里 mute_chats 的读写：用 | 分隔；解析时去空白、去重、丢掉空项。
std::vector<std::wstring> SplitChatNames(const std::wstring& text);
std::wstring JoinChatNames(const std::vector<std::wstring>& names);

} // namespace wcn
