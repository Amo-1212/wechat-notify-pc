#include "stats.h"

#include <windows.h>

#include "log.h"

#include <algorithm>
#include <cwchar>
#include <string>

namespace wcn {
namespace {

std::wstring FromUtf8(const std::string& s)
{
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring out(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), out.data(), n);
    return out;
}

std::string ToUtf8(const std::wstring& s)
{
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0, nullptr, nullptr);
    std::string out(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring ReadAll(const std::wstring& path)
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

bool WriteAll(const std::wstring& path, const std::wstring& text)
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

std::wstring ReadValue(const std::wstring& text, const wchar_t* key)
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
    const size_t end = text.find_first_of(L"\r\n", start);
    return text.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
}

} // namespace

std::wstring StatsPath() { return AppDataDir() + L"\\stats.ini"; }
std::wstring HistoryPath() { return AppDataDir() + L"\\history.ini"; }

std::wstring TodayString()
{
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[32];
    swprintf_s(buf, L"%04d-%02d-%02d", st.wYear, st.wMonth, st.wDay);
    return buf;
}

StatsData LoadStats()
{
    StatsData s;
    const std::wstring text = ReadAll(StatsPath());
    s.attempts = _wcstoui64(ReadValue(text, L"attempts").c_str(), nullptr, 10);
    s.delivered = _wcstoui64(ReadValue(text, L"delivered").c_str(), nullptr, 10);
    s.total = _wcstoui64(ReadValue(text, L"total").c_str(), nullptr, 10);
    s.day = ReadValue(text, L"day");
    if (s.day == TodayString()) {
        s.today = _wcstoui64(ReadValue(text, L"today").c_str(), nullptr, 10);
        s.todayAttempts = _wcstoui64(ReadValue(text, L"todayAttempts").c_str(), nullptr, 10);
        // 兼容没有 todayAttempts 字段的旧版 stats.ini：至少不小于今日成功数
        if (s.todayAttempts < s.today)
            s.todayAttempts = s.today;
    }
    // 「总消息」应覆盖所有收到的消息，不可能少于成功投递数；旧版本只记了成功数，这里兜底抬齐。
    if (s.attempts < s.delivered)
        s.attempts = s.delivered;
    s.success = s.attempts ? int(s.delivered * 100 / s.attempts) : 100;
    s.success = std::clamp(s.success, 0, 100);
    return s;
}

void SaveStats(const StatsData& s)
{
    const std::wstring text = L"day=" + TodayString() + L"\r\n"
                              L"total=" + std::to_wstring(s.total) + L"\r\n"
                              L"today=" + std::to_wstring(s.today) + L"\r\n"
                              L"todayAttempts=" + std::to_wstring(s.todayAttempts) + L"\r\n"
                              L"attempts=" + std::to_wstring(s.attempts) + L"\r\n"
                              L"delivered=" + std::to_wstring(s.delivered) + L"\r\n";
    if (!WriteAll(StatsPath(), text))
        Log(L"stats: 写入失败 %s", StatsPath().c_str());
}

// 把增量累加进今天的历史条目（内部用；读写一次 history.ini）。
static void BumpTodayHistory(bool received, unsigned long long n)
{
    if (!n)
        return;
    DailyHistory h = LoadDailyHistory();
    DayCount& d = h[TodayString()];
    if (received)
        d.received += n;
    else
        d.delivered += n;
    SaveDailyHistory(h);
}

void SyncReceived(StatsData& s, unsigned long long n)
{
    const std::wstring today = TodayString();
    bool changed = false;
    if (s.day != today) {
        s.day = today;
        s.today = 0;
        s.todayAttempts = 0;
        changed = true;
    }
    if (n) {
        s.attempts += n;
        s.todayAttempts += n;
        changed = true;
    }
    if (changed)
        SaveStats(s);
    BumpTodayHistory(true, n); // 收到消息 -> 历史的「收到数」
}

void RecordDelivery(StatsData& s, bool ok)
{
    // 「收到」已在读取线程计入 attempts；这里只记成功投递，不重复累加 attempts。
    const std::wstring today = TodayString();
    if (s.day != today) {
        s.day = today;
        s.today = 0;
        s.todayAttempts = 0;
    }
    if (ok) {
        ++s.delivered;
        ++s.total;
        ++s.today;
    }
    s.success = s.attempts ? int(s.delivered * 100 / s.attempts) : 100;
    s.success = std::clamp(s.success, 0, 100);
    SaveStats(s);
    if (ok)
        BumpTodayHistory(false, 1); // 成功弹出 -> 历史的「处理数」
}

DailyHistory LoadDailyHistory()
{
    DailyHistory out;
    const std::wstring text = ReadAll(HistoryPath());
    size_t pos = 0;
    while (pos <= text.size()) {
        const size_t nl = text.find(L'\n', pos);
        std::wstring line = text.substr(pos, nl == std::wstring::npos ? std::wstring::npos : nl - pos);
        if (!line.empty() && line.back() == L'\r')
            line.pop_back();
        const size_t eq = line.find(L'=');
        if (eq != std::wstring::npos && line.size() >= 10) {
            const std::wstring day = line.substr(0, eq);
            const std::wstring val = line.substr(eq + 1);
            const size_t comma = val.find(L',');
            if (comma != std::wstring::npos) {
                DayCount d;
                d.received = _wcstoui64(val.substr(0, comma).c_str(), nullptr, 10);
                d.delivered = _wcstoui64(val.substr(comma + 1).c_str(), nullptr, 10);
                out[day] = d;
            }
        }
        if (nl == std::wstring::npos)
            break;
        pos = nl + 1;
    }
    return out;
}

void SaveDailyHistory(const DailyHistory& h)
{
    // 只保留最近 120 天：从 map 尾部倒着取。
    const size_t keep = 120;
    std::wstring text;
    size_t n = 0;
    for (auto it = h.rbegin(); it != h.rend() && n < keep; ++it, ++n) {
        text += it->first;
        text += L"=" + std::to_wstring(it->second.received) + L"," + std::to_wstring(it->second.delivered) + L"\r\n";
    }
    // 上面是倒序，翻转回按日期升序写入（可读性 + 追加友好）
    std::vector<std::wstring> lines;
    {
        size_t p = 0;
        while (p <= text.size()) {
            const size_t nl = text.find(L'\n', p);
            if (nl == std::wstring::npos)
                break;
            lines.push_back(text.substr(p, nl + 1 - p));
            p = nl + 1;
        }
    }
    std::wstring ordered;
    for (auto it = lines.rbegin(); it != lines.rend(); ++it)
        ordered += *it;
    if (!WriteAll(HistoryPath(), ordered))
        Log(L"history: 写入失败 %s", HistoryPath().c_str());
}

std::wstring DateAdd(const std::wstring& day, int delta)
{
    const int y = _wtoi(day.substr(0, 4).c_str()), m = _wtoi(day.substr(5, 2).c_str()),
              d = _wtoi(day.substr(8, 2).c_str());
    SYSTEMTIME st{};
    st.wYear = WORD(y); st.wMonth = WORD(m); st.wDay = WORD(d);
    FILETIME ft{};
    SystemTimeToFileTime(&st, &ft);
    ULARGE_INTEGER u{};
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    u.QuadPart = u.QuadPart + LONG64(delta) * 864000000000ULL; // 1 天 = 864000000000 * 100ns
    FILETIME ft2{};
    ft2.dwLowDateTime = u.LowPart;
    ft2.dwHighDateTime = u.HighPart;
    SYSTEMTIME day2{};
    FileTimeToSystemTime(&ft2, &day2);
    wchar_t key[32];
    swprintf_s(key, L"%04d-%02d-%02d", day2.wYear, day2.wMonth, day2.wDay);
    return key;
}

std::wstring WeekStart(const std::wstring& day)
{
    const int y = _wtoi(day.substr(0, 4).c_str()), m = _wtoi(day.substr(5, 2).c_str()),
              d = _wtoi(day.substr(8, 2).c_str());
    SYSTEMTIME st{};
    st.wYear = WORD(y); st.wMonth = WORD(m); st.wDay = WORD(d);
    FILETIME ft{};
    SystemTimeToFileTime(&st, &ft);
    SYSTEMTIME day2{};
    FileTimeToSystemTime(&ft, &day2);
    const int dow = day2.wDayOfWeek;                  // 0=周日
    const int backToMon = (dow == 0) ? 6 : (dow - 1); // 归一到本周一
    return DateAdd(day, -backToMon);
}

std::wstring MonthStart(const std::wstring& day) { return day.substr(0, 8) + L"01"; }

std::wstring MonthEnd(const std::wstring& day)
{
    const std::wstring firstNext = DateAdd(MonthStart(day), 32); // 必进下月
    return DateAdd(MonthStart(firstNext), -1);
}

std::vector<DailyPoint> RangePoints(const std::wstring& fromDay, const std::wstring& toDay)
{
    std::vector<DailyPoint> out;
    if (fromDay > toDay)
        return out;
    const DailyHistory h = LoadDailyHistory();
    std::wstring cur = fromDay;
    // 历史只保留 120 天，区间上限 370 天足够；防止异常日期死循环
    for (int guard = 0; guard < 370 && cur <= toDay; ++guard) {
        DailyPoint p;
        p.day = cur;
        wchar_t lab[32];
        swprintf_s(lab, L"%02d/%02d", _wtoi(cur.substr(5, 2).c_str()), _wtoi(cur.substr(8, 2).c_str()));
        p.label = lab;
        auto it = h.find(cur);
        if (it != h.end()) {
            p.received = it->second.received;
            p.delivered = it->second.delivered;
        }
        out.push_back(p);
        cur = DateAdd(cur, 1);
    }
    return out;
}

std::vector<DailyPoint> RecentDays(int days, int kind)
{
    const std::wstring today = TodayString();
    std::vector<DailyPoint> out = RangePoints(DateAdd(today, -(days - 1)), today);
    if (kind == 1)
        for (auto& p : out) p.value = p.delivered;
    else
        for (auto& p : out) p.value = p.received;
    return out;
}

} // namespace wcn
