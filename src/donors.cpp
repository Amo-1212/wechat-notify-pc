// 在线打赏榜数据源：jsDelivr 优先、raw.githubusercontent.com 兜底，绝不内嵌写 token。
// 名单只含昵称与自愿提供的头像文件名，缓存到 %APPDATA%\WeChatNotify\donors；失败用内嵌默认榜。
#include "donors.h"
#include "log.h"
#include "update.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace wcn::donors {
namespace {

constexpr wchar_t kCdnHost[] = L"cdn.jsdelivr.net";
constexpr wchar_t kCdnJson[] = L"/gh/Amo-1212/wechat-notify-pc@main/donors.json";
constexpr wchar_t kRawHost[] = L"raw.githubusercontent.com";
constexpr wchar_t kApiHost[] = L"api.github.com";
constexpr wchar_t kApiJson[] = L"/repos/Amo-1212/wechat-notify-pc/contents/donors.json";
constexpr wchar_t kCdnAvatar[] = L"/gh/Amo-1212/wechat-notify-pc@main/assets/donors/";
constexpr wchar_t kRawAvatar[] = L"/Amo-1212/wechat-notify-pc/main/assets/donors/";
constexpr wchar_t kAgent[] = L"WeChatNotify-Donors";
constexpr UINT kRefreshDoneMsg = WM_APP + 77;
constexpr std::time_t kCacheTtl = 3600; // 1 小时
constexpr size_t kMaxAvatarBytes = 2 * 1024 * 1024;

std::mutex g_mu;
Snapshot g_snap;
std::time_t g_lastFetch = 0;
std::atomic<bool> g_busy{false};

std::wstring Utf8ToWide(const std::string& s)
{
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring out(size_t(n), L'\0');
    if (n > 0)
        MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), out.data(), n);
    return out;
}

std::string WideToUtf8(const std::wstring& s)
{
    if (s.empty())
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0, nullptr, nullptr);
    std::string out(size_t(n), '\0');
    if (n > 0)
        WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring CacheDir()
{
    const std::wstring dir = AppDataDir() + L"\\donors";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

std::wstring CacheJsonPath()
{
    return CacheDir() + L"\\donors_cache.json";
}

bool WriteAll(const std::wstring& path, const std::string& data)
{
    const std::wstring tmp = path + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return false;
    DWORD done = 0;
    const BOOL ok = WriteFile(f, data.data(), DWORD(data.size()), &done, nullptr) && done == data.size();
    CloseHandle(f);
    if (!ok) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}

Snapshot DefaultSnapshot()
{
    Snapshot s;
    s.revision = L"builtin";
    s.seats.resize(9);
    s.seats[0].name = L"小鱼";
    return s;
}

std::wstring JsonStringField(const std::wstring& json, size_t from, const wchar_t* key, size_t& valueEnd)
{
    const std::wstring needle = std::wstring(L"\"") + key + L"\"";
    const size_t at = json.find(needle, from);
    valueEnd = from;
    if (at == std::wstring::npos)
        return {};
    const size_t colon = json.find(L':', at + needle.size());
    if (colon == std::wstring::npos)
        return {};
    const size_t q1 = json.find(L'"', colon + 1);
    if (q1 == std::wstring::npos)
        return {};
    std::wstring v;
    for (size_t i = q1 + 1; i < json.size(); ++i) {
        if (json[i] == L'\\' && i + 1 < json.size()) {
            const wchar_t esc = json[++i];
            // API 的 content 字段是带 \n 折行的 base64，跳过空白转义词
            if (esc != L'n' && esc != L'r' && esc != L't')
                v.push_back(esc);
            continue;
        }
        if (json[i] == L'"') {
            valueEnd = i + 1;
            return v;
        }
        v.push_back(json[i]);
    }
    return {};
}

std::string Base64Decode(const std::wstring& in)
{
    static const char* tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    int val = 0, bits = 0;
    for (const wchar_t c : in) {
        if (c == L'=' || c == L'\r' || c == L'\n' || c == L' ')
            continue;
        const char* p = std::strchr(tbl, int(c));
        if (!p)
            return {};
        val = (val << 6) | int(p - tbl);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(char((val >> bits) & 0xFF));
        }
    }
    return out;
}

bool IsSafeFileName(const std::wstring& s)
{
    if (s.empty() || s.size() > 100)
        return false;
    for (const wchar_t c : s) {
        const bool ok = (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') ||
                        (c >= L'0' && c <= L'9') || c == L'.' || c == L'_' || c == L'-';
        if (!ok)
            return false;
    }
    return s != L"." && s != L"..";
}

bool ParseSnapshot(const std::wstring& json, Snapshot& out)
{
    size_t dummy = 0;
    const std::wstring version = JsonStringField(json, 0, L"version", dummy);
    const std::wstring updated = JsonStringField(json, 0, L"updated", dummy);
    const size_t arr = json.find(L"\"seats\"");
    if (arr == std::wstring::npos)
        return false;
    const size_t lb = json.find(L'[', arr + 7);
    if (lb == std::wstring::npos)
        return false;
    Snapshot s = DefaultSnapshot();
    s.revision = version.empty() ? updated : (updated.empty() ? version : version + L"/" + updated);
    size_t pos = lb + 1;
    int idx = 0;
    while (idx < 9) {
        const size_t ob = json.find(L'{', pos);
        const size_t cb = json.find(L'}', ob == std::wstring::npos ? pos : ob);
        if (ob == std::wstring::npos || cb == std::wstring::npos)
            break;
        const std::wstring obj = json.substr(ob + 1, cb - ob - 1);
        size_t end1 = 0, end2 = 0, end3 = 0;
        const std::wstring name = JsonStringField(obj, 0, L"name", end1);
        const std::wstring avatar = JsonStringField(obj, 0, L"avatar", end2);
        const std::wstring b64 = JsonStringField(obj, 0, L"avatar_b64", end3);
        s.seats[idx].name = name;
        s.seats[idx].avatar = IsSafeFileName(avatar) ? avatar : std::wstring{};
        s.seats[idx].avatarB64 = b64;
        ++idx;
        pos = cb + 1;
    }
    if (idx == 0)
        return false;
    out = std::move(s);
    return true;
}

bool FetchJson(std::string& body)
{
    // 按小时换 query 绕过 jsDelivr 缓存，保证名单 push 后一小时内生效
    const std::wstring path = std::wstring(kCdnJson) + L"?h=" +
                              std::to_wstring(std::time(nullptr) / 3600);
    HttpResult h = HttpGet(kCdnHost, path.c_str(), kAgent, 5000, 12000);
    if (h.ok) {
        body = std::move(h.body);
        return true;
    }
    Log(L"donors: jsDelivr 拉取失败（%s），尝试 GitHub API", h.error.c_str());
    h = HttpGet(kApiHost, kApiJson, kAgent, 5000, 12000);
    if (!h.ok) {
        Log(L"donors: 在线榜单拉取失败：%s", h.error.c_str());
        return false;
    }
    size_t end = 0;
    const std::wstring b64 = JsonStringField(Utf8ToWide(h.body), 0, L"content", end);
    body = Base64Decode(b64);
    if (body.empty()) {
        Log(L"donors: GitHub API 响应里没有 content");
        return false;
    }
    return true;
}

bool DownloadAvatar(const std::wstring& file)
{
    if (!IsSafeFileName(file))
        return false;
    const std::wstring dest = CacheDir() + L"\\" + file;
    if (std::filesystem::exists(dest))
        return true;
    const std::wstring path = std::wstring(kCdnAvatar) + file;
    HttpResult h = HttpGet(kCdnHost, path.c_str(), kAgent, 5000, 12000);
    if (!h.ok || h.body.size() < 100 || h.body.size() > kMaxAvatarBytes ||
        h.body.compare(0, 4, "\x89PNG", 4) != 0) {
        const std::wstring rawPath = std::wstring(kRawAvatar) + file;
        h = HttpGet(kRawHost, rawPath.c_str(), kAgent, 5000, 12000);
    }
    if (!h.ok || h.body.size() < 100 || h.body.size() > kMaxAvatarBytes ||
        h.body.compare(0, 4, "\x89PNG", 4) != 0)
        return false;
    return WriteAll(dest, h.body);
}

void RefreshWorker(HWND notifyHwnd)
{
    struct BusyGuard {
        ~BusyGuard() { g_busy = false; }
    } guard;

    std::string body;
    if (!FetchJson(body))
        return;
    Snapshot snap;
    if (!ParseSnapshot(Utf8ToWide(body), snap)) {
        Log(L"donors: 榜单 JSON 解析失败，沿用当前数据");
        return;
    }
    // 内嵌头像直接落盘（一次请求拿全名单+头像，避免 CDN 对图片单独请求超时）
    for (size_t i = 0; i < snap.seats.size(); ++i) {
        auto& seat = snap.seats[i];
        if (seat.avatarB64.empty())
            continue;
        const std::string png = Base64Decode(seat.avatarB64);
        if (png.size() >= 100 && png.size() <= kMaxAvatarBytes && png.compare(0, 4, "\x89PNG", 4) == 0) {
            const std::wstring file = seat.avatar.empty()
                ? (L"seat_" + std::to_wstring(i + 1) + L".png") : seat.avatar;
            if (WriteAll(CacheDir() + L"\\" + file, png))
                seat.avatar = file;
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_snap = snap;
        g_lastFetch = std::time(nullptr);
    }
    WriteAll(CacheJsonPath(), body);
    Log(L"donors: 在线榜单已更新（%s，%zu 位）", snap.revision.c_str(), snap.seats.size());
    for (const auto& seat : snap.seats)
        if (!seat.avatar.empty())
            DownloadAvatar(seat.avatar);
    if (notifyHwnd)
        PostMessageW(notifyHwnd, kRefreshDoneMsg, 0, 0);
}

} // namespace

Snapshot Get()
{
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_snap.seats.size() == 9)
        return g_snap;
    // 首次调用：尝试载入上次缓存，失败则用内嵌默认榜
    std::wstring cached;
    HANDLE f = CreateFileW(CacheJsonPath().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        std::string raw;
        char buf[4096];
        DWORD read = 0;
        while (ReadFile(f, buf, sizeof(buf), &read, nullptr) && read > 0)
            raw.append(buf, read);
        CloseHandle(f);
        cached = Utf8ToWide(raw);
        if (ParseSnapshot(cached, g_snap))
            return g_snap;
    }
    g_snap = DefaultSnapshot();
    return g_snap;
}

std::wstring AvatarPath(const std::wstring& file)
{
    if (!IsSafeFileName(file))
        return {};
    const std::wstring path = CacheDir() + L"\\" + file;
    return std::filesystem::exists(path) ? path : std::wstring{};
}

void RequestRefresh(HWND notifyHwnd, bool force)
{
    const std::time_t now = std::time(nullptr);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!force && g_lastFetch != 0 && now - g_lastFetch < kCacheTtl && g_snap.revision != L"builtin")
            return;
    }
    if (g_busy.exchange(true))
        return;
    std::thread([notifyHwnd] { RefreshWorker(notifyHwnd); }).detach();
}

} // namespace wcn::donors
