// GitHub Releases 检查更新：WinHTTP 拉取 latest，下载 asset 并校验 SHA256。
#pragma once

#include <windows.h>

#include <functional>
#include <string>

namespace wcn {

// 下载进度回调：(已下载字节, 总字节)。total=0 表示服务器未给 Content-Length。
using ProgressFn = std::function<void(unsigned long long done, unsigned long long total)>;

struct HttpResult {
    bool ok = false;
    std::string body;
    std::wstring error;
};

// 通用 HTTPS GET（跟随 302 重定向），供更新与在线打赏榜共用。
HttpResult HttpGet(const wchar_t* host, const wchar_t* path, const wchar_t* agent, DWORD connectMs = 6000,
                   DWORD readMs = 20000, ProgressFn onProgress = nullptr);

struct ReleaseInfo {
    bool ok = false;
    std::wstring version; // tag_name，例如 L"v2.4.2"
    std::wstring url;     // WeChatNotify.exe（兼容旧 WeChatNotify-*.exe）的 browser_download_url
    std::wstring digest;  // API 返回的 sha256:xxxx（纯 hex）
    std::wstring error;
};

// 后台线程调用：查 latest release，优先找 WeChatNotify.exe，兼容旧 WeChatNotify-*.exe。
ReleaseInfo FetchLatestRelease();

// 后台线程调用：下载 asset 到 dest，按 digest 校验 SHA256（digest 为空则跳过校验）。
bool DownloadAsset(const std::wstring& url, const std::wstring& dest, const std::wstring& digest,
                   std::wstring& error, ProgressFn onProgress = nullptr);

// 版本比较：a > b 返回正数，相等返回 0。"v2.4" 与 "2.4.1" 都能解析。
int CompareVersion(const std::wstring& a, const std::wstring& b);

// %LOCALAPPDATA%\WeChatNotify\update
std::wstring UpdateDir();

// 当前进程 exe 的完整路径
std::wstring CurrentExePath();

} // namespace wcn
