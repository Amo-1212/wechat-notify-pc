#include "wechat_parse.h"

#include <algorithm>
#include <cwctype>
#include <cstdlib>
#include <string_view>

namespace wcn {

namespace {

bool IsDigits(const std::wstring& s)
{
    return !s.empty() && std::ranges::all_of(s, [](wchar_t c) { return iswdigit(c) != 0; });
}

bool EndsWithNoCase(const std::wstring& s, const wchar_t* suffix)
{
    const size_t n = wcslen(suffix);
    return s.size() >= n && _wcsicmp(s.c_str() + s.size() - n, suffix) == 0;
}

// "消息免打扰" 作为独立词出现才算（摘要里可能出现这四个字）。
bool IsMutedText(const std::wstring& line)
{
    constexpr std::wstring_view kWords[] = {L"\u6d88\u606f\u514d\u6253\u6270", L"\u514d\u6253\u6270", L"\u8a0a\u606f\u514d\u6253\u64fe",
                                            L"\u514d\u6253\u64fe"};
    constexpr const wchar_t* kLines[] = {L"Mute Notifications", L"Notifications Muted", L"Muted"};
    const std::wstring t = Trim(line);
    if (std::ranges::any_of(kLines, [&](const wchar_t* m) { return _wcsicmp(t.c_str(), m) == 0; }))
        return true;
    for (size_t from = 0; from < t.size();) {
        const size_t end = std::min(t.find(L' ', from), t.size());
        const std::wstring_view word(t.data() + from, end - from);
        if (std::ranges::find(kWords, word) != std::end(kWords))
            return true;
        from = end + 1;
    }
    return false;
}

// UIA 的 ItemStatus 是控件状态而非正文：整串里出现标记即可。
bool ContainsMuteStatus(const std::wstring& status)
{
    std::wstring lower(status);
    std::ranges::transform(lower, lower.begin(), [](wchar_t c) { return wchar_t(towlower(c)); });
    return status.find(L"\u514d\u6253\u6270") != std::wstring::npos || status.find(L"\u514d\u6253\u64fe") != std::wstring::npos ||
           lower.find(L"mute") != std::wstring::npos;
}

bool IsPinLine(const std::wstring& line) { return line == L"\u5df2\u7f6e\u9876" || _wcsicmp(line.c_str(), L"Pinned") == 0; }

int ParseUnreadTag(std::wstring tag)
{
    tag = Trim(tag);
    constexpr const wchar_t* kSuffixes[] = {L"\u6761", L" unread", L" messages", L" message"};
    std::wstring num;
    for (const wchar_t* suffix : kSuffixes) {
        if (EndsWithNoCase(tag, suffix)) {
            num = Trim(tag.substr(0, tag.size() - wcslen(suffix)));
            break;
        }
    }
    if (num.empty())
        return 0;
    if (num.back() == L'+')
        num.pop_back();
    if (!IsDigits(num))
        return 0;
    return _wtoi(num.c_str());
}

bool ParseUnreadPrefix(const std::wstring& line, int& unread, std::wstring& rest)
{
    if (line.size() < 4 || line[0] != L'[')
        return false;
    const size_t close = line.find(L']');
    if (close == std::wstring::npos || close <= 1)
        return false;
    const int count = ParseUnreadTag(line.substr(1, close - 1));
    if (count > 0) {
        unread = count;
        rest = Trim(line.substr(close + 1));
        return true;
    }
    // [有人@我] 之类的角标可能排在 [N条] 前面。
    const std::wstring tail = Trim(line.substr(close + 1));
    if (tail.size() >= 4 && tail[0] == L'[')
        return ParseUnreadPrefix(tail, unread, rest);
    return false;
}

bool IsAmPmTime(const std::wstring& t)
{
    if (t.size() < 4 || (!EndsWithNoCase(t, L"AM") && !EndsWithNoCase(t, L"PM")))
        return false;
    const std::wstring head = Trim(t.substr(0, t.size() - 2));
    return head.find(L':') != std::wstring::npos &&
           std::ranges::all_of(head, [](wchar_t c) { return iswdigit(c) || c == L':'; });
}

bool IsCjkDate(const std::wstring& t)
{
    if (!t.ends_with(L"\u65e5") || t.find(L'\u6708') == std::wstring::npos)
        return false;
    bool hasDigit = false;
    for (wchar_t c : t) {
        if (iswdigit(c))
            hasDigit = true;
        else if (c != L'\u5e74' && c != L'\u6708' && c != L'\u65e5')
            return false;
    }
    return hasDigit;
}

} // namespace

std::wstring Trim(const std::wstring& s)
{
    size_t b = s.find_first_not_of(L" \t\r\n");
    if (b == std::wstring::npos)
        return {};
    size_t e = s.find_last_not_of(L" \t\r\n");
    return s.substr(b, e - b + 1);
}

bool IsWeChatTime(const std::wstring& s)
{
    const std::wstring t = Trim(s);
    if (t.empty() || t.size() > 24)
        return false;
    if (t == L"\u521a\u521a" || t == L"\u6628\u5929" || t == L"\u524d\u5929" || t.starts_with(L"\u661f\u671f") ||
        _wcsicmp(t.c_str(), L"Yesterday") == 0)
        return true;
    if (t.ends_with(L"\u5206\u949f\u524d") && t.size() > 3 && IsDigits(t.substr(0, t.size() - 3)))
        return true;
    if (t.ends_with(L"\u5c0f\u65f6\u524d") && t.size() > 3 && IsDigits(t.substr(0, t.size() - 3)))
        return true;
    if (IsAmPmTime(t) || IsCjkDate(t))
        return true;
    return std::ranges::any_of(t, [](wchar_t c) { return iswdigit(c) != 0; }) &&
           std::ranges::any_of(t, [](wchar_t c) { return c == L':' || c == L'/' || c == L'-'; }) &&
           std::ranges::all_of(t, [](wchar_t c) { return iswdigit(c) || c == L':' || c == L'/' || c == L'-'; });
}

bool IsCollapsedWeChatRow(const std::wstring& chat)
{
    const std::wstring t = Trim(chat);
    return t == L"\u6298\u53e0\u7684\u7fa4\u804a" || t == L"\u6298\u53e0\u7f6e\u9876\u804a\u5929" || t == L"\u6298\u53e0\u7684\u804a\u5929" ||
           _wcsicmp(t.c_str(), L"Collapsed Chats") == 0 || _wcsicmp(t.c_str(), L"Folded Group Chats") == 0;
}

bool IsOfficialWeChatRow(const std::wstring& chat)
{
    const std::wstring t = Trim(chat);
    constexpr const wchar_t* kNames[] = {L"\u516c\u4f17\u53f7",        L"\u8ba2\u9605\u53f7",     L"\u8ba2\u9605\u53f7\u6d88\u606f",
                                         L"\u670d\u52a1\u53f7",        L"\u670d\u52a1\u53f7\u6d88\u606f", L"Official Accounts",
                                         L"Subscriptions", L"Subscription Accounts", L"Service Accounts"};
    return std::ranges::any_of(kNames, [&](const wchar_t* n) { return _wcsicmp(t.c_str(), n) == 0; });
}

// 行名逐行：会话名；可选的标签/置顶行；"[N条] 摘要" 或 "[N条]" + 下一行摘要，
// 已读时只有摘要；时间；静音会话的 "消息免打扰"。
WeChatRow ParseWeChatRow(const std::wstring& name, const std::wstring& fallbackText, const std::wstring& itemStatus)
{
    std::vector<std::wstring> lines;
    size_t from = 0;
    for (;;) {
        const size_t nl = name.find(L'\n', from);
        lines.push_back(Trim(name.substr(from, nl == std::wstring::npos ? std::wstring::npos : nl - from)));
        if (nl == std::wstring::npos)
            break;
        from = nl + 1;
    }
    WeChatRow r;
    if (lines.empty())
        return r;
    r.chat = lines[0];
    r.collapsed = IsCollapsedWeChatRow(r.chat);
    r.official = IsOfficialWeChatRow(r.chat);
    r.muted = r.collapsed || IsMutedText(fallbackText) || ContainsMuteStatus(itemStatus);
    bool sawUnread = false;
    bool summaryAfterUnread = false;
    std::wstring preTag;
    for (size_t i = 1; i < lines.size(); ++i) {
        const std::wstring& l = lines[i];
        if (l.empty() || IsPinLine(l))
            continue;
        if (IsMutedText(l)) {
            r.muted = true;
            continue;
        }
        int count = 0;
        std::wstring rest;
        if (r.unread == 0 && ParseUnreadPrefix(l, count, rest)) {
            r.unread = count;
            sawUnread = true;
            if (!r.summary.empty() && !summaryAfterUnread) {
                preTag = std::move(r.summary);
                r.summary.clear();
            }
            if (!rest.empty() && !IsWeChatTime(rest)) {
                r.summary = std::move(rest);
                summaryAfterUnread = true;
            }
            continue;
        }
        if (IsWeChatTime(l)) {
            // 记下消息时间：摘要固定成 [有人@我]、未读为 0 时，时间变化是识别「又一次 @我」的唯一信号。
            if (r.time.empty())
                r.time = l;
        } else {
            if (sawUnread && !summaryAfterUnread) {
                r.summary = l;
                summaryAfterUnread = true;
            } else if (r.summary.empty()) {
                r.summary = l;
            }
        }
    }
    if (r.summary.empty()) {
        const std::wstring fb = Trim(fallbackText);
        if (!fb.empty() && fb != r.chat && !IsWeChatTime(fb) && !IsMutedText(fb) && !IsPinLine(fb))
            r.summary = fb;
        else if (!preTag.empty())
            r.summary = std::move(preTag);
    }
    return r;
}

std::vector<Notice> DiffWeChatRows(const std::vector<std::pair<std::wstring, WeChatRow>>& rows, bool baseline, bool blockOfficial,
                                   std::map<std::wstring, ChatState>& states, bool allowOpenSummary, bool emitExisting,
                                   bool notifyMuted, bool allowSummaryOnly, bool atMeEnabled,
                                   const std::vector<std::wstring>& myNames, bool redPacketEnabled)
{
    std::vector<Notice> events;
    (void)allowOpenSummary; // 预览变化不再单独触发提醒，见下面 saturatedRose 的注释
    (void)notifyMuted;      // 静音过滤已移到 DecideNotifyGate（quiet 参数），这里只负责打 Notice.muted 标记
    for (size_t i = 0; i < rows.size(); ++i) {
        const auto& [key, r] = rows[i];
        auto old = states.find(key);
        const bool seenBefore = old != states.end();
        const int oldUnread = seenBefore ? old->second.unread : 0;
        // 微信免打扰不再在这里一刀切：候选照样产出并带上 muted 标记，
        // 让 DecideNotifyGate 决定「只有 @我 破例」；折叠和公众号仍直接跳过。
        const bool suppressed = r.collapsed || (blockOfficial && r.official);
        // 没见过的会话只在列表最上面（新消息落点）才算数，滚动会把旧会话带进视图。
        const bool countRose = seenBefore ? r.unread > oldUnread : (r.unread > 0 && i < 3);
        const bool summaryChanged = seenBefore && !r.summary.empty() && r.summary != old->second.summary;
        // 消息时间变化：摘要固定成 [有人@我]、未读为 0（用户正开着该群）时，这是唯一能识别「又一次 @我」的信号。
        const bool timeChanged = seenBefore && !r.time.empty() && r.time != old->second.time;
        // 只有"预览变了、未读没变"这一种情况才可能是自己发的消息（自己发的不会让未读涨）。
        // 99+ 的群未读不再涨，只能靠预览变化，这条仍收 allowSummaryOnly 约束。
        const bool saturatedRose = allowSummaryOnly && (summaryChanged || timeChanged) && r.unread >= 99 && oldUnread >= 99;
        // @我 例外：命中 @我 的会话，摘要或消息时间变了就算新消息，不受 allowSummaryOnly（微信前台 8 秒宽限）限制。
        // 「[有人@我]」是微信系统标记、不是自己打字能产生的；同一群连续 @我 时摘要文本不变，
        // 但消息时间会更新（14:34→14:35），所以时间变化也必须认。
        const bool atMeRose = atMeEnabled && (summaryChanged || timeChanged) && SummaryLooksAtMe(r.summary, myNames);
        // 红包特别提醒：发红包不会让未读涨，只能靠摘要变化识别（不受前台宽限限制）。
        const bool redPacketRose = redPacketEnabled && summaryChanged && SummaryLooksRedPacket(r.summary);
        // 这里**不再**把"预览变了、未读 0→0"当成新消息：它和自我发送在数据上完全一样，
        // 而误报（自己在微信里打字发出去就弹一张）的代价远大于漏报（用户正看着那个会话，本来也不需要提醒）。
        // allowOpenSummary 参数保留但不再参与判断，调用点照旧传值。
        // 首次建立基线时，把列表顶部已存在的未读也当一次新消息（用户刚启动程序时的预期）。
        const bool firstSeen = !baseline && emitExisting && !suppressed && r.unread > 0 && i < 3;
        const bool rose = firstSeen || (baseline && !suppressed && (countRose || saturatedRose || atMeRose || redPacketRose));
        const bool read = seenBefore && oldUnread > 0 && r.unread == 0;
        if (rose || read) {
            Notice ev;
            ev.chat = r.chat;
            ev.summary = r.summary;
            ev.unread = r.unread;
            ev.rose = rose;
            ev.muted = r.muted;
            // 不管开关开没开都标上：@我 的识别要留给 DecideNotifyGate 和「勿扰时@我会通知」用。
            ev.atMe = SummaryLooksAtMe(r.summary, myNames);
            events.push_back(std::move(ev));
        }
        states[key] = ChatState{r.unread, r.summary, r.time};
    }
    if (states.size() > 512) {
        std::erase_if(states, [&](const auto& kv) {
            return std::ranges::none_of(rows, [&](const auto& row) { return row.first == kv.first; });
        });
        while (states.size() > 512)
            states.erase(states.begin());
    }
    return events;
}

int SumWeChatUnread(const std::vector<std::pair<std::wstring, WeChatRow>>& rows, bool blockOfficial)
{
    int total = 0;
    for (const auto& [key, r] : rows) {
        // 静音会话也计入总数：托盘提示要和微信自己的角标一致。
        if (!r.collapsed && !(blockOfficial && r.official) && r.unread > 0)
            total += r.unread;
    }
    return total;
}

namespace {

std::wstring Lower(std::wstring s)
{
    std::ranges::transform(s, s.begin(), [](wchar_t c) { return wchar_t(towlower(c)); });
    return s;
}

// 精确名单（超关注）：大小写不敏感、忽略首尾空白，但必须整名相等。
// 不拿短名去包含长名，避免「超人」命中「电商-一板超人」。
bool ExactNameInList(const std::vector<std::wstring>& names, const std::wstring& target)
{
    const std::wstring t = Lower(Trim(target));
    if (t.empty())
        return false;
    return std::ranges::any_of(names, [&](const std::wstring& n) {
        const std::wstring k = Lower(Trim(n));
        return !k.empty() && k == t;
    });
}

} // namespace

bool ChatNameMuted(const std::vector<std::wstring>& names, const std::wstring& chat)
{
    // 关键词语义：会话名里包含该词就算命中（手填的关键词和整名都适用）。
    const std::wstring target = Lower(Trim(chat));
    if (target.empty())
        return false;
    return std::ranges::any_of(names, [&](const std::wstring& n) {
        const std::wstring key = Lower(Trim(n));
        return !key.empty() && target.find(key) != std::wstring::npos;
    });
}

// 群消息摘要形如「勿念: 测试2」（半角冒号 + 空格）或「勿念：测试2」（全角）。
// 只在像名字时认：不含 '['、长度 1..32，否则宁可返回空（单聊摘要里也可能有冒号）。
std::wstring SenderOf(const std::wstring& summary)
{
    if (summary.empty())
        return {};
    const size_t half = summary.find(L": ");
    size_t colon = half;
    if (colon == std::wstring::npos || summary.find(L'\uff1a') < colon)
        colon = summary.find(L'\uff1a');
    if (colon == std::wstring::npos || colon == 0)
        return {};
    const std::wstring name = Trim(summary.substr(0, colon));
    if (name.empty() || name.size() > 32 || name.find(L'[') != std::wstring::npos)
        return {};
    return name;
}

bool SummaryLooksAtMe(const std::wstring& summary, const std::vector<std::wstring>& myNames)
{
    if (summary.empty())
        return false;
    // 微信各版本写法不一：[有人@我] / 有人@我 / [@我] / @我 / @所有人
    static const wchar_t* kMarks[] = {L"[有人@我]", L"有人@我", L"[@我]", L"@我", L"@所有人"};
    for (const wchar_t* mark : kMarks) {
        if (summary.find(mark) != std::wstring::npos)
            return true;
    }
    // 「@阿阿阿默」这种按昵称 @ 的写法：只认配置里填过的名字，避免任何人 @ 谁都弹。
    for (const std::wstring& name : myNames) {
        const std::wstring key = Trim(name);
        if (key.empty())
            continue;
        if (summary.find(L"@" + key) != std::wstring::npos)
            return true;
    }
    return false;
}

bool SummaryLooksRedPacket(const std::wstring& summary)
{
    if (summary.empty())
        return false;
    // 微信红包在会话摘要里的写法：「[微信红包]」/「[红包]」，后面可能跟祝福语。
    static const wchar_t* kMarks[] = {L"[微信红包]", L"[红包]", L"[QQ红包]"};
    for (const wchar_t* mark : kMarks)
        if (summary.find(mark) != std::wstring::npos)
            return true;
    return false;
}

NotifyGate DecideNotifyGate(const std::wstring& chat, const std::wstring& summary, const std::vector<std::wstring>& watch,
                            const std::vector<std::wstring>& mute, bool atMeEnabled, const std::vector<std::wstring>& myNames,
                            bool watchOnly, bool quiet, bool redPacketEnabled, const std::vector<std::wstring>& contentKw,
                            bool muteKwNotify)
{
    // 超关注用精确匹配：会话名或群消息里的发送者名，必须和名单里的整名一致。
    // 不再比对整条摘要，也不再用短名包含长名。
    const bool watched = !watch.empty() && (ExactNameInList(watch, chat) || ExactNameInList(watch, SenderOf(summary)));
    // 红包特别提醒：确认是红包摘要才放行，普通文本不会误命中。
    const bool redPacket = redPacketEnabled && SummaryLooksRedPacket(summary);
    // 内容关键词（「免打扰会话也提醒」）：消息摘要（发送者 + 正文）包含任一关键词就放行。
    const bool contentHit = !contentKw.empty() && ChatNameMuted(contentKw, summary);

    // 不显示名单：绝对屏蔽 —— 超关注 / 内容关键词 / 红包 / @我 都破不了。
    // 唯一破例：开了「触发关键词时提醒」且内容关键词命中。
    if (ChatNameMuted(mute, chat) && !(muteKwNotify && contentHit))
        return NotifyGate::SkipMuted;

    // 白名单模式：只有关注命中才放行，@我 和红包也一样拦掉。
    if (watchOnly)
        return (watched || contentHit) ? NotifyGate::Notify : NotifyGate::SkipWatchOnly;

    // 微信自带的消息免打扰：默认一律拦；命中「超关注」名单 / 内容关键词可破静音，打开红包特别提醒且摘要是红包，
    // 或开了「@我时会提醒」且摘要命中 @我 时放行。
    if (quiet) {
        if (watched || redPacket || contentHit)
            return NotifyGate::Notify;
        if (atMeEnabled && SummaryLooksAtMe(summary, myNames))
            return NotifyGate::Notify;
        return NotifyGate::SkipQuiet;
    }
    // 有人@我：白名单、黑名单都破例（总开关 notify_at_me 关掉就没这条）。
    if (atMeEnabled && SummaryLooksAtMe(summary, myNames))
        return NotifyGate::Notify;
    return NotifyGate::Notify;
}

std::vector<std::wstring> SplitChatNames(const std::wstring& text)
{
    std::vector<std::wstring> out;
    size_t from = 0;
    for (;;) {
        const size_t bar = text.find(L'|', from);
        const std::wstring part = Trim(text.substr(from, bar == std::wstring::npos ? std::wstring::npos : bar - from));
        // 只按“完全相同”去重：短关键词和包含它的整名都要留着。
        const bool dup = std::ranges::any_of(out, [&](const std::wstring& e) { return _wcsicmp(e.c_str(), part.c_str()) == 0; });
        if (!part.empty() && !dup)
            out.push_back(part);
        if (bar == std::wstring::npos)
            break;
        from = bar + 1;
    }
    return out;
}

std::wstring JoinChatNames(const std::vector<std::wstring>& names)
{
    std::wstring out;
    for (const std::wstring& name : names) {
        const std::wstring t = Trim(name);
        if (t.empty())
            continue;
        if (!out.empty())
            out += L'|';
        out += t;
    }
    return out;
}

} // namespace wcn
