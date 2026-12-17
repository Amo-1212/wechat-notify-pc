#include "update.h"
#include "log.h"

#include <windows.h>
#include <winhttp.h>
#include <wincrypt.h>
#include <shlobj.h>

#include <algorithm>
#include <cstdio>
#include <vector>

namespace wcn {
namespace {

constexpr wchar_t kRepoApi[] = L"/repos/Amo-1212/wechat-notify-pc/releases/latest";
constexpr wchar_t kHost[] = L"api.github.com";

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

// 简易 JSON 取字符串字段：找 "key": "value"，不做完整转义解析（GitHub 这些字段没有转义引号）。
std::wstring JsonString(const std::wstring& json, const std::wstring& key)
{
    const std::wstring needle = L"\"" + key + L"\"";
    const size_t at = json.find(needle);
    if (at == std::wstring::npos)
        return {};
    const size_t colon = json.find(L':', at + needle.size());
    if (colon == std::wstring::npos)
        return {};
    const size_t q1 = json.find(L'"', colon + 1);
    if (q1 == std::wstring::npos)
        return {};
    const size_t q2 = json.find(L'"', q1 + 1);
    if (q2 == std::wstring::npos)
        return {};
    return json.substr(q1 + 1, q2 - q1 - 1);
}

// 找下一个 "name" 字段的值。GitHub 按 Accept / 网络条件可能返回紧凑 JSON（无空格）
// 或缩进 JSON（有空格），不能硬编码 "\": \""，只认结构：引号名 → 冒号 → 引号值。
bool NextNameField(const std::wstring& json, size_t from, size_t& fieldAt, size_t& valueStart, size_t& valueEnd)
{
    const std::wstring field = L"\"name\"";
    const size_t at = json.find(field, from);
    if (at == std::wstring::npos)
        return false;
    const size_t colon = json.find(L':', at + field.size());
    if (colon == std::wstring::npos)
        return false;
    const size_t q1 = json.find(L'"', colon + 1);
    if (q1 == std::wstring::npos)
        return false;
    const size_t q2 = json.find(L'"', q1 + 1);
    if (q2 == std::wstring::npos)
        return false;
    fieldAt = at;
    valueStart = q1 + 1;
    valueEnd = q2;
    return true;
}

// 在 assets 数组里找更新包：优先固定名 WeChatNotify.exe，找不到再兼容旧版 WeChatNotify-*.exe。
void FindExeAsset(const std::wstring& json, std::wstring& url, std::wstring& digest)
{
    size_t from = 0, at = 0, vs = 0, ve = 0;
    std::wstring fallbackUrl, fallbackDigest;
    while (NextNameField(json, from, at, vs, ve)) {
        const std::wstring name = json.substr(vs, ve - vs);
        from = ve + 1;
        if (name.size() < 4 || name.compare(name.size() - 4, 4, L".exe") != 0)
            continue;
        const bool fixed = name == L"WeChatNotify.exe";
        const bool legacy = name.size() > 17 && name.rfind(L"WeChatNotify-", 0) == 0;
        if (!fixed && !legacy)
            continue;
        // 从这个 asset 的 name 往后截取一段，取同段里的 url / digest（避免撞到别的 asset）
        size_t nextAt = 0, dummy1 = 0, dummy2 = 0;
        const size_t segEnd = NextNameField(json, from, nextAt, dummy1, dummy2) ? nextAt : std::wstring::npos;
        const std::wstring seg = json.substr(at, segEnd == std::wstring::npos ? std::wstring::npos : segEnd - at);
        const std::wstring u = JsonString(seg, L"browser_download_url");
        if (u.empty())
            continue;
        const std::wstring d = JsonString(seg, L"digest"); // "sha256:xxxx" 或空
        if (fixed) {
            url = u;
            digest = d;
            return;
        }
        if (fallbackUrl.empty()) {
            fallbackUrl = u;
            fallbackDigest = d;
        }
    }
    url = fallbackUrl;
    digest = fallbackDigest;
}

struct HttpResult {
    bool ok = false;
    std::string body;
    std::wstring error;
};

// 通用 GET：host + path（HTTPS），带超时与 User-Agent。onProgress 可选，按接收字节回调。
HttpResult HttpGet(const wchar_t* host, const wchar_t* path, const wchar_t* agent, DWORD connectMs = 6000,
                   DWORD readMs = 20000, ProgressFn onProgress = nullptr)
{
    HttpResult r;
    HINTERNET session = WinHttpOpen(agent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        r.error = L"WinHttpOpen 失败 " + std::to_wstring(GetLastError());
        return r;
    }
    WinHttpSetTimeouts(session, connectMs, connectMs, readMs, readMs);
    HINTERNET conn = WinHttpConnect(session, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!conn) {
        r.error = L"连接 " + std::wstring(host) + L" 失败 " + std::to_wstring(GetLastError());
        WinHttpCloseHandle(session);
        return r;
    }
    HINTERNET req = WinHttpOpenRequest(conn, L"GET", path, nullptr, WINHTTP_NO_REFERER,
                                       WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!req) {
        r.error = L"创建请求失败 " + std::to_wstring(GetLastError());
        WinHttpCloseHandle(conn);
        WinHttpCloseHandle(session);
        return r;
    }
    // GitHub 要求 User-Agent；api 还要 Accept。
    const std::wstring headers = std::wstring(L"User-Agent: WeChatNotify-Updater\r\nAccept: application/vnd.github+json\r\n");
    WinHttpAddRequestHeaders(req, headers.c_str(), DWORD(headers.size()), WINHTTP_ADDREQ_FLAG_ADD);
    // release asset 会 302 到 objects.githubusercontent.com，默认策略不跟随。
    DWORD redirect = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &redirect, sizeof(redirect));

    BOOL sent = WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
    if (sent)
        sent = WinHttpReceiveResponse(req, nullptr);
    if (!sent) {
        r.error = L"请求失败 " + std::to_wstring(GetLastError());
    } else {
        DWORD status = 0, size = sizeof(status);
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_NO_HEADER_INDEX,
                            &status, &size, nullptr);
        if (status != 200) {
            r.error = L"HTTP 状态 " + std::to_wstring(status);
        } else {
            // 重定向后的最终响应里取 Content-Length，作为进度分母。
            unsigned long long total = 0;
            wchar_t lenBuf[32]{};
            DWORD lenSize = sizeof(lenBuf);
            if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_NO_HEADER_INDEX,
                                    lenBuf, &lenSize, nullptr))
                total = _wcstoui64(lenBuf, nullptr, 10);
            unsigned long long done = 0;
            if (onProgress)
                onProgress(0, total);
            std::string body;
            DWORD avail = 0;
            while (WinHttpQueryDataAvailable(req, &avail) && avail > 0) {
                std::vector<char> buf(avail + 1);
                DWORD read = 0;
                if (!WinHttpReadData(req, buf.data(), avail, &read) || read == 0)
                    break;
                body.append(buf.data(), read);
                done += read;
                if (onProgress)
                    onProgress(done, total);
            }
            r.body = std::move(body);
            r.ok = true;
        }
    }
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    WinHttpCloseHandle(session);
    return r;
}

// 从完整 URL 拆出 host / path（只处理 https）。
bool SplitUrl(const std::wstring& url, std::wstring& host, std::wstring& path)
{
    const std::wstring prefix = L"https://";
    if (url.rfind(prefix, 0) != 0)
        return false;
    const size_t slash = url.find(L'/', prefix.size());
    if (slash == std::wstring::npos)
        return false;
    host = url.substr(prefix.size(), slash - prefix.size());
    path = url.substr(slash);
    return true;
}

std::wstring Sha256Hex(const std::wstring& path)
{
    HCRYPTPROV prov = 0;
    if (!CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT))
        return {};
    HCRYPTHASH hash = 0;
    if (!CryptCreateHash(prov, CALG_SHA_256, 0, 0, &hash)) {
        CryptReleaseContext(prov, 0);
        return {};
    }
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    bool ok = file != INVALID_HANDLE_VALUE;
    if (ok) {
        BYTE buf[65536];
        DWORD read = 0;
        while (ReadFile(file, buf, sizeof(buf), &read, nullptr) && read > 0)
            CryptHashData(hash, buf, read, 0);
        CloseHandle(file);
    }
    BYTE digest[32]{};
    DWORD len = sizeof(digest);
    if (ok && CryptGetHashParam(hash, HP_HASHVAL, digest, &len, 0)) {
        wchar_t hex[65]{};
        for (DWORD i = 0; i < len; ++i)
            swprintf_s(hex + i * 2, 3, L"%02x", digest[i]);
        CryptDestroyHash(hash);
        CryptReleaseContext(prov, 0);
        return hex;
    }
    CryptDestroyHash(hash);
    CryptReleaseContext(prov, 0);
    return {};
}

} // namespace

std::wstring UpdateDir()
{
    PWSTR path = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &path)) || !path)
        return {};
    std::wstring dir(path);
    CoTaskMemFree(path);
    dir += L"\\WeChatNotify\\update";
    CreateDirectoryW((dir.substr(0, dir.rfind(L'\\'))).c_str(), nullptr);
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

std::wstring CurrentExePath()
{
    wchar_t buf[MAX_PATH]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return n ? std::wstring(buf, n) : std::wstring();
}

int CompareVersion(const std::wstring& a, const std::wstring& b)
{
    auto nums = [](const std::wstring& s) {
        std::vector<int> v;
        size_t i = 0;
        if (!s.empty() && (s[0] == L'v' || s[0] == L'V'))
            i = 1;
        while (i < s.size()) {
            while (i < s.size() && (s[i] < L'0' || s[i] > L'9'))
                ++i;
            if (i >= s.size())
                break;
            int n = 0;
            while (i < s.size() && s[i] >= L'0' && s[i] <= L'9') {
                n = n * 10 + (s[i] - L'0');
                ++i;
            }
            v.push_back(n);
        }
        return v;
    };
    const auto x = nums(a), y = nums(b);
    for (size_t i = 0; i < std::max(x.size(), y.size()); ++i) {
        const int l = i < x.size() ? x[i] : 0, r = i < y.size() ? y[i] : 0;
        if (l != r)
            return l > r ? 1 : -1;
    }
    return 0;
}

ReleaseInfo FetchLatestRelease()
{
    ReleaseInfo r;
    const HttpResult h = HttpGet(kHost, kRepoApi, L"WeChatNotify-Updater");
    if (!h.ok) {
        r.error = h.error;
        return r;
    }
    const std::wstring json = Utf8ToWide(h.body);
    r.version = JsonString(json, L"tag_name");
    if (r.version.empty()) {
        r.error = L"响应里没有 tag_name";
        return r;
    }
    FindExeAsset(json, r.url, r.digest);
    if (r.url.empty()) {
        r.error = L"release 里没有可用的更新包（WeChatNotify.exe）";
        return r;
    }
    if (!r.digest.empty() && r.digest.rfind(L"sha256:", 0) == 0)
        r.digest = r.digest.substr(7);
    r.ok = true;
    Log(L"update: 发现 %s %s", r.version.c_str(), r.url.c_str());
    return r;
}

bool DownloadAsset(const std::wstring& url, const std::wstring& dest, const std::wstring& digest,
                   std::wstring& error, ProgressFn onProgress)
{
    std::wstring host, path;
    if (!SplitUrl(url, host, path)) {
        error = L"下载链接不是 https URL";
        return false;
    }
    HttpResult h = HttpGet(host.c_str(), path.c_str(), L"WeChatNotify-Updater-Download", 6000, 120000, onProgress);
    if (!h.ok) {
        error = h.error;
        return false;
    }
    if (h.body.size() < 100000) {
        error = L"下载内容过小（" + std::to_wstring(h.body.size()) + L" 字节）";
        return false;
    }
    HANDLE file = CreateFileW(dest.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = L"写文件失败 " + std::to_wstring(GetLastError());
        return false;
    }
    const DWORD wrote = DWORD(h.body.size());
    BOOL ok = WriteFile(file, h.body.data(), wrote, nullptr, nullptr);
    CloseHandle(file);
    if (!ok) {
        error = L"写文件失败 " + std::to_wstring(GetLastError());
        return false;
    }
    if (!digest.empty()) {
        const std::wstring actual = Sha256Hex(dest);
        std::wstring expect = digest;
        std::transform(expect.begin(), expect.end(), expect.begin(), ::towlower);
        if (actual != expect) {
            error = L"SHA256 不匹配（下载可能被篡改）";
            DeleteFileW(dest.c_str());
            return false;
        }
    }
    Log(L"update: 下载完成 %s（%u 字节）", dest.c_str(), wrote);
    return true;
}

} // namespace wcn
