#include "log.h"

#include <windows.h>
#include <shlobj.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <format>
#include <mutex>

namespace wcn {

namespace {
std::atomic<bool> g_enabled{true};
std::mutex g_mu;
}

std::wstring AppDataDir()
{
    static std::wstring cached;
    static std::once_flag once;
    std::call_once(once, [] {
        PWSTR path = nullptr;
        std::wstring dir;
        // v1.9.1 起数据放 Roaming（用户配置类数据按 Windows 惯例，且比 Local 更不易被清理工具误扫）
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &path)) && path) {
            dir = path;
            CoTaskMemFree(path);
        }
        if (dir.empty())
            dir = L".";
        dir += L"\\WeChatNotify";
        CreateDirectoryW(dir.c_str(), nullptr);

        // 老版本数据在 %LOCALAPPDATA%\WeChatNotify：新位置还没有 config.ini 而旧位置有 →
        // 首次启动整体搬过来（同盘 MoveFile 秒完成），避免升级丢配置、头像全解绑。
        // 注意：这里不能调 Log()（会重入 call_once 死锁），迁移结果由后续日志间接体现。
        PWSTR oldPath = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &oldPath)) && oldPath) {
            const std::wstring oldDir = std::wstring(oldPath) + L"\\WeChatNotify";
            CoTaskMemFree(oldPath);
            const bool hasNew =
                GetFileAttributesW((dir + L"\\config.ini").c_str()) != INVALID_FILE_ATTRIBUTES;
            const bool hasOld =
                GetFileAttributesW((oldDir + L"\\config.ini").c_str()) != INVALID_FILE_ATTRIBUTES;
            if (!hasNew && hasOld) {
                static constexpr const wchar_t* items[] = {L"config.ini", L"avatars.txt", L"avatars",
                                                     L"pickdir.txt", L"diag.txt", L"log.txt"};
                for (const wchar_t* it : items)
                    MoveFileExW((oldDir + L"\\" + it).c_str(), (dir + L"\\" + it).c_str(),
                                MOVEFILE_WRITE_THROUGH);
            }
        }
        cached = dir;
    });
    return cached;
}

void SetLogEnabled(bool on) { g_enabled = on; }

void Log(const wchar_t* fmt, ...)
{
    if (!g_enabled)
        return;
    wchar_t body[1024]{};
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(body, _TRUNCATE, fmt, ap);
    va_end(ap);

    SYSTEMTIME st{};
    GetLocalTime(&st);
    const std::wstring line = std::format(L"[{:02}:{:02}:{:02}.{:03}] {}\r\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, body);
    std::lock_guard lock(g_mu);
    const std::wstring path = AppDataDir() + L"\\log.txt";
    // 超过 1 MB 直接重建，长期挂着也不会撑爆磁盘。
    static int writes = 0;
    if (++writes % 256 == 0) {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) && fad.nFileSizeHigh == 0 && fad.nFileSizeLow > (1u << 20))
            DeleteFileW(path.c_str());
    }
    HANDLE f = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return;
    DWORD written = 0;
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, line.c_str(), int(line.size()), nullptr, 0, nullptr, nullptr);
    std::string utf8(size_t(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, line.c_str(), int(line.size()), utf8.data(), bytes, nullptr, nullptr);
    WriteFile(f, utf8.data(), DWORD(utf8.size()), &written, nullptr);
    CloseHandle(f);
}

} // namespace wcn
