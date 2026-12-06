#include "toast.h"

#include "log.h"

#include <windows.h>

#include <winrt/Windows.Data.Xml.Dom.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.UI.Notifications.h>
#include <winrt/base.h>

#include <string>
#include <vector>

using namespace winrt;
using namespace Windows::UI::Notifications;
using namespace Windows::Data::Xml::Dom;

namespace wcn {

namespace {

constexpr wchar_t kAumid[] = L"WeChatNotify.App";
constexpr wchar_t kDisplayName[] = L"微信通知";
constexpr wchar_t kAumidKey[] = L"Software\\Classes\\AppUserModelId\\WeChatNotify.App";
constexpr wchar_t kProtoKey[] = L"Software\\Classes\\wechatnotify";

bool g_ready = false;
// toast 对象必须活到回调触发，否则点击事件立即失效。
std::vector<ToastNotification> g_keep;
std::wstring g_exePath;                // ToastInit 记下 exe，动态 AUMID 的 IconUri 用
std::vector<std::wstring> g_dynAumids; // 本次进程里已注册过的动态 AUMID，避免重复写注册表

std::wstring Escape(const std::wstring& s)
{
    std::wstring out;
    out.reserve(s.size() + 8);
    for (wchar_t c : s) {
        switch (c) {
        case L'&': out += L"&amp;"; break;
        case L'<': out += L"&lt;"; break;
        case L'>': out += L"&gt;"; break;
        case L'"': out += L"&quot;"; break;
        case L'\'': out += L"&apos;"; break;
        default: out += c;
        }
    }
    return out;
}

void SetReg(const wchar_t* sub, const wchar_t* name, const std::wstring& value)
{
    HKEY key{};
    if (RegCreateKeyExW(HKEY_CURRENT_USER, sub, 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS)
        return;
    RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()),
                   DWORD((value.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
}

ToastNotifier Notifier(const std::wstring& aumid)
{
    return ToastNotificationManager::CreateToastNotifier(aumid.empty() ? std::wstring(kAumid) : aumid);
}

// 顶部应用名跟随来源通知名：给每个来源动态注册一个 AUMID（HKCU，Windows 顶部显示 DisplayName）。
// 名字里只保留字母数字和 CJK，其余换 _，防止注册表键名出幺蛾子。
std::wstring AumidFor(const std::wstring& name)
{
    if (name.empty())
        return kAumid;
    std::wstring clean;
    for (wchar_t c : name) {
        if ((c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') || c == L'-' ||
            c == L'.' || c == L'_' || c > 0x2E7F) // >0x2E7F 覆盖 CJK
            clean += c;
        else
            clean += L'_';
    }
    if (clean.empty())
        return kAumid;
    std::wstring aumid = std::wstring(kAumid) + L".src." + clean;
    if (aumid.size() > 120)
        aumid = aumid.substr(0, 120);
    bool known = false;
    for (const auto& a : g_dynAumids)
        if (a == aumid) {
            known = true;
            break;
        }
    if (!known) {
        const std::wstring key = std::wstring(L"Software\\Classes\\AppUserModelId\\") + aumid;
        SetReg(key.c_str(), L"DisplayName", name);
        if (!g_exePath.empty())
            SetReg(key.c_str(), L"IconUri", g_exePath);
        SetReg(key.c_str(), L"IconBackgroundColor", L"FF07C160");
        g_dynAumids.push_back(aumid);
        Log(L"toast: 动态 AUMID %s → %s", aumid.c_str(), name.c_str());
    }
    return aumid;
}

} // namespace

bool ToastInit(const std::wstring& exePath)
{
    try {
        // UI 线程已是 STA；这里再初始化一次，模式冲突就忽略。
        try {
            init_apartment(apartment_type::single_threaded);
        } catch (...) {
        }
        SetReg(kAumidKey, L"DisplayName", kDisplayName);
        if (!exePath.empty())
            SetReg(kAumidKey, L"IconUri", exePath);
        SetReg(kAumidKey, L"IconBackgroundColor", L"FF07C160");
        g_exePath = exePath;
        g_ready = true;
        Log(L"toast: AUMID 就绪 %s", kAumid);
        return true;
    } catch (const hresult_error& e) {
        Log(L"toast: 初始化失败 0x%08X", unsigned(e.code().value));
        return false;
    }
}

bool ToastRegisterProtocol(const std::wstring& exePath)
{
    if (exePath.empty())
        return false;
    HKEY key{};
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kProtoKey, 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS)
        return false;
    const std::wstring desc = L"URL:WeChatNotify Protocol";
    RegSetValueExW(key, L"", 0, REG_SZ, reinterpret_cast<const BYTE*>(desc.c_str()),
                   DWORD((desc.size() + 1) * sizeof(wchar_t)));
    RegSetValueExW(key, L"URL Protocol", 0, REG_SZ, reinterpret_cast<const BYTE*>(L""), sizeof(wchar_t));
    RegCloseKey(key);
    const std::wstring cmd = L"\"" + exePath + L"\" --activate \"%1\"";
    SetReg(L"Software\\Classes\\wechatnotify\\shell\\open\\command", L"", cmd);
    Log(L"toast: 协议已注册");
    return true;
}

bool ToastShow(const std::wstring& chat, const std::wstring& summary, int seconds,
               const std::wstring& avatarPath, const std::wstring& appName)
{
    if (!g_ready && !ToastInit({}))
        return false;
    try {
        const wchar_t* duration = seconds > 5 ? L"long" : L"short";
        std::wstring xml = L"<toast activationType=\"protocol\" launch=\"wechatnotify:open\" duration=\"";
        xml += duration;
        xml += L"\">";
        xml += L"<visual><binding template=\"ToastGeneric\">";
        // 头像：文件存在才放（appLogoOverride 显示在标题左侧，圆形裁剪）。图片由系统进程加载，程序侧只拼 URI。
        std::wstring avatarUri;
        if (!avatarPath.empty() && GetFileAttributesW(avatarPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
            avatarUri = L"file:///";
            for (wchar_t c : avatarPath) {
                if (c == L'\\')
                    avatarUri += L'/';
                else if (c == L' ')
                    avatarUri += L"%20";
                else
                    avatarUri += c;
            }
            xml += L"<image placement=\"appLogoOverride\" hint-crop=\"circle\" src=\"" + Escape(avatarUri) + L"\"/>";
        }
        xml += L"<text>" + Escape(chat.empty() ? L"微信" : chat) + L"</text>";
        if (!summary.empty())
            xml += L"<text>" + Escape(summary) + L"</text>";
        // 底部灰色时间小字（系统渲染的 attribution 样式），横幅和通知中心都会显示。
        SYSTEMTIME st{};
        GetLocalTime(&st);
        wchar_t clock[8]{};
        swprintf_s(clock, L"%02u:%02u", st.wHour, st.wMinute);
        xml += L"<text placement=\"attribution\">" + Escape(clock) + L"</text>";
        xml += L"</binding></visual>";
        xml += L"<actions><action content=\"打开微信\" activationType=\"protocol\" arguments=\"wechatnotify:open\"/>";
        xml += L"</actions>";
        xml += L"</toast>";

        XmlDocument doc;
        doc.LoadXml(xml);
        ToastNotification toast(doc);
        // 同一会话复用同一个 Tag，新消息覆盖旧的那条。
        toast.Tag(chat.empty() ? L"wechat" : chat);
        toast.Group(L"wechatnotify");
        toast.Failed([](ToastNotification const&, ToastFailedEventArgs const& e) {
            Log(L"toast: 失败 0x%08X", unsigned(e.ErrorCode().value));
        });

        Notifier(AumidFor(appName)).Show(toast);
        g_keep.push_back(toast);
        if (g_keep.size() > 16)
            g_keep.erase(g_keep.begin());
        return true;
    } catch (const hresult_error& e) {
        Log(L"toast: 发送失败 0x%08X", unsigned(e.code().value));
        return false;
    } catch (...) {
        Log(L"toast: 发送异常");
        return false;
    }
}

void ToastClear()
{
    // 只释放本地引用；系统通知中心里的条目由用户自己清。
    g_keep.clear();
}

} // namespace wcn
