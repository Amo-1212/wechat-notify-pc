#include "uia_reader.h"

#include "log.h"
#include "resource.h"

#include <windows.h>
#include <wincodec.h>
#include <ole2.h>
#include <tlhelp32.h>
#include <uiautomation.h>
#include <winver.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <algorithm>
#include <atomic>
#include <cwchar>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace wcn {

// 窗口所属进程 id（头文件有声明：Flash 兜底按 pid 判定时 main.cpp 也要用）。
DWORD WindowPid(HWND h)
{
    if (!h)
        return 0;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    return pid;
}

namespace {

struct HeldRow {
    ComPtr<IUIAutomationElement> element;
    int failures = 0;
};

bool IsWeChatPid(const std::vector<std::pair<DWORD, std::wstring>>& procs, DWORD pid)
{
    return pid != 0 && std::ranges::any_of(procs, [pid](const auto& p) { return p.first == pid; });
}

bool HasPid(const std::vector<DWORD>& pids, DWORD pid) { return pid != 0 && std::ranges::find(pids, pid) != pids.end(); }

// 用户额外添加的微信进程名（多开把 Weixin.exe 复制改名成 Weixi1.exe / Weixi2.exe 等）。
// 配置面板改完调 SetExtraWeChatProcs，下轮扫描即生效。存的是不带 .exe 的名字。
std::mutex g_extraProcsMutex;
std::vector<std::wstring> g_extraProcs;

void SetExtraWeChatProcsImpl(std::vector<std::wstring> names)
{
    std::lock_guard lock(g_extraProcsMutex);
    g_extraProcs = std::move(names);
}

// 去掉末尾的 .exe（不区分大小写），把进程名归一成用来比较的主名。
std::wstring ProcBaseName(const wchar_t* exe)
{
    std::wstring s = exe ? exe : L"";
    constexpr wchar_t kSuffix[] = L".exe";
    if (s.size() >= 5 && _wcsicmp(s.c_str() + s.size() - 4, kSuffix) == 0)
        s.resize(s.size() - 4);
    return s;
}

// 来源列表里每条实例的「显示通知」勾选（来源页行内勾选框）：
// pid 精确匹配优先（同 exe 多开靠 pid 区分），pid 查不到再按进程名兜底——
// 同名多来源只要有一条勾了就通知（全不勾才拦）。查不到的一律通知。
std::mutex g_procNotifyMutex;
std::map<unsigned long, bool> g_srcNotifyPid;
std::map<std::wstring, bool> g_srcNotifyExe;

void SetSourceNotifyImpl(std::vector<std::tuple<unsigned long, std::wstring, bool>> notify)
{
    std::lock_guard lock(g_procNotifyMutex);
    g_srcNotifyPid.clear();
    g_srcNotifyExe.clear();
    for (auto& [pid, name, on] : notify) {
        if (pid)
            g_srcNotifyPid.emplace(pid, on);
        std::wstring base = ProcBaseName(name.c_str());
        if (base.empty())
            continue;
        auto it = g_srcNotifyExe.find(base);
        if (it == g_srcNotifyExe.end())
            g_srcNotifyExe.emplace(std::move(base), on);
        else
            it->second = it->second || on;
    }
}

// 该微信实例是否允许弹通知卡（来源页行内「显示通知」勾选框）。
bool ProcNotifyEnabled(const std::wstring& exePath, unsigned long pid)
{
    std::lock_guard lock(g_procNotifyMutex);
    if (pid) {
        const auto pit = g_srcNotifyPid.find(pid);
        if (pit != g_srcNotifyPid.end())
            return pit->second;
    }
    const auto it = g_srcNotifyExe.find(ProcBaseName(exePath.c_str()));
    return it == g_srcNotifyExe.end() || it->second; // 名单外 = 未登记/未同步，默认通知
}

// 默认的 Weixin / WeChat 永远算微信；再加用户配置的改名多开实例。
bool IsWeChatExeName(const wchar_t* exe)
{
    const std::wstring base = ProcBaseName(exe);
    if (_wcsicmp(base.c_str(), L"Weixin") == 0 || _wcsicmp(base.c_str(), L"WeChat") == 0)
        return true;
    std::lock_guard lock(g_extraProcsMutex);
    return std::ranges::any_of(g_extraProcs, [&](const std::wstring& n) {
        return _wcsicmp(n.c_str(), base.c_str()) == 0;
    });
}

void DiscoverWeChatProcesses(std::vector<std::pair<DWORD, std::wstring>>& procs)
{
    procs.clear();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return;
    PROCESSENTRY32W pe{sizeof(pe)};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (!IsWeChatExeName(pe.szExeFile))
            continue;
        std::wstring exe;
        HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
        if (p) {
            wchar_t buf[MAX_PATH * 2]{};
            DWORD n = DWORD(std::size(buf));
            if (QueryFullProcessImageNameW(p, 0, buf, &n))
                exe.assign(buf, n);
            CloseHandle(p);
        }
        procs.emplace_back(pe.th32ProcessID, exe);
    }
    CloseHandle(snap);
}

// 微信窗口是否在用户眼前（此时不出卡片，只在后台把状态对齐）。
bool IsWeChatInFront(const std::vector<std::pair<DWORD, std::wstring>>& procs)
{
    HWND fg = GetForegroundWindow();
    if (!fg)
        return false;
    if (IsWeChatPid(procs, WindowPid(fg)))
        return true;
    HWND owner = GetWindow(fg, GW_OWNER);
    if (owner && IsWeChatPid(procs, WindowPid(owner)))
        return true;
    HWND root = GetAncestor(fg, GA_ROOTOWNER);
    return root && root != fg && IsWeChatPid(procs, WindowPid(root));
}

bool ShouldReadWindow(HWND h, DWORD pid, bool* hung)
{
    if (WindowPid(h) != pid || GetWindow(h, GW_OWNER) != nullptr)
        return false;
    if ((GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0 || !IsWindowEnabled(h))
        return false;
    wchar_t cls[96]{};
    GetClassNameW(h, cls, int(std::size(cls)));
    if (!wcsstr(cls, L"QWindowIcon"))
        return false;
    if (IsHungAppWindow(h)) {
        if (hung)
            *hung = true;
        return false;
    }
    return true;
}

std::vector<HWND> WeChatWindows(DWORD pid, bool& anyHung)
{
    struct Ctx {
        DWORD pid;
        bool& anyHung;
        std::vector<HWND> out;
    } ctx{pid, anyHung, {}};
    EnumWindows(
        [](HWND h, LPARAM l) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(l);
            if (ShouldReadWindow(h, c->pid, &c->anyHung))
                c->out.push_back(h);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    return ctx.out;
}

// 给一个 Qt 窗口发 WM_GETOBJECT，激活它的无障碍 provider（Qt 默认要真收到这个消息才建树）。
// 连续发几次、每次之间留一点时间：微信 4.2 升级后第一次激活常常来不及建树，多发几轮才稳。
// 返回至少有一次 SendMessageTimeout 成功送达。
bool ActivateA11y(HWND h, int rounds = 3)
{
    if (!h || !IsWindow(h))
        return false;
    bool sent = false;
    for (int i = 0; i < rounds; ++i) {
        DWORD_PTR result = 0;
        const LRESULT ok = SendMessageTimeoutW(h, WM_GETOBJECT, 0, LPARAM(OBJID_CLIENT), SMTO_ABORTIFHUNG, 300,
                                               &result);
        if (ok)
            sent = true;
        if (i + 1 < rounds)
            Sleep(120); // 给 Qt 建树一点时间，别一口气连发
    }
    return sent;
}

// 0 行时打一行「树概况」：后代数、ListItem 数、窗口尺寸与状态。
// 排查「读不到会话」时就靠这一行区分两种情况：
//   树后代只有个位数      → 微信根本没建无障碍节点（窗口隐藏/最小化，或加载完把树丢了）
//   树很大但 ListItem=0  → 类名/结构变了
void LogTreeStats(IUIAutomation* uia, DWORD pid, HWND h)
{
    if (!uia || !h)
        return;
    ComPtr<IUIAutomationElement> root;
    if (FAILED(uia->ElementFromHandle(h, root.GetAddressOf())) || !root) {
        Log(L"uia: pid %lu 0 行概况 · 拿不到窗口元素", pid);
        return;
    }
    int descendants = -1, items = -1;
    ComPtr<IUIAutomationCondition> all;
    ComPtr<IUIAutomationElementArray> arr;
    if (SUCCEEDED(uia->CreateTrueCondition(all.GetAddressOf())) && all) {
        if (SUCCEEDED(root->FindAll(TreeScope_Descendants, all.Get(), arr.GetAddressOf())) && arr) {
            int n = 0;
            if (SUCCEEDED(arr->get_Length(&n)))
                descendants = n;
        }
    }
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_I4;
    v.lVal = UIA_ListItemControlTypeId;
    ComPtr<IUIAutomationCondition> byType;
    if (SUCCEEDED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, v, byType.GetAddressOf())) && byType) {
        arr.Reset();
        if (SUCCEEDED(root->FindAll(TreeScope_Descendants, byType.Get(), arr.GetAddressOf())) && arr) {
            int n = 0;
            if (SUCCEEDED(arr->get_Length(&n)))
                items = n;
        }
    }
    RECT r{};
    GetWindowRect(h, &r);
    wchar_t cls[128] = {};
    GetClassNameW(h, cls, 128);
    Log(L"uia: pid %lu 0 行概况 · 树后代 %d · ListItem %d · 窗口 %ldx%ld · 可见=%d · 最小化=%d · 类名=%s", pid,
        descendants, items, r.right - r.left, r.bottom - r.top, IsWindowVisible(h) ? 1 : 0, IsIconic(h) ? 1 : 0, cls);
}

// 微信主窗口最近一次被激活的时刻（GetTickCount64）。用来判断"刚才是用户自己在说话"：
// 在微信里发消息，会话行预览会变、未读数却不变，和"别人发到当前打开的会话"长得一样，
// 能区分的只有"微信刚刚在前台"这个事实。
std::atomic<ULONGLONG> g_lastWeChatFg{0};

// WinEvent 只负责唤醒读取线程。
class WinEventWake {
public:
    explicit WinEventWake(HANDLE wake) : wake_(wake)
    {
        g_active = this;
        show_ = SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_HIDE, nullptr, Changed, 0, 0,
                                WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        fg_ = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, Changed, 0, 0,
                              WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    }
    ~WinEventWake()
    {
        if (fg_)
            UnhookWinEvent(fg_);
        if (show_)
            UnhookWinEvent(show_);
        for (const auto& [pid, hook] : nameHooks_)
            if (hook)
                UnhookWinEvent(hook);
        g_active = nullptr;
    }

    void SetProcesses(const std::vector<std::pair<DWORD, std::wstring>>& procs)
    {
        std::vector<DWORD> next;
        for (const auto& entry : procs)
            if (entry.first && std::ranges::find(next, entry.first) == next.end())
                next.push_back(entry.first);
        pids_ = next;
        for (size_t i = nameHooks_.size(); i-- > 0;) {
            if (std::ranges::find(next, nameHooks_[i].first) == next.end()) {
                if (nameHooks_[i].second)
                    UnhookWinEvent(nameHooks_[i].second);
                nameHooks_.erase(nameHooks_.begin() + ptrdiff_t(i));
            }
        }
        for (DWORD pid : next) {
            if (std::ranges::any_of(nameHooks_, [pid](const auto& it) { return it.first == pid; }))
                continue;
            HWINEVENTHOOK hook = SetWinEventHook(EVENT_OBJECT_NAMECHANGE, EVENT_OBJECT_VALUECHANGE, nullptr, Changed, pid, 0,
                                                 WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
            if (hook)
                nameHooks_.emplace_back(pid, hook);
        }
    }

private:
    static void CALLBACK Changed(HWINEVENTHOOK, DWORD event, HWND window, LONG object, LONG child, DWORD, DWORD)
    {
        if (!g_active || !window)
            return;
        if (event == EVENT_SYSTEM_FOREGROUND) {
            const bool inTarget = HasPid(g_active->pids_, WindowPid(window));
            if (inTarget)
                g_lastWeChatFg.store(GetTickCount64());
            if (inTarget || std::exchange(g_active->fgInTarget_, false)) {
                g_active->fgInTarget_ = inTarget;
                SetEvent(g_active->wake_);
            }
            return;
        }
        const bool appearance = event == EVENT_OBJECT_SHOW || event == EVENT_OBJECT_HIDE;
        if (appearance && (object != OBJID_WINDOW || child != CHILDID_SELF || GetAncestor(window, GA_ROOT) != window))
            return;
        HWND root = GetAncestor(window, GA_ROOT);
        if (!root)
            return;
        const DWORD pid = WindowPid(root);
        if (!appearance && std::ranges::none_of(g_active->nameHooks_, [pid](const auto& it) { return it.first == pid; }))
            return;
        wchar_t name[96]{};
        GetClassNameW(root, name, int(std::size(name)));
        if (wcsstr(name, L"QWindowIcon"))
            SetEvent(g_active->wake_);
    }

    inline static thread_local WinEventWake* g_active = nullptr;
    HANDLE wake_;
    bool fgInTarget_ = false;
    std::vector<DWORD> pids_;
    std::vector<std::pair<DWORD, HWINEVENTHOOK>> nameHooks_;
    HWINEVENTHOOK show_ = nullptr;
    HWINEVENTHOOK fg_ = nullptr;
};

// 离上下文 WinEvent 回到安装线程，该线程必须抽消息。
void WaitForWake(HANDLE wake, DWORD timeout)
{
    const ULONGLONG until = GetTickCount64() + timeout;
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        if (now >= until)
            return;
        const DWORD result = MsgWaitForMultipleObjectsEx(1, &wake, DWORD(until - now), QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (result == WAIT_OBJECT_0 || result == WAIT_TIMEOUT || result == WAIT_FAILED)
            return;
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (GetTickCount64() >= until || WaitForSingleObject(wake, 0) == WAIT_OBJECT_0)
                return;
        }
    }
}

HRESULT CreateRawCache(IUIAutomation* uia, std::initializer_list<PROPERTYID> properties, ComPtr<IUIAutomationCacheRequest>& cache,
                       bool keepLiveElements)
{
    cache.Reset();
    ComPtr<IUIAutomationCondition> raw;
    HRESULT hr = uia->CreateCacheRequest(cache.GetAddressOf());
    for (PROPERTYID property : properties)
        if (SUCCEEDED(hr))
            hr = cache->AddProperty(property);
    if (SUCCEEDED(hr))
        hr = cache->put_TreeScope(TreeScope_Element);
    if (SUCCEEDED(hr))
        hr = uia->get_RawViewCondition(raw.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = cache->put_TreeFilter(raw.Get());
    if (SUCCEEDED(hr) && !keepLiveElements)
        hr = cache->put_AutomationElementMode(AutomationElementMode_None);
    return hr;
}

// ---- 会话行类名兼容 ----
// 微信 4.x 各小版本改过这个类名，而条件匹配是精确等值，所以把候选 OR 起来一次查。
// 候选全落空时，再扫 ListItem 的类名分布，认出新名字自动加进来（见 LearnRowClass）。
constexpr const wchar_t* kRowClassCandidates[] = {
    L"mmui::ChatSessionCell",
    L"mmui::ChatSessionCellV2",
    L"mmui::ChatSessionCellView",
    L"mmui::SessionCell",
    L"ChatSessionCell",
};

std::wstring LocalTrim(const std::wstring& s)
{
    const size_t b = s.find_first_not_of(L" \t\r\n");
    if (b == std::wstring::npos)
        return {};
    const size_t e = s.find_last_not_of(L" \t\r\n");
    return s.substr(b, e - b + 1);
}

// 会话行的 Name 是多行串：会话名 + 摘要/未读 + 时间。聊天记录里的气泡没有时间行，
// 所以「至少有一行是时间」是区分「会话列表项」和「消息项」最可靠的判据。
bool LooksLikeSessionRow(const std::wstring& name)
{
    if (name.empty() || name.size() > 400)
        return false;
    const size_t nl = name.find(L'\n');
    const std::wstring first = LocalTrim(nl == std::wstring::npos ? name : name.substr(0, nl));
    if (first.empty() || first.size() > 60)
        return false;
    size_t from = 0;
    for (;;) {
        const size_t at = name.find(L'\n', from);
        const std::wstring line = LocalTrim(name.substr(from, at == std::wstring::npos ? std::wstring::npos : at - from));
        if (IsWeChatTime(line))
            return true;
        if (at == std::wstring::npos)
            return false;
        from = at + 1;
    }
}

HRESULT MakeRowCondition(IUIAutomation* uia, const std::vector<std::wstring>& classes, IUIAutomationCondition** out)
{
    *out = nullptr;
    std::vector<ComPtr<IUIAutomationCondition>> list;
    for (const std::wstring& cls : classes) {
        VARIANT v{};
        v.vt = VT_BSTR;
        v.bstrVal = SysAllocString(cls.c_str());
        ComPtr<IUIAutomationCondition> one;
        const HRESULT hr = uia->CreatePropertyCondition(UIA_ClassNamePropertyId, v, one.GetAddressOf());
        VariantClear(&v);
        if (FAILED(hr))
            return hr;
        list.push_back(std::move(one));
    }
    if (list.empty())
        return E_INVALIDARG;
    ComPtr<IUIAutomationCondition> acc = list.front();
    for (size_t i = 1; i < list.size(); ++i) {
        ComPtr<IUIAutomationCondition> next;
        if (FAILED(uia->CreateOrCondition(acc.Get(), list[i].Get(), next.GetAddressOf())))
            return E_FAIL;
        acc = std::move(next);
    }
    *out = acc.Detach();
    return S_OK;
}

struct ListItemSample {
    std::wstring cls;
    std::wstring name;
};

// 扫主窗口下所有 ListItem 的类名与 Name，用来找「会话行到底叫什么类」。
std::vector<ListItemSample> CollectListItems(IUIAutomation* uia, DWORD pid, size_t cap, bool& anyHung)
{
    std::vector<ListItemSample> items;
    ComPtr<IUIAutomationCondition> listItems;
    VARIANT v{};
    v.vt = VT_I4;
    v.lVal = UIA_ListItemControlTypeId;
    if (FAILED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, v, listItems.GetAddressOf())))
        return items;
    ComPtr<IUIAutomationCacheRequest> cache;
    if (FAILED(CreateRawCache(uia, {UIA_ClassNamePropertyId, UIA_NamePropertyId}, cache, false)))
        return items;
    for (HWND h : WeChatWindows(pid, anyHung)) {
        ComPtr<IUIAutomationElement> root;
        ComPtr<IUIAutomationElementArray> all;
        if (FAILED(uia->ElementFromHandle(h, root.GetAddressOf())) || !root ||
            FAILED(root->FindAllBuildCache(TreeScope_Descendants, listItems.Get(), cache.Get(), all.GetAddressOf())) || !all)
            continue;
        int n = 0;
        all->get_Length(&n);
        for (int i = 0; i < n && items.size() < cap; ++i) {
            ComPtr<IUIAutomationElement> e;
            if (FAILED(all->GetElement(i, e.GetAddressOf())) || !e)
                continue;
            BSTR cls = nullptr, name = nullptr;
            e->get_CachedClassName(&cls);
            e->get_CachedName(&name);
            if (cls && *cls && name && *name)
                items.push_back({cls, name});
            SysFreeString(cls);
            SysFreeString(name);
        }
        if (items.size() >= cap)
            break;
    }
    return items;
}

// 认一个没在候选里的会话行类名：出现次数 ≥2 且样例长得像会话行。
std::wstring LearnRowClass(IUIAutomation* uia, DWORD pid, const std::vector<std::wstring>& known)
{
    bool anyHung = false;
    const std::vector<ListItemSample> items = CollectListItems(uia, pid, 2000, anyHung);
    std::map<std::wstring, int> good;
    for (const ListItemSample& it : items)
        if (LooksLikeSessionRow(it.name))
            ++good[it.cls];
    std::wstring best;
    int bestGood = 0;
    for (const auto& [cls, n] : good) {
        if (n < 2 || std::ranges::find(known, cls) != known.end())
            continue;
        if (n > bestGood) {
            bestGood = n;
            best = cls;
        }
    }
    return best;
}

void ReadRow(IUIAutomationElement* e, std::vector<std::pair<std::wstring, WeChatRow>>& rows)
{
    if (!e)
        return;
    BSTR id = nullptr, name = nullptr;
    if (SUCCEEDED(e->get_CachedAutomationId(&id)) && SUCCEEDED(e->get_CachedName(&name)) && name) {
        std::wstring fallback;
        VARIANT val{};
        if (SUCCEEDED(e->GetCachedPropertyValue(UIA_ValueValuePropertyId, &val))) {
            if (val.vt == VT_BSTR && val.bstrVal && *val.bstrVal)
                fallback = val.bstrVal;
            VariantClear(&val);
        }
        if (fallback.empty()) {
            BSTR help = nullptr;
            if (SUCCEEDED(e->get_CachedHelpText(&help)) && help && *help)
                fallback = help;
            SysFreeString(help);
        }
        std::wstring itemStatus;
        BSTR status = nullptr;
        if (SUCCEEDED(e->get_CachedItemStatus(&status)) && status && *status)
            itemStatus = status;
        SysFreeString(status);
        WeChatRow r = ParseWeChatRow(name, fallback, itemStatus);
        std::wstring key = id && *id ? std::wstring(id) : r.chat;
        if (!r.chat.empty())
            rows.emplace_back(std::move(key), std::move(r));
    }
    SysFreeString(id);
    SysFreeString(name);
}

bool ReadLiveWindow(IUIAutomation* uia, IUIAutomationCondition* cells, IUIAutomationCacheRequest* cache, HWND h,
                    std::vector<std::pair<std::wstring, WeChatRow>>& rows, std::vector<HeldRow>& held, HWND& lastMain)
{
    ComPtr<IUIAutomationElement> root;
    ComPtr<IUIAutomationElementArray> all;
    if (FAILED(uia->ElementFromHandle(h, root.GetAddressOf())) || !root ||
        FAILED(root->FindAllBuildCache(TreeScope_Descendants, cells, cache, all.GetAddressOf())) || !all)
        return false;
    int n = 0;
    all->get_Length(&n);
    std::vector<HeldRow> elements;
    for (int i = 0; i < n; ++i) {
        ComPtr<IUIAutomationElement> e;
        all->GetElement(i, e.GetAddressOf());
        ReadRow(e.Get(), rows);
        if (e)
            elements.push_back({std::move(e), 0});
    }
    if (n == 0)
        return false;
    held = std::move(elements);
    lastMain = h;
    return true;
}

bool ReadLiveWindows(IUIAutomation* uia, IUIAutomationCondition* cells, IUIAutomationCacheRequest* cache, DWORD pid,
                     std::vector<std::pair<std::wstring, WeChatRow>>& rows, std::vector<HeldRow>& held, HWND& lastMain, bool& anyHung)
{
    if (lastMain && WindowPid(lastMain) == pid && ShouldReadWindow(lastMain, pid, &anyHung) &&
        ReadLiveWindow(uia, cells, cache, lastMain, rows, held, lastMain))
        return true;
    for (HWND h : WeChatWindows(pid, anyHung))
        if (h != lastMain && ReadLiveWindow(uia, cells, cache, h, rows, held, lastMain))
            return true;
    return false;
}

// 收进托盘的窗口：用持有的元素重建缓存读取，卡片继续来。
bool ReadHeldRows(IUIAutomationCacheRequest* cache, std::vector<HeldRow>& held, std::vector<std::pair<std::wstring, WeChatRow>>& rows)
{
    for (size_t i = 0; i < held.size();) {
        ComPtr<IUIAutomationElement> fresh;
        const HRESULT hr = held[i].element->BuildUpdatedCache(cache, fresh.GetAddressOf());
        if (SUCCEEDED(hr) && fresh) {
            held[i++].failures = 0;
            ReadRow(fresh.Get(), rows);
        } else if (hr == static_cast<HRESULT>(UIA_E_ELEMENTNOTAVAILABLE) || ++held[i].failures >= 3) {
            held.erase(held.begin() + ptrdiff_t(i));
        } else {
            ++i;
        }
    }
    return !rows.empty();
}

struct PendingNotice {
    Notice notice;
    ULONGLONG created = 0; // GetTickCount64：摘要可疑时暂缓回填的起点
};

struct Instance {
    std::wstring exe;
    HWND lastMain = nullptr;
    std::vector<HeldRow> held;
    std::map<std::wstring, ChatState> states;
    // 微信 4.2 某些消息到达瞬间 UIA 只给未读变化，摘要为空/占位；下一轮读到真实摘要再回填。
    // 只暂存摘要可疑的事件，正常消息不进这里，避免整体延迟。
    std::vector<PendingNotice> pending;
    std::wstring signature; // 上一次的整表快照，用于日志判断是否读到新内容
    bool baseline = false;
    bool reading = false;
    int unread = 0;
    int state = -1; // 0 未运行 1 列表不可读 2 活窗口 3 持有的行
    int stateDetail = 0; // state==1 的细分：0 没有窗口 / 1 窗口隐藏 / 2 窗口最小化 / 3 窗口正常显示却读不到行
    ULONGLONG lastRead = 0;
    ULONGLONG lastActivate = 0; // 上次发 WM_GETOBJECT 激活无障碍树的时刻（2 秒限流）
    ULONGLONG lastStats = 0;    // 上次打「0 行概况」的时刻（30 秒限流）
};

} // namespace

// ---------- 会话头像：从微信窗口里抓 ----------
// 微信 4.x 不提供头像接口，好友头像只在加密库 head_image.db 里，文件系统没有可挑的散图。
// 这里按 UIA 拿到的会话行矩形，直接截该行左侧的头像区域，存成程序自己的 PNG。
// 只在微信窗口可见、且没有被别的窗口盖住时成功；其余情况返回 false，由面板回退到手动选图。
namespace {

std::wstring AvatarCacheDir()
{
    const std::wstring dir = AppDataDir() + L"\\avatars";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

// 会话名做文件名不安全（可能含 \ / : * ? " < > |），用 FNV-1a 哈希成固定长度的名字。
std::wstring AvatarPathFor(const std::wstring& chat)
{
    uint64_t h = 1469598103934665603ull;
    for (const wchar_t c : chat) {
        h ^= uint64_t(c);
        h *= 1099511628211ull;
    }
    wchar_t name[32]{};
    swprintf_s(name, L"%016llx.png", static_cast<unsigned long long>(h));
    return AvatarCacheDir() + L"\\" + name;
}

// 截屏幕上一块区域，裁掉行背景后按本体原尺寸存 PNG（卡片绘制时按需缩放，不预放大）。
// 要求目标点属于微信窗口，否则说明被挡住。
// 截屏保存。redDot 非空时带回「右上角是否有未读红点角标」（在方差扫描的同一份像素上顺带统计，零额外开销）。
bool CaptureRegion(HWND target, const RECT& rc, const std::wstring& outPath, bool* redDot = nullptr)
{
    if (rc.right - rc.left < 8 || rc.bottom - rc.top < 8)
        return false;
    const POINT center{(rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2};
    DWORD targetPid = 0, underPid = 0;
    GetWindowThreadProcessId(target, &targetPid);
    const HWND under = WindowFromPoint(center);
    if (under)
        GetWindowThreadProcessId(under, &underPid);
    if (!under || underPid != targetPid) {
        Log(L"avatar: 目标区域被别的窗口盖住（under=%p），不截");
        return false;
    }

    const int w = rc.right - rc.left, h = rc.bottom - rc.top;
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateCompatibleBitmap(screen, w, h);
    HGDIOBJ old = SelectObject(mem, bmp);
    const BOOL blt = BitBlt(mem, 0, 0, w, h, screen, rc.left, rc.top, SRCCOPY | CAPTUREBLT);
    SelectObject(mem, old);
    ReleaseDC(nullptr, screen);
    if (!blt) {
        DeleteObject(bmp);
        DeleteDC(mem);
        return false;
    }

    bool ok = false;
    ComPtr<IWICImagingFactory> wic;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.GetAddressOf()))) &&
        wic) {
        ComPtr<IWICBitmap> src;
        ComPtr<IWICBitmapScaler> scaler;
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapEncoder> enc;
        ComPtr<IWICBitmapFrameEncode> frame;
        if (SUCCEEDED(wic->CreateBitmapFromHBITMAP(bmp, nullptr, WICBitmapIgnoreAlpha, src.GetAddressOf())) && src &&
            SUCCEEDED(wic->CreateBitmapScaler(scaler.GetAddressOf())) && scaler) {
            // 区域估算比头像本体大一点（100% 下区域 ≈40px，本体约 38px 居中），四周会带上行背景：
            // 自动把「近单色」的背景边裁掉（一行/列内每个通道极差 <= 12，兼容白底与绿色选中底），
            // 裁完后按本体原尺寸输出（DPI 越高源越清晰，显示端再按需缩小）。
            int bx = 0, by = 0, bw = w, bh = h;
            {
                BITMAPINFO bi{};
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = w;
                bi.bmiHeader.biHeight = -h; // 顶行在前
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                bi.bmiHeader.biCompression = BI_RGB;
                std::vector<BYTE> px(size_t(w) * h * 4);
                HGDIOBJ restore = SelectObject(mem, bmp);
                const BOOL got = GetDIBits(mem, bmp, 0, UINT(h), px.data(), &bi, DIB_RGB_COLORS);
                SelectObject(mem, restore);
                if (got) {
                    const auto at = [&px, w](int x, int y) -> const BYTE* {
                        return px.data() + (size_t(y) * w + x) * 4;
                    };
                    // 未读红点：右上角一点，实测色 RGB(250,81,81)，容差 ±25。
                    // 位置按区域尺寸比例取：100% 下区域≈40px、红点在 (38,2)，即 (0.95w, 0.05h)；
                    // 150% 等高 DPI 下红点物理坐标跟着变大，固定坐标会漏检，故按比例 + 附近 5×5 扫描。
                    if (redDot) {
                        *redDot = false;
                        const int dx = std::clamp(int(w * 0.95f), 0, w - 1);
                        const int dy = std::clamp(int(h * 0.05f), 0, h - 1);
                        for (int yy = std::max(0, dy - 2); yy <= std::min(h - 1, dy + 2) && !*redDot; ++yy) {
                            for (int xx = std::max(0, dx - 2); xx <= std::min(w - 1, dx + 2); ++xx) {
                                const BYTE* c = at(xx, yy);
                                if (abs(c[2] - 250) <= 25 && abs(c[1] - 81) <= 25 && abs(c[0] - 81) <= 25) {
                                    *redDot = true;
                                    Log(L"avatar: (%d,%d) 是红点色 RGB(%d,%d,%d)", xx, yy, c[2], c[1], c[0]);
                                    break;
                                }
                            }
                        }
                    }
                    const auto rowBg = [&](int y) {
                        BYTE lo[3] = {255, 255, 255}, hi[3] = {0, 0, 0};
                        for (int x = 0; x < w; ++x) {
                            const BYTE* c = at(x, y);
                            for (int k = 0; k < 3; ++k) {
                                lo[k] = std::min(lo[k], c[k]);
                                hi[k] = std::max(hi[k], c[k]);
                            }
                        }
                        return hi[0] - lo[0] <= 12 && hi[1] - lo[1] <= 12 && hi[2] - lo[2] <= 12;
                    };
                    const auto colBg = [&](int x) {
                        BYTE lo[3] = {255, 255, 255}, hi[3] = {0, 0, 0};
                        for (int y = 0; y < h; ++y) {
                            const BYTE* c = at(x, y);
                            for (int k = 0; k < 3; ++k) {
                                lo[k] = std::min(lo[k], c[k]);
                                hi[k] = std::max(hi[k], c[k]);
                            }
                        }
                        return hi[0] - lo[0] <= 12 && hi[1] - lo[1] <= 12 && hi[2] - lo[2] <= 12;
                    };
                    int top = 0, bottom = h - 1, left = 0, right = w - 1;
                    while (top < bottom && rowBg(top))
                        ++top;
                    while (bottom > top && rowBg(bottom))
                        --bottom;
                    while (left < right && colBg(left))
                        ++left;
                    while (right > left && colBg(right))
                        --right;
                    if (right - left + 1 >= 12 && bottom - top + 1 >= 12) {
                        bx = left;
                        by = top;
                        bw = right - left + 1;
                        bh = bottom - top + 1;
                        Log(L"avatar: 裁掉行背景，本体 %dx%d（原 %dx%d）", bw, bh, w, h);
                    }
                }
            }
            ComPtr<IWICBitmapClipper> clip;
            WICRect box{bx, by, bw, bh};
            const bool clipped =
                SUCCEEDED(wic->CreateBitmapClipper(clip.GetAddressOf())) && clip &&
                SUCCEEDED(clip->Initialize(src.Get(), &box));
            // 输出尺寸：按裁边后的本体原尺寸保存（高清优先，150% 屏能拿到 54px 源，显示端高质量缩小）。
            // 边长取裁边的较长边保证方形；本体不足 36px 时保底放大回 36，避免特殊行高存出过小的图。
            const UINT side = std::max<UINT>(36, UINT(std::max(bw, bh)));
            const UINT ow = side, oh = side;
            // 每一步失败都留日志（带 GLE）：之前「解除后再抓必失败」没有任何线索，
            // 隔离复现又通过，只能靠线上日志定位卡在哪一步。
            const auto stepFail = [](const wchar_t* what) {
                Log(L"avatar: 写入失败于 %s（GLE=%lu）", what, GetLastError());
            };
            bool scaled = false;
            if (clipped)
                scaled = SUCCEEDED(scaler->Initialize(clip.Get(), ow, oh, WICBitmapInterpolationModeFant));
            else
                scaled = SUCCEEDED(scaler->Initialize(src.Get(), ow, oh, WICBitmapInterpolationModeFant));
            if (!scaled) {
                stepFail(L"scaler");
            } else if (FAILED(wic->CreateStream(stream.GetAddressOf())) || !stream) {
                stepFail(L"CreateStream");
            } else {
                // 旧文件可能被外部进程（缩略图/杀软扫描）占着：先删再建一次，还不行就报 GLE
                if (FAILED(stream->InitializeFromFilename(outPath.c_str(), GENERIC_WRITE))) {
                    if (DeleteFileW(outPath.c_str()) &&
                        SUCCEEDED(stream->InitializeFromFilename(outPath.c_str(), GENERIC_WRITE)))
                        Log(L"avatar: 目标文件被占用，删除重建成功");
                    else
                        stepFail(L"打开目标文件（可能被别的进程占着）");
                }
                if (stream && SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, enc.GetAddressOf())) && enc &&
                    SUCCEEDED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
                    SUCCEEDED(enc->CreateNewFrame(frame.GetAddressOf(), nullptr)) &&
                    SUCCEEDED(frame->Initialize(nullptr))) {
                    // 抓歪了（区域落在空白/纯色上）就别当成功：头像图至少要有明暗变化
                    bool hasDetail = false;
                    ComPtr<IWICBitmap> probe;
                    if (SUCCEEDED(wic->CreateBitmapFromSource(scaler.Get(), WICBitmapCacheOnLoad, probe.GetAddressOf())) && probe) {
                        ComPtr<IWICBitmapLock> lock;
                        WICRect all{0, 0, INT32(ow), INT32(oh)};
                        if (SUCCEEDED(probe->Lock(&all, WICBitmapLockRead, lock.GetAddressOf())) && lock) {
                            UINT cb = 0;
                            BYTE* data = nullptr;
                            if (SUCCEEDED(lock->GetDataPointer(&cb, &data)) && data && cb >= ow * oh * 4u) {
                                double sum = 0, sum2 = 0;
                                const size_t n = size_t(ow) * oh;
                                for (size_t i = 0; i < n; ++i) {
                                    const double lum = 0.114 * data[i * 4] + 0.587 * data[i * 4 + 1] + 0.299 * data[i * 4 + 2];
                                    sum += lum;
                                    sum2 += lum * lum;
                                }
                                const double mean = sum / double(n);
                                const double var = sum2 / double(n) - mean * mean;
                                hasDetail = var > 36.0; // 标准差 > 6
                            }
                        }
                    }
                    if (!hasDetail) {
                        Log(L"avatar: 截到的区域几乎是纯色，判失败");
                        ok = false;
                    } else {
                        WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
                        frame->SetSize(INT32(ow), INT32(oh));
                        frame->SetPixelFormat(&fmt);
                        ok = SUCCEEDED(frame->WriteSource(scaler.Get(), nullptr)) && SUCCEEDED(frame->Commit()) && SUCCEEDED(enc->Commit());
                        if (!ok)
                            stepFail(L"PNG 写入/提交");
                    }
                } else if (!stream) {
                    // stream 打开失败时上面已经记过日志，这里不再刷一条
                } else {
                    stepFail(L"编码器链");
                }
            }
        } // 第一个 if（src/scaler 就绪）结束
    } // wic 工厂 if 结束
    DeleteObject(bmp);
    DeleteDC(mem);
    return ok;
}

} // namespace

// 一次 UIA 遍历，找出目标会话的头像屏幕矩形。优先微信里选中（变绿）的那行；
// 同名会话只记第一个。给 GrabChatAvatar 和「面板是否挡住截图区域」的预判共用。
bool FindAvatarRects(const std::vector<std::wstring>& chats, std::vector<AvatarRect>& out)
{
    out.clear();
    if (chats.empty())
        return false;

    const HRESULT comInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    // UI 线程启动时就已 STA 初始化，这里通常是 S_FALSE；旧守卫用 SUCCEEDED(hr) 会误拆 COM 单元
    if (comInit != S_OK)
        Log(L"avatar: FindAvatarRects COM 已初始化 hr=0x%08X tid=%lu", unsigned(comInit), GetCurrentThreadId());
    struct ComGuard {
        HRESULT hr;
        ~ComGuard()
        {
            if (hr == S_OK) // S_FALSE 表示 COM 已初始化，不能替别人 CoUninitialize
                CoUninitialize();
        }
    } guard{comInit};

    ComPtr<IUIAutomation> uia;
    if (FAILED(CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(uia.GetAddressOf()))) ||
        !uia) {
        Log(L"avatar: UIA 初始化失败");
        return false;
    }
    {
        ComPtr<IUIAutomation2> options;
        if (SUCCEEDED(uia.As(&options)) && options) {
            options->put_ConnectionTimeout(500);
            options->put_TransactionTimeout(500);
        }
    }

    std::vector<std::pair<DWORD, std::wstring>> procs;
    DiscoverWeChatProcesses(procs);
    if (procs.empty())
        return false;

    std::vector<std::wstring> rowClasses;
    for (const wchar_t* cls : kRowClassCandidates)
        rowClasses.emplace_back(cls);
    ComPtr<IUIAutomationCondition> cells, listCond;
    if (FAILED(MakeRowCondition(uia.Get(), rowClasses, cells.GetAddressOf())))
        return false;
    {
        VARIANT vt{};
        vt.vt = VT_I4;
        vt.lVal = UIA_ListControlTypeId;
        ComPtr<IUIAutomationCondition> byType, byCls;
        uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vt, byType.GetAddressOf());
        VARIANT vc{};
        vc.vt = VT_BSTR;
        vc.bstrVal = SysAllocString(L"mmui::XTableView");
        uia->CreatePropertyCondition(UIA_ClassNamePropertyId, vc, byCls.GetAddressOf());
        VariantClear(&vc);
        if (!byType || !byCls || FAILED(uia->CreateAndCondition(byType.Get(), byCls.Get(), listCond.GetAddressOf())))
            return false;
    }
    ComPtr<IUIAutomationCacheRequest> cache;
    if (FAILED(CreateRawCache(uia.Get(),
                              {UIA_AutomationIdPropertyId, UIA_NamePropertyId, UIA_ValueValuePropertyId,
                               UIA_HelpTextPropertyId, UIA_ItemStatusPropertyId, UIA_BoundingRectanglePropertyId},
                              cache, true)))
        return false;

    // 候选行：优先用用户在微信里点中的那行（选中态，IsSelected），
    // 它的矩形就是用户眼睛看到的那行，比按名字模糊匹配准（同名会话 / 名字解析偏差都稳）。
    struct ICaseLess {
        bool operator()(const std::wstring& a, const std::wstring& b) const { return _wcsicmp(a.c_str(), b.c_str()) < 0; }
    };
    struct Hit {
        HWND hwnd;
        RECT rect;
    };
    std::map<std::wstring, Hit, ICaseLess> selHits, nameHits;
    for (const auto& [pid, exe] : procs) {
        bool anyHung = false;
        for (HWND h : WeChatWindows(pid, anyHung)) {
            // 不替用户把窗口翻出来：不可见 / 最小化就直接放弃，回退手动选图
            if (!IsWindowVisible(h) || IsIconic(h))
                continue;
            ComPtr<IUIAutomationElement> root, list;
            if (FAILED(uia->ElementFromHandle(h, root.GetAddressOf())) || !root ||
                FAILED(root->FindFirst(TreeScope_Descendants, listCond.Get(), list.GetAddressOf())) || !list)
                continue;
            ComPtr<IUIAutomationElementArray> all;
            if (FAILED(root->FindAllBuildCache(TreeScope_Descendants, cells.Get(), cache.Get(), all.GetAddressOf())) || !all)
                continue;
            int n = 0;
            all->get_Length(&n);
            for (int i = 0; i < n; ++i) {
                ComPtr<IUIAutomationElement> e;
                if (FAILED(all->GetElement(i, e.GetAddressOf())) || !e)
                    continue;
                std::vector<std::pair<std::wstring, WeChatRow>> rows;
                ReadRow(e.Get(), rows);
                if (rows.empty())
                    continue;
                const std::wstring& name = rows.front().second.chat;
                const bool wanted = std::any_of(chats.begin(), chats.end(), [&](const std::wstring& c) {
                    return _wcsicmp(c.c_str(), name.c_str()) == 0;
                });
                if (!wanted)
                    continue;
                RECT rb{};
                if (FAILED(e->get_CurrentBoundingRectangle(&rb)))
                    continue;
                // 微信会话行：按行高的 0.62 截（本机 ≈40px），头像本体约 38px 居中——
                // 直接按 36 截会切掉两边，所以截大一点再由 CaptureRegion 裁边。
                const int rowH = int(rb.bottom - rb.top);
                int side = int(rowH * 0.62f);
                if (side < 20)
                    side = 20;
                const RECT ar{rb.left + (rowH - side) / 2, (rb.top + rb.bottom) / 2 - side / 2,
                              rb.left + (rowH - side) / 2 + side, (rb.top + rb.bottom) / 2 - side / 2 + side};
                bool isSel = false;
                VARIANT v{};
                if (SUCCEEDED(e->GetCurrentPropertyValue(UIA_SelectionItemIsSelectedPropertyId, &v))) {
                    isSel = v.vt == VT_BOOL && v.boolVal;
                    VariantClear(&v);
                }
                if (isSel && selHits.find(name) == selHits.end())
                    selHits.emplace(name, Hit{h, ar});
                else if (!isSel && !selHits.count(name) && !nameHits.count(name))
                    nameHits.emplace(name, Hit{h, ar});
            }
            if (!selHits.empty())
                break; // 选中行只在主窗口列表里，找到就够了
        }
        if (!selHits.empty())
            break;
    }

    bool ok = false;
    for (const std::wstring& c : chats) {
        auto s = selHits.find(c);
        auto nm = nameHits.find(c);
        const bool useSel = s != selHits.end();
        if (!useSel && nm == nameHits.end())
            continue;
        const Hit& hit = useSel ? s->second : nm->second;
        out.push_back(AvatarRect{c, hit.hwnd, hit.rect, useSel});
        ok = true;
    }
    return ok;
}

bool GrabChatAvatar(const std::wstring& chat, std::wstring& outPath, bool* redDot, int* failReason,
                    const std::vector<AvatarRect>* prefound)
{
    outPath.clear();
    if (redDot)
        *redDot = false;
    if (failReason)
        *failReason = GrabFailNone;
    if (chat.empty()) {
        if (failReason)
            *failReason = GrabFailNoWindow;
        return false;
    }

    const HRESULT comInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    struct ComGuard {
        HRESULT hr;
        ~ComGuard()
        {
            if (hr == S_OK) // S_FALSE 表示 COM 已初始化，不能替别人 CoUninitialize
                CoUninitialize();
        }
    } guard{comInit};

    const AvatarRect* hit = nullptr;
    std::vector<AvatarRect> found;
    if (prefound) {
        for (const AvatarRect& r : *prefound)
            if (_wcsicmp(r.chat.c_str(), chat.c_str()) == 0) {
                hit = &r;
                break;
            }
    }
    if (!hit) {
        if (!FindAvatarRects({chat}, found)) {
            Log(L"avatar: 没在可见的会话列表里找到 [%s]", chat.c_str());
            if (failReason)
                *failReason = GrabFailNoWindow;
            return false;
        }
        hit = &found.front();
    }

    // 截屏前先查显示保护：微信「演示屏幕时隐藏主窗口」会给窗口设 WDA_EXCLUDEFROMCAPTURE，
    // 窗口人眼可见、UIA 也正常，但一切截屏 API 里该区域直接露出下层内容——表现为「截到纯色」。
    // 提前查出来就能给准确提示，而不是让用户对着「被挡住」文案白折腾。
    // 旧 SDK 头里没有这个宏：显示保护标志（Win10 2004+），值固定
#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif
    auto captureProtected = [](HWND h) {
        DWORD flag = 0;
        if (GetWindowDisplayAffinity(h, &flag) && (flag & WDA_EXCLUDEFROMCAPTURE))
            return true;
        const HWND root = GetAncestor(h, GA_ROOT);
        return root && root != h && GetWindowDisplayAffinity(root, &flag) && (flag & WDA_EXCLUDEFROMCAPTURE);
    };
    if (captureProtected(hit->hwnd)) {
        Log(L"avatar: 抓取失败 [%s]（微信开了「演示屏幕时隐藏主窗口」，截屏被系统剔除）", chat.c_str());
        if (failReason)
            *failReason = GrabFailProtected;
        return false;
    }

    const RECT ar = hit->rect;
    const std::wstring path = AvatarPathFor(chat);
    if (CaptureRegion(hit->hwnd, ar, path, redDot)) {
        outPath = path;
        Log(L"avatar: 抓到头像 [%s]（%s）%ldx%ld%s -> %s", chat.c_str(), hit->selected ? L"按微信选中行" : L"按名字找行",
            long(ar.right - ar.left), long(ar.bottom - ar.top), redDot && *redDot ? L"（有红点）" : L"", path.c_str());
        return true;
    }
    Log(L"avatar: 抓取失败 [%s]（窗口可能被挡住）", chat.c_str());
    if (failReason)
        *failReason = GrabFailCovered;
    return false;
}

// 微信主窗口里当前选中的会话名（用户在微信里点过、列表里变绿的那行）。读不到返回空。
std::wstring SelectedWeChatChat()
{
    const HRESULT comInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    struct ComGuard {
        HRESULT hr;
        ~ComGuard()
        {
            if (hr == S_OK) // S_FALSE 表示 COM 已初始化，不能替别人 CoUninitialize
                CoUninitialize();
        }
    } guard{comInit};

    ComPtr<IUIAutomation> uia;
    if (FAILED(CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(uia.GetAddressOf()))) ||
        !uia)
        return {};

    std::vector<std::pair<DWORD, std::wstring>> procs;
    DiscoverWeChatProcesses(procs);
    if (procs.empty())
        return {};

    std::vector<std::wstring> rowClasses;
    for (const wchar_t* cls : kRowClassCandidates)
        rowClasses.emplace_back(cls);
    ComPtr<IUIAutomationCondition> cells, listCond;
    if (FAILED(MakeRowCondition(uia.Get(), rowClasses, cells.GetAddressOf())))
        return {};
    {
        VARIANT vt{};
        vt.vt = VT_I4;
        vt.lVal = UIA_ListControlTypeId;
        ComPtr<IUIAutomationCondition> byType, byCls;
        uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vt, byType.GetAddressOf());
        VARIANT vc{};
        vc.vt = VT_BSTR;
        vc.bstrVal = SysAllocString(L"mmui::XTableView");
        uia->CreatePropertyCondition(UIA_ClassNamePropertyId, vc, byCls.GetAddressOf());
        VariantClear(&vc);
        if (!byType || !byCls || FAILED(uia->CreateAndCondition(byType.Get(), byCls.Get(), listCond.GetAddressOf())))
            return {};
    }
    ComPtr<IUIAutomationCacheRequest> cache;
    if (FAILED(CreateRawCache(uia.Get(),
                              {UIA_AutomationIdPropertyId, UIA_NamePropertyId, UIA_ValueValuePropertyId,
                               UIA_HelpTextPropertyId, UIA_ItemStatusPropertyId},
                              cache, true)))
        return {};

    for (const auto& [pid, exe] : procs) {
        bool anyHung = false;
        for (HWND h : WeChatWindows(pid, anyHung)) {
            if (!IsWindowVisible(h) || IsIconic(h))
                continue;
            ComPtr<IUIAutomationElement> root, list;
            if (FAILED(uia->ElementFromHandle(h, root.GetAddressOf())) || !root ||
                FAILED(root->FindFirst(TreeScope_Descendants, listCond.Get(), list.GetAddressOf())) || !list)
                continue;
            ComPtr<IUIAutomationElementArray> all;
            if (FAILED(root->FindAllBuildCache(TreeScope_Descendants, cells.Get(), cache.Get(), all.GetAddressOf())) || !all)
                continue;
            int n = 0;
            all->get_Length(&n);
            for (int i = 0; i < n; ++i) {
                ComPtr<IUIAutomationElement> e;
                if (FAILED(all->GetElement(i, e.GetAddressOf())) || !e)
                    continue;
                VARIANT v{};
                if (FAILED(e->GetCurrentPropertyValue(UIA_SelectionItemIsSelectedPropertyId, &v)))
                    continue;
                const bool isSel = v.vt == VT_BOOL && v.boolVal;
                VariantClear(&v);
                if (!isSel)
                    continue;
                std::vector<std::pair<std::wstring, WeChatRow>> rows;
                ReadRow(e.Get(), rows);
                if (rows.empty() || rows.front().second.chat.empty())
                    continue;
                return rows.front().second.chat;
            }
        }
    }
    return {};
}

void SetExtraWeChatProcs(std::vector<std::wstring> names)
{
    SetExtraWeChatProcsImpl(std::move(names));
}

WeChatSource::WeChatSource(NoticeSink notices, StatusSink status)
    : notices_(std::move(notices)), status_(std::move(status)), wake_(CreateEventW(nullptr, FALSE, FALSE, nullptr))
{
    thread_ = new std::thread([this] { Run(); });
}

WeChatSource::~WeChatSource()
{
    stop_ = true;
    if (wake_)
        SetEvent(wake_);
    auto* t = static_cast<std::thread*>(thread_);
    if (t) {
        if (t->joinable())
            t->join();
        delete t;
        thread_ = nullptr;
    }
    if (wake_)
        CloseHandle(wake_);
}

unsigned long long WeChatSource::TakeReceived() { return received_.exchange(0); }

void WeChatSource::SetBlockOfficial(bool on) { blockOfficial_ = on; }
void WeChatSource::SetPostCards(bool on) { postCards_ = on; }
void WeChatSource::SetNotifyExisting(bool on) { notifyExisting_ = on; }
void WeChatSource::SetNotifyMuted(bool on) { notifyMuted_ = on; }

void WeChatSource::SetNotifyAtMe(bool on) { notifyAtMe_ = on; }
void WeChatSource::SetNotifyRedPacket(bool on) { notifyRedPacket_ = on; }
void WeChatSource::SetWatchOnly(bool on) { watchOnly_ = on; }
void WeChatSource::SetMuteKwNotify(bool on) { muteKwNotify_ = on; }
void WeChatSource::SetNotifyFocused(bool on) { notifyFocused_ = on; }
void WeChatSource::SetMaxRows(int rows)
{
    const int next = rows < 1 ? 1 : (rows > 100 ? 100 : rows);
    if (next == maxRows_.load())
        return;
    maxRows_ = next;
    Wake(); // 改行数后立刻重读一次列表，设置面板里填多少就多快看到多少
}

void WeChatSource::SetPollInterval(int seconds)
{
    const int next = seconds < 1 ? 1 : (seconds > 60 ? 60 : seconds);
    if (next == pollSeconds_.load())
        return;
    pollSeconds_ = next;
    Log(L"uia: 定时读取间隔 -> %d 秒", next);
    Wake();
}

void WeChatSource::SetPollEnabled(bool on)
{
    if (on == pollEnabled_.load())
        return;
    pollEnabled_ = on;
    Log(L"uia: 定时读取 = %s", on ? L"开" : L"关");
    Wake(); // 开关切换后立刻读一轮：打开时先建基线，关闭时把未读状态收干净
}

void WeChatSource::SetMuteChats(std::vector<std::wstring> names)
{
    std::lock_guard lock(muteMutex_);
    Log(L"uia: 不显示的会话 %zu 个", names.size());
    mute_ = std::move(names);
}

void WeChatSource::SetMyNames(std::vector<std::wstring> names)
{
    std::lock_guard lock(muteMutex_);
    if (!names.empty())
        Log(L"uia: 我的昵称 %zu 个（用于识别 @我）", names.size());
    myNames_ = std::move(names);
}

void WeChatSource::SetWatchChats(std::vector<std::wstring> names)
{
    std::lock_guard lock(muteMutex_);
    Log(L"uia: 超关注的会话 %zu 个%s", names.size(), names.empty() ? L"（空 = 无额外放行）" : L"（命中即提醒，可破静音）");
    watch_ = std::move(names);
}

void WeChatSource::SetWatchKeywords(std::vector<std::wstring> keywords)
{
    std::lock_guard lock(muteMutex_);
    Log(L"uia: 内容关键词 %zu 个%s", keywords.size(), keywords.empty() ? L"（关闭）" : L"（消息内容命中即提醒）");
    watchKw_ = std::move(keywords);
}

void WeChatSource::SetSourceNotify(std::vector<std::tuple<unsigned long, std::wstring, bool>> notify)
{
    SetSourceNotifyImpl(std::move(notify));
    Log(L"uia: 进程显示通知开关已更新");
}

std::vector<ChatItem> WeChatSource::Snapshot() const
{
    std::lock_guard lock(snapMutex_);
    return snapshot_;
}

// 滚动会话列表把全部会话读一遍（微信只向 UIA 暴露可见行，不滚就只能读到窗口里那几条）。
// 返回会话名（按列表顺序）。会在微信里真滚动，读完滚回顶部。
std::vector<std::wstring> WeChatSource::ScanAllChats(int maxRows)
{
    std::vector<std::wstring> names;
    if (maxRows < 1)
        maxRows = 1;
    if (maxRows > 200)
        maxRows = 200;

    scanning_ = true; // 扫描期间 Run 暂停，免得把滚进来的未读当成新消息
    struct ScanReset {
        std::atomic<bool>& flag;
        ~ScanReset() { flag = false; }
    } scanReset{scanning_};

    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    struct CoReset {
        HRESULT hr;
        ~CoReset()
        {
            if (hr == S_OK) // S_FALSE 表示 COM 已初始化，不能替别人 CoUninitialize
                CoUninitialize();
        }
    } coReset{co};

    ComPtr<IUIAutomation> uia;
    if (FAILED(CoCreateInstance(__uuidof(CUIAutomation8), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(uia.GetAddressOf()))) &&
        FAILED(CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(uia.GetAddressOf())))) {
        Log(L"scan: UIA 初始化失败");
        return names;
    }
    {
        ComPtr<IUIAutomation2> options;
        if (SUCCEEDED(uia.As(&options)) && options) {
            options->put_ConnectionTimeout(500);
            options->put_TransactionTimeout(500);
        }
    }

    std::vector<std::pair<DWORD, std::wstring>> procs;
    DiscoverWeChatProcesses(procs);
    if (procs.empty()) {
        Log(L"scan: 微信没在运行");
        return names;
    }

    std::vector<std::wstring> rowClasses;
    for (const wchar_t* cls : kRowClassCandidates)
        rowClasses.emplace_back(cls);
    ComPtr<IUIAutomationCondition> cells, listCond;
    if (FAILED(MakeRowCondition(uia.Get(), rowClasses, cells.GetAddressOf())))
        return names;
    {
        VARIANT vt{};
        vt.vt = VT_I4;
        vt.lVal = UIA_ListControlTypeId;
        ComPtr<IUIAutomationCondition> byType, byCls;
        uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vt, byType.GetAddressOf());
        VARIANT vc{};
        vc.vt = VT_BSTR;
        vc.bstrVal = SysAllocString(L"mmui::XTableView");
        uia->CreatePropertyCondition(UIA_ClassNamePropertyId, vc, byCls.GetAddressOf());
        VariantClear(&vc);
        if (!byType || !byCls || FAILED(uia->CreateAndCondition(byType.Get(), byCls.Get(), listCond.GetAddressOf())))
            return names;
    }
    ComPtr<IUIAutomationCacheRequest> cache;
    if (FAILED(CreateRawCache(uia.Get(),
                              {UIA_AutomationIdPropertyId, UIA_NamePropertyId, UIA_ValueValuePropertyId, UIA_HelpTextPropertyId,
                               UIA_ItemStatusPropertyId},
                              cache, true)))
        return names;

    for (const auto& [pid, exe] : procs) {
        bool anyHung = false;
        for (HWND h : WeChatWindows(pid, anyHung)) {
            // 最小化 / 收进托盘时，微信的 Qt 窗口不建无障碍树，滚轮消息也送不进去：
            // 先显示出来（不抢焦点），扫完再还原成原来的样子。
            const bool wasIconic = IsIconic(h) != FALSE;
            const bool wasHidden = !IsWindowVisible(h);
            if (wasIconic || wasHidden) {
                ShowWindow(h, SW_SHOWNOACTIVATE);
                Sleep(450);
            }
            auto restoreWindow = [&]() {
                // 隐藏的窗口 IsIconic 也是真：先认「原来不可见」，别把它留成最小化
                if (wasHidden)
                    ShowWindow(h, SW_HIDE);
                else if (wasIconic)
                    ShowWindow(h, SW_SHOWMINNOACTIVE);
            };

            // 刚显示出来的窗口要重建无障碍树，给几次机会
            ComPtr<IUIAutomationElement> root, list;
            RECT box{};
            bool ready = false;
            for (int attempt = 0; attempt < 4 && !ready; ++attempt) {
                root.Reset();
                list.Reset();
                box = RECT{};
                if (FAILED(uia->ElementFromHandle(h, root.GetAddressOf())) || !root ||
                    FAILED(root->FindFirst(TreeScope_Descendants, listCond.Get(), list.GetAddressOf())) || !list ||
                    FAILED(list->get_CurrentBoundingRectangle(&box)) || box.right - box.left < 40 ||
                    box.bottom - box.top < 40) {
                    Sleep(220);
                    continue;
                }
                ready = true;
            }
            if (!ready) {
                restoreWindow();
                continue;
            }
            const POINT at{(box.left + box.right) / 2, (box.top + box.bottom) / 2};
            auto wheel = [&](int delta) {
                PostMessageW(h, WM_MOUSEWHEEL, MAKEWPARAM(0, WPARAM(WORD(short(delta)))), MAKELPARAM(at.x, at.y));
            };
            auto screen = [&](std::vector<std::wstring>& out) {
                out.clear();
                ComPtr<IUIAutomationElementArray> all;
                if (FAILED(root->FindAllBuildCache(TreeScope_Descendants, cells.Get(), cache.Get(), all.GetAddressOf())) || !all)
                    return;
                int n = 0;
                all->get_Length(&n);
                for (int i = 0; i < n; ++i) {
                    ComPtr<IUIAutomationElement> e;
                    if (FAILED(all->GetElement(i, e.GetAddressOf())) || !e)
                        continue;
                    std::vector<std::pair<std::wstring, WeChatRow>> one;
                    ReadRow(e.Get(), one);
                    if (!one.empty() && !one.front().second.chat.empty())
                        out.push_back(one.front().second.chat);
                }
            };

            // 先滚到顶：连续上滚直到画面不再变化
            std::vector<std::wstring> prev;
            for (int i = 0; i < 40; ++i) {
                wheel(600);
                Sleep(90);
                std::vector<std::wstring> now;
                screen(now);
                if (now == prev)
                    break;
                prev = now;
            }

            // 一屏一屏往下读，按出现顺序去重（滚动步长小于一屏，相邻两屏有重叠，不会漏）
            std::set<std::wstring> seen;
            prev.clear();
            int rounds = 0;
            for (; rounds < 80 && int(names.size()) < maxRows; ++rounds) {
                std::vector<std::wstring> now;
                screen(now);
                if (now.empty())
                    break;
                for (const std::wstring& s : now)
                    if (seen.insert(s).second)
                        names.push_back(s);
                if (now == prev)
                    break; // 到底了
                prev = now;
                wheel(-360);
                Sleep(120);
            }

            // 滚回顶部，别把用户的列表停在半路
            for (int i = 0; i < rounds + 12; ++i) {
                wheel(600);
                Sleep(25);
            }
            restoreWindow();
            if (!names.empty()) {
                if (names.size() > size_t(maxRows))
                    names.resize(size_t(maxRows)); // 一屏会多读几条，按用户填的上限截断
                Log(L"scan: 读到 %zu 个会话（滚动 %d 屏，窗口%s）", names.size(), rounds,
                    (wasIconic || wasHidden) ? L"曾最小化/隐藏，已临时显示" : L"本来就可见");
                return names;
            }
        }
    }
    Log(L"scan: 没找到会话列表元素");
    return names;
}

// 记下这一轮读到的会话，设置面板的“不显示”列表就取它。
void WeChatSource::Publish(const std::vector<std::pair<std::wstring, WeChatRow>>& rows)
{
    std::vector<ChatItem> items;
    items.reserve(rows.size());
    for (const auto& [key, r] : rows)
        if (!r.chat.empty())
            items.push_back(ChatItem{r.chat, r.unread, r.muted});
    std::lock_guard lock(snapMutex_);
    snapshot_ = std::move(items);
}

void WeChatSource::Wake()
{
    wakePending_ = true;
    if (wake_)
        SetEvent(wake_);
}

void WeChatSource::WakeForPanel()
{
    // 不置 wakePending_：那是「闪烁秒读」，会走抢读路径并按正常规则出卡。
    // 这里只让读取线程醒来读一轮、更新快照，标记过期后恢复静默。
    panelFetchUntil_.store(GetTickCount64() + 2000);
    if (wake_)
        SetEvent(wake_);
}

// 只保留列表前 N 行（“消息获取对话数”）。
void CapRows(std::vector<std::pair<std::wstring, WeChatRow>>& rows, int maxRows)
{
    if (maxRows > 0 && rows.size() > size_t(maxRows))
        rows.resize(size_t(maxRows));
}

// pid 最近 30 秒内读到过会话列表？（Flash 兜底判定用）
bool WeChatSource::PidRecentlyRead(unsigned long pid) const
{
    std::lock_guard lock(readMu_);
    const auto it = lastReadByPid_.find(DWORD(pid));
    return it != lastReadByPid_.end() && GetTickCount64() - it->second < 30000;
}

// 闪烁兜底延迟判定：判定窗口可调（毫秒）。
bool WeChatSource::PidRecentlyReadWithin(unsigned long pid, unsigned long ms) const
{
    std::lock_guard lock(readMu_);
    const auto it = lastReadByPid_.find(DWORD(pid));
    return it != lastReadByPid_.end() && GetTickCount64() - it->second < ms;
}

void WeChatSource::Run()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    ComPtr<IUIAutomation> uia;
    ComPtr<IUIAutomationCondition> cells;
    ComPtr<IUIAutomationCacheRequest> cache;

    std::vector<std::wstring> rowClasses;
    for (const wchar_t* cls : kRowClassCandidates)
        rowClasses.emplace_back(cls);

    DWORD retryMs = 250;
    while (!stop_ && !uia) {
        HRESULT hr = CoCreateInstance(__uuidof(CUIAutomation8), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(uia.GetAddressOf()));
        if (FAILED(hr))
            hr = CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(uia.GetAddressOf()));
        if (SUCCEEDED(hr)) {
            ComPtr<IUIAutomation2> options;
            if (SUCCEEDED(uia.As(&options)) && options) {
                options->put_ConnectionTimeout(250);
                options->put_TransactionTimeout(250);
            }
            hr = MakeRowCondition(uia.Get(), rowClasses, cells.ReleaseAndGetAddressOf());
            if (SUCCEEDED(hr))
                hr = CreateRawCache(uia.Get(),
                                    {UIA_AutomationIdPropertyId, UIA_NamePropertyId, UIA_ValueValuePropertyId, UIA_HelpTextPropertyId,
                                     UIA_ItemStatusPropertyId},
                                    cache, true);
        }
        if (SUCCEEDED(hr) && cells && cache)
            break;
        uia.Reset();
        Log(L"uia: 初始化失败 (0x%08X)，%lu ms 后重试", unsigned(hr), retryMs);
        WaitForSingleObject(wake_, retryMs);
        retryMs = std::min<DWORD>(retryMs * 2, 4000);
    }
    if (!uia)
        return;

    Log(L"uia: 就绪");
    WinEventWake hooks(wake_);
    std::map<DWORD, Instance> instances;
    std::vector<std::pair<DWORD, std::wstring>> procs;
    ULONGLONG listed = 0;
    ULONGLONG lastLearn = 0;
    bool wasRunning = false;

    // B：摘要滞后回填。微信偶尔在消息到达那一轮只给未读变化，摘要为空或占位「新消息」；
    // 下一轮重读同一会话往往已有真实摘要。这里最多等 3 秒，超时仍发兜底文案，不丢通知。
    constexpr ULONGLONG kPendingSummaryTimeoutMs = 3000;
    auto emitNotice = [&](const Notice& n) {
        if (!notices_)
            return;
        Log(L"wechat: 新消息 %s / %s", n.chat.c_str(), n.summary.c_str());
        notices_(n);
    };
    auto flushPendingSummary = [&](Instance& inst,
                                   const std::vector<std::pair<std::wstring, WeChatRow>>& rows, ULONGLONG tick) {
        for (auto it = inst.pending.begin(); it != inst.pending.end();) {
            bool done = false;
            for (const auto& [key, row] : rows) {
                (void)key;
                if (row.chat != it->notice.chat || row.unread < it->notice.unread ||
                    row.summary.empty() || row.summary == L"\u65b0\u6d88\u606f")
                    continue;
                Log(L"wechat: 摘要回填 %s / %s", row.chat.c_str(), row.summary.c_str());
                it->notice.summary = row.summary;
                emitNotice(it->notice);
                it = inst.pending.erase(it);
                done = true;
                break;
            }
            if (done)
                continue;
            if (tick - it->created >= kPendingSummaryTimeoutMs) {
                Log(L"wechat: 摘要回填超时，按兜底发出 %s / %s",
                    it->notice.chat.c_str(), it->notice.summary.c_str());
                emitNotice(it->notice);
                it = inst.pending.erase(it);
            } else {
                ++it;
            }
        }
    };

    while (!stop_) {
        if (scanning_) { // 设置面板在滚动扫描：先别读，免得滚进来的未读被当成新消息
            WaitForWake(wake_, 200);
            continue;
        }
        const ULONGLONG tick = GetTickCount64();
        const bool hasReadable = std::ranges::any_of(instances, [](const auto& kv) { return kv.second.state >= 2; });
        if (!listed || tick - listed >= 10000 || (!hasReadable && tick - listed >= 2000)) {
            DiscoverWeChatProcesses(procs);
            listed = tick;
            hooks.SetProcesses(procs);
            if (!procs.empty() && !wasRunning)
                Log(L"wechat: 发现 %zu 个微信进程 (pid %lu)", procs.size(), procs.front().first);
            wasRunning = !procs.empty();
        }

        if (procs.empty()) {
            if (!instances.empty()) {
                Log(L"wechat: 微信未运行");
                instances.clear();
                if (status_)
                    status_(0);
            }
            reading_ = false;
            wakePending_ = false;
            WaitForWake(wake_, 4000);
            continue;
        }

        std::erase_if(instances, [&](const auto& kv) {
            return std::ranges::none_of(procs, [&](const auto& p) { return p.first == kv.first; });
        });
        { // 消失的实例同步清掉「最近读到」记录，避免残留旧 pid 的时间戳
            std::lock_guard lock(readMu_);
            std::erase_if(lastReadByPid_, [&](const auto& kv) {
                return std::ranges::none_of(procs, [&](const auto& p) { return p.first == kv.first; });
            });
        }

        const bool flashWake = wakePending_.exchange(false);
        // 实时判断前台并持续刷新时间戳：EVENT_SYSTEM_FOREGROUND 只在"切到微信那一刻"来一次，
        // 用户一直待在微信里打字时它根本不会再发，只靠它会让宽限期早早过期、把自己发的消息当成新消息。
        const bool fgNow = IsWeChatInFront(procs);
        if (fgNow)
            g_lastWeChatFg.store(tick);
        // 用户正看着微信时默认不打扰；notify_when_focused=1 时照弹。
        const bool inFront = fgNow && !notifyFocused_.load();
        // 微信刚还在前台（含刚打完字发出去）：预览变了但未读没变的，都是自己在说话，不算新消息。
        // 8 秒是为了盖住 UIA 刷新延迟——发完消息就切走、列表一秒后才更新，也在窗口内。
        const bool allowSummaryOnly = tick - g_lastWeChatFg.load() >= 8000;
        static bool loggedInFront = false;
        if (inFront != loggedInFront) {
            loggedInFront = inFront;
            Log(L"wechat: 微信在前台 = %s", inFront ? L"是（只同步状态，不出卡片）" : L"否");
        }
        int totalUnread = 0;
        bool anyReading = false;
        // 定时读取的间隔与开关（规则页「消息获取」卡里设）。
        // 关掉后不再按间隔读会话列表，只有事件唤醒（任务栏闪烁秒读）那一轮才读；
        // 另有面板取数临时唤醒（WakeForPanel，2 秒有效），只更新快照不出卡。
        const bool pollOn = pollEnabled_.load();
        const bool panelFetch = GetTickCount64() < panelFetchUntil_.load();
        const DWORD pollWait = (pollOn || panelFetch)
            ? DWORD(std::clamp(pollSeconds_.load(), 1, 60) * 1000) : 60000;
        DWORD nextWait = pollWait;
        if (panelFetch)
            nextWait = std::min<DWORD>(nextWait, 1500);
        int maxState = 0;

        for (const auto& [pid, program] : procs) {
            Instance& inst = instances[pid];
            inst.exe = program;
            maxState = std::max(maxState, inst.state);

            // 定时读取已关：只跟踪状态，不做 UIA 读取，也不产生新消息。
            // 事件唤醒（闪烁秒读）与面板取数那一轮照读不误。
            if (!pollOn && !flashWake && !panelFetch) {
                totalUnread += inst.unread;
                continue;
            }

            const bool tooSoon = inst.lastRead && tick - inst.lastRead < (flashWake ? 200 : 1000);
            if (tooSoon && !inFront) {
                if (pollOn)
                    nextWait = std::min<DWORD>(nextWait, 200);
                totalUnread += inst.unread;
                continue;
            }
            // 用户正看着微信：只对齐状态，不出卡片。
            if (inFront) {
                if (pollOn)
                    nextWait = std::min<DWORD>(nextWait, 1000);
                inst.lastRead = tick;
                std::vector<std::pair<std::wstring, WeChatRow>> rows;
                bool anyHung = false;
                bool found = ReadLiveWindows(uia.Get(), cells.Get(), cache.Get(), pid, rows, inst.held, inst.lastMain, anyHung);
                if (!found && !anyHung && !inst.held.empty())
                    found = ReadHeldRows(cache.Get(), inst.held, rows);
                if (found) {
                    CapRows(rows, maxRows_.load());
                    Publish(rows);
                    flushPendingSummary(inst, rows, tick);
                    DiffWeChatRows(rows, false, blockOfficial_, inst.states, false);
                    inst.unread = SumWeChatUnread(rows, blockOfficial_);
                    inst.baseline = true;
                    inst.reading = anyReading = true;
                    { std::lock_guard lock(readMu_); lastReadByPid_[pid] = tick; }
                    inst.state = 2;
                }
                totalUnread += inst.unread;
                continue;
            }

            inst.lastRead = tick;
            std::vector<std::pair<std::wstring, WeChatRow>> rows;
            bool anyHung = false;
            bool found = ReadLiveWindows(uia.Get(), cells.Get(), cache.Get(), pid, rows, inst.held, inst.lastMain, anyHung);
            bool fromHeld = false;
            if (!found && !anyHung && !inst.held.empty()) {
                found = fromHeld = ReadHeldRows(cache.Get(), inst.held, rows);
                if (found && inst.state != 3)
                    Log(L"wechat: pid %lu 窗口已隐藏，读取持有的 %zu 个会话", pid, inst.held.size());
            }
            if (!found && !anyHung) {
                // 候选类名一个都没命中：可能微信又把类名改了。扫一遍 ListItem 认新名字，
                // 认出来就加进条件、下一轮立刻重试（10 秒最多探测一次，别把 UIA 打爆）。
                if (rowClasses.size() < 8 && tick - lastLearn >= 10000) {
                    lastLearn = tick;
                    const std::wstring learned = LearnRowClass(uia.Get(), pid, rowClasses);
                    if (!learned.empty()) {
                        rowClasses.push_back(learned);
                        if (SUCCEEDED(MakeRowCondition(uia.Get(), rowClasses, cells.ReleaseAndGetAddressOf()))) {
                            Log(L"uia: 认出新的会话行类名 %s（共 %zu 个候选），重试读取", learned.c_str(), rowClasses.size());
                            SetEvent(wake_);
                        } else {
                            rowClasses.pop_back();
                        }
                    }
                }
                // 积极激活 Qt 无障碍树：微信 4.2 起升级 Qt 后，窗口默认不建树，
                // 必须真收到 WM_GETOBJECT 才建。原先只在状态变化那一瞬间、且 lastMain 非空时
                // 发一次——但树空时 ReadLiveWindow 读不到行，lastMain 根本没被赋值，
                // 于是激活永远不发。现在每轮读不到都尝试，2 秒限流，遍历所有可读主窗口。
                // lastMain 只在读到 >=1 行时才被赋值（见 ReadLiveWindow），树空时它恒为空。
                // 所以不能用它判断"有没有窗口"——明明窗口在、只是 UIA 读不到行，
                // 也会误报"没找到微信主窗口"。现场枚举一次顶层窗口，激活与状态判断共用。
                const std::vector<HWND> readable = WeChatWindows(pid, anyHung);
                if (tick - inst.lastActivate >= 2000) {
                    inst.lastActivate = tick;
                    bool anySent = false;
                    for (HWND h : readable) {
                        if (IsWindowVisible(h))
                            anySent |= ActivateA11y(h);
                    }
                    if (anySent && inst.state != 1)
                        Log(L"uia: pid %lu 读到 0 行，已发 WM_GETOBJECT 激活无障碍树", pid);
                }
                // detail：0=没有可读窗口 1=窗口都隐藏（收在托盘） 2=窗口最小化 3=至少有一个正常显示
                // 注意：IsWindowVisible 对最小化的窗口也返回 TRUE，必须再用 IsIconic 分开，
                // 否则最小化会被报成「窗口在但读不到：微信没暴露列表」，把用户带偏去升级微信。
                int detail = 0;
                HWND probe = nullptr;
                for (HWND h : readable) {
                    if (IsWindowVisible(h) && !IsIconic(h)) {
                        detail = 3;
                        probe = h;
                        break;
                    }
                    probe = probe ? probe : h;
                    if (IsWindowVisible(h))
                        detail = std::max(detail, 2);
                    else
                        detail = std::max(detail, 1);
                }
                const bool detailChanged = inst.state != 1 || inst.stateDetail != detail;
                if (detailChanged) {
                    // 分清四种 0 行：没有窗口、窗口挂起、窗口隐藏/最小化（Qt 不建树）、
                    // 窗口正常显示但 UIA 就是不给内容（加载完丢了节点，或这版没暴露）。
                    if (detail == 1)
                        Log(L"wechat: pid %lu 主窗口是隐藏的（收在托盘），UIA 树没建，会话读取 0 行；"
                            L"把微信窗口显示出来就会自动接上",
                            pid);
                    else if (detail == 2)
                        Log(L"wechat: pid %lu 主窗口已最小化，会话读取 0 行；恢复窗口通常就能接上", pid);
                    else if (detail == 3)
                        Log(L"wechat: pid %lu 窗口正常显示，但会话读到 0 行：可能微信加载完丢了无障碍节点，"
                            L"或该版本没暴露列表；看下一行「0 行概况」里的树后代 / ListItem",
                            pid);
                    else if (anyHung)
                        Log(L"wechat: pid %lu 微信主窗口无响应，会话读取 0 行", pid);
                    else
                        Log(L"wechat: pid %lu 没找到微信主窗口（先打开一次微信再试）", pid);
                    inst.state = 1;
                    inst.stateDetail = detail;
                }
                // 树概况：窗口隐藏时只在状态刚变化那一刻打一次；最小化/正常显示时每 30 秒打一次。
                // 一份日志就能判断是「树空」还是「类名变」，不用再让对方来回试。
                if (probe && (detail >= 2 ? tick - inst.lastStats >= 30000 : detailChanged)) {
                    inst.lastStats = tick;
                    LogTreeStats(uia.Get(), pid, probe);
                }
                inst.reading = false;
                inst.baseline = false;
                if (inst.held.empty()) {
                    inst.states.clear();
                    inst.unread = 0;
                }
                totalUnread += inst.unread;
                continue;
            }

            if (found) {
                CapRows(rows, maxRows_.load());
                Publish(rows);
                flushPendingSummary(inst, rows, tick);
            }
            if (inst.state < 2 || (inst.state == 3 && !fromHeld))
                Log(L"wechat: 读取 pid %lu 会话列表（视图内 %zu 个会话）", pid, rows.size());
            inst.state = fromHeld ? 3 : 2;
            inst.reading = anyReading = true;
            { std::lock_guard lock(readMu_); lastReadByPid_[pid] = tick; }

            // 快照变化即记录：判断"到底有没有读到新消息"的唯一依据。
            {
                std::wstring sig;
                for (const auto& [key, r] : rows) {
                    sig += r.chat;
                    sig += L'|';
                    sig += std::to_wstring(r.unread);
                    sig += L'|';
                    sig += r.summary;
                    sig += L'\n';
                }
                if (sig != inst.signature) {
                    inst.signature = std::move(sig);
                    Log(L"wechat: pid %lu 快照变化 %zu 行 未读 %d", pid, rows.size(), SumWeChatUnread(rows, blockOfficial_));
                }
            }

            // 自查用：记下"因为微信刚在前台、被判定成自己在发消息"的预览变化（10 秒限流一条）。
            if (inst.baseline && !allowSummaryOnly) {
                int previewOnly = 0;
                for (const auto& [k, r] : rows) {
                    auto it = inst.states.find(k);
                    if (it != inst.states.end() && !r.summary.empty() && r.summary != it->second.summary &&
                        r.unread <= it->second.unread)
                        ++previewOnly;
                }
                static ULONGLONG lastQuietLog = 0;
                if (previewOnly > 0 && tick - lastQuietLog >= 10000) {
                    lastQuietLog = tick;
                    Log(L"wechat: 忽略 %d 条预览变化（微信刚在前台，按自己发的处理）", previewOnly);
                }
            }

            // @我 例外需要昵称列表：摘要从普通内容变成「[有人@我] / @昵称」也算新消息，
            // 不受 allowSummaryOnly 限制（免打扰群未读卡 99+ 时只有摘要会变）。
            const bool atMeOn = notifyAtMe_.load();
            std::vector<std::wstring> atMeNames;
            {
                std::lock_guard lock(muteMutex_);
                atMeNames = myNames_;
            }
            for (Notice& ev : DiffWeChatRows(rows, inst.baseline, blockOfficial_, inst.states, true,
                                             inst.baseline ? false : notifyExisting_.load(), notifyMuted_.load(),
                                             allowSummaryOnly, atMeOn, atMeNames, notifyRedPacket_.load())) {
                // 统计口径：只要 UIA 检测到一条新消息（未读上升/@我/红包/首读已存在）就算「收到」，
                // 纯内存原子累加，随后被名单/勿扰/静音屏蔽、或摘要暂缓回填的都算在内。
                // panelFetch 是面板取数那一轮，不是真实到达，不计；读计数由主线程抽取落盘，逐条不写盘。
                if (ev.rose && !panelFetch)
                    received_.fetch_add(1, std::memory_order_relaxed);
                // 面板取数那一轮只更新状态和快照，不弹卡（否则翻面板会把未读消息弹出来）。
                if (!ev.rose || !postCards_ || panelFetch)
                    continue;
                // 来源页「显示通知」勾选没勾的进程：识别照常、状态照常对齐，只是不弹卡。
                if (!ProcNotifyEnabled(inst.exe, pid))
                    continue;
                // 用户点名不显示的会话：状态照样对齐（上面已经写过 states），只是不出卡。
                // 名单判定交给纯函数（wechat_parse::DecideNotifyGate），优先级：
                //   0) 「不显示的会话」绝对屏蔽 —— 超关注/红包/@我 都破不了；
                //      唯一破例 = 开了「触发关键词时提醒」且内容关键词命中；
                //   1) 只显示关注的会话（白名单模式）—— @我 也不放行；
                //   2) 超关注名单 / 内容关键词命中（免打扰会话也提醒）/ 红包特别提醒：可破微信静音；
                //   3) 微信免打扰（notify_muted=0）默认全拦，命中上面几条或 @我 才放行；
                //   4) 有人@我（摘要命中标记或 @我的昵称）。
                {
                    std::lock_guard lock(muteMutex_);
                    const bool quiet = ev.muted && !notifyMuted_.load();
                    const NotifyGate gate =
                        DecideNotifyGate(ev.chat, ev.summary, watch_, mute_, notifyAtMe_.load(),
                                         myNames_.empty() ? std::vector<std::wstring>{} : myNames_, watchOnly_.load(), quiet,
                                         notifyRedPacket_.load(), watchKw_, muteKwNotify_.load());
                    if (gate == NotifyGate::SkipMuted) {
                        Log(L"wechat: 跳过不显示的会话 %s", ev.chat.c_str());
                        continue;
                    }
                    if (gate == NotifyGate::SkipWatchOnly) {
                        Log(L"wechat: 只显示关注的会话，跳过 %s", ev.chat.c_str());
                        continue;
                    }
                    if (gate == NotifyGate::SkipQuiet) {
                        Log(L"wechat: 微信免打扰，跳过 %s / %s", ev.chat.c_str(), ev.summary.c_str());
                        continue;
                    }
                    if (gate == NotifyGate::Notify && SummaryLooksAtMe(ev.summary, myNames_))
                        Log(L"wechat: 摘要命中@我，放行 %s / %s", ev.chat.c_str(), ev.summary.c_str());
                    else if (gate == NotifyGate::Notify && SummaryLooksRedPacket(ev.summary))
                        Log(L"wechat: 红包特别提醒，放行 %s / %s", ev.chat.c_str(), ev.summary.c_str());
                }
                ev.pid = pid;
                ev.exe = inst.exe;
                // 摘要缺失/占位：先暂存，下一轮读到真实摘要再发；同一会话只留一条，避免重复卡。
                if (ev.summary.empty() || ev.summary == L"\u65b0\u6d88\u606f") {
                    const bool alreadyPending = std::ranges::any_of(inst.pending, [&](const PendingNotice& p) {
                        return p.notice.chat == ev.chat;
                    });
                    if (!alreadyPending) {
                        PendingNotice p;
                        p.notice = ev;
                        p.created = tick;
                        if (p.notice.summary.empty())
                            p.notice.summary = L"\u65b0\u6d88\u606f";
                        inst.pending.push_back(std::move(p));
                        Log(L"wechat: 摘要可疑，暂缓回填 %s / %s",
                            ev.chat.c_str(), ev.summary.empty() ? L"(空)" : ev.summary.c_str());
                    }
                    continue;
                }
                emitNotice(ev);
            }
            inst.unread = SumWeChatUnread(rows, blockOfficial_);
            inst.baseline = true;
            totalUnread += inst.unread;
        }

        reading_ = anyReading;
        if (status_)
            status_(totalUnread);

        // 轮询间隔按设置走（规则页「列表获取间隔」）；微信没运行时仍每 4 秒探一次，
        // 好在微信一启动就发现。定时读取关掉时只等事件（闪烁秒读）。
        nextWait = maxState == 1 ? std::min<DWORD>(pollWait, 4000) : pollWait;
        WaitForWake(wake_, nextWait);
    }

    reading_ = false;
    CoUninitialize();
}

std::wstring DumpLiveChats()
{
    ComPtr<IUIAutomation> uia;
    HRESULT hr = CoCreateInstance(__uuidof(CUIAutomation8), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(uia.GetAddressOf()));
    if (FAILED(hr))
        hr = CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(uia.GetAddressOf()));
    if (FAILED(hr))
        return L"UIA 创建失败\n";

    ComPtr<IUIAutomationCondition> cells;
    VARIANT v{};
    v.vt = VT_BSTR;
    v.bstrVal = SysAllocString(L"mmui::ChatSessionCell");
    uia->CreatePropertyCondition(UIA_ClassNamePropertyId, v, cells.GetAddressOf());
    VariantClear(&v);

    ComPtr<IUIAutomationCacheRequest> cache;
    CreateRawCache(uia.Get(),
                   {UIA_AutomationIdPropertyId, UIA_NamePropertyId, UIA_ValueValuePropertyId, UIA_HelpTextPropertyId, UIA_ItemStatusPropertyId},
                   cache, true);

    std::vector<std::pair<DWORD, std::wstring>> procs;
    DiscoverWeChatProcesses(procs);
    std::wstring out = std::format(L"微信进程 {} 个\r\n", procs.size());
    for (const auto& [pid, exe] : procs) {
        std::vector<std::pair<std::wstring, WeChatRow>> rows;
        std::vector<HeldRow> held;
        HWND last = nullptr;
        bool anyHung = false;
        const bool found = ReadLiveWindows(uia.Get(), cells.Get(), cache.Get(), pid, rows, held, last, anyHung);
        out += std::format(L"--- pid {} {} rows={}\r\n", pid, exe, rows.size());
        if (!found)
            out += L"    （列表不可读：窗口未打开或已收进托盘）\r\n";
        for (const auto& [key, r] : rows) {
            out += std::format(L"    chat=[{}] unread={} muted={} official={} collapsed={} summary=[{}]\r\n", r.chat, r.unread, r.muted,
                               r.official, r.collapsed, r.summary);
        }
    }
    return out;
}

std::wstring FindWeChatExe()
{
    std::vector<std::pair<DWORD, std::wstring>> procs;
    DiscoverWeChatProcesses(procs);
    for (const auto& [pid, exe] : procs)
        if (!exe.empty())
            return exe;
    return {};
}

std::vector<WeChatInstanceInfo> DetectWeChatInstances()
{
    std::vector<std::pair<DWORD, std::wstring>> procs;
    DiscoverWeChatProcesses(procs);
    // 每个 pid 收集可见的 QWindowIcon 主窗口；有窗口 = UIA 树可读、双击能弹前台。
    struct Ctx {
        DWORD pid;
        bool found = false;
    };
    std::vector<WeChatInstanceInfo> out;
    for (const auto& [pid, exe] : procs) {
        Ctx ctx{pid, false};
        EnumWindows(
            [](HWND h, LPARAM l) -> BOOL {
                auto* c = reinterpret_cast<Ctx*>(l);
                if (WindowPid(h) != c->pid || !IsWindowVisible(h))
                    return TRUE;
                wchar_t cls[96]{};
                GetClassNameW(h, cls, int(std::size(cls)));
                if (wcsstr(cls, L"QWindowIcon") && GetWindow(h, GW_OWNER) == nullptr) {
                    c->found = true;
                    return FALSE;
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&ctx));
        WeChatInstanceInfo info;
        info.pid = pid;
        info.exe = exe;
        info.hasWindow = ctx.found;
        out.push_back(std::move(info));
    }
    return out;
}

void ActivateWeChat(unsigned long pid)
{
    struct Ctx {
        DWORD pid;
        HWND found;
    } ctx{DWORD(pid), nullptr};
    EnumWindows(
        [](HWND h, LPARAM l) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(l);
            if (WindowPid(h) != c->pid || !IsWindowVisible(h))
                return TRUE;
            wchar_t cls[96]{};
            GetClassNameW(h, cls, int(std::size(cls)));
            if (wcsstr(cls, L"QWindowIcon") && GetWindow(h, GW_OWNER) == nullptr) {
                c->found = h;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    if (!ctx.found)
        return;
    if (IsIconic(ctx.found))
        ShowWindow(ctx.found, SW_RESTORE);
    else
        ShowWindow(ctx.found, SW_SHOW);
    SetForegroundWindow(ctx.found);
    if (GetForegroundWindow() != ctx.found)
        SwitchToThisWindow(ctx.found, TRUE);
}

void LocateWeChatSession(unsigned long pid, const std::wstring& chat, bool independent)
{
    if (chat.empty() || !pid)
        return;
    // 按 pid 找微信主窗口（QWindowIcon、无属主、可见），不信任「前台已经是微信」——
    // ActivateWeChat 的 SetForegroundWindow 是异步的，立即查前台可能还是过渡窗口。
    struct FindCtx {
        DWORD pid;
        HWND found;
    } fctx{DWORD(pid), nullptr};
    EnumWindows(
        [](HWND h, LPARAM l) -> BOOL {
            auto* c = reinterpret_cast<FindCtx*>(l);
            if (WindowPid(h) != c->pid || !IsWindowVisible(h))
                return TRUE;
            wchar_t cls[96]{};
            GetClassNameW(h, cls, int(std::size(cls)));
            if (wcsstr(cls, L"QWindowIcon") && GetWindow(h, GW_OWNER) == nullptr) {
                c->found = h;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&fctx));
    HWND target = fctx.found;
    if (!target)
        return;
    // 轮询等前台切到微信（最多 1 秒）
    for (int i = 0; i < 20; ++i) {
        if (GetForegroundWindow() == target)
            break;
        if (IsIconic(target))
            ShowWindow(target, SW_RESTORE);
        else
            ShowWindow(target, SW_SHOW);
        SetForegroundWindow(target);
        if (GetForegroundWindow() != target)
            SwitchToThisWindow(target, TRUE);
        Sleep(50);
    }
    if (GetForegroundWindow() != target) {
        Log(L"locate: 微信窗口没抢到前台，跳过定位");
        return;
    }
    const HRESULT comInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    struct ComGuard {
        HRESULT hr;
        ~ComGuard()
        {
            if (hr == S_OK)
                CoUninitialize();
        }
    } guard{comInit};

    ComPtr<IUIAutomation> uia;
    if (FAILED(CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(uia.GetAddressOf()))) ||
        !uia)
        return;
    ComPtr<IUIAutomationElement> root;
    if (FAILED(uia->ElementFromHandle(target, root.GetAddressOf())) || !root)
        return;
    VARIANT vt{};
    vt.vt = VT_I4;
    vt.lVal = UIA_ListItemControlTypeId;
    ComPtr<IUIAutomationCondition> cond;
    if (FAILED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vt, cond.GetAddressOf())) || !cond)
        return;
    ComPtr<IUIAutomationElementArray> arr;
    if (FAILED(root->FindAll(TreeScope_Descendants, cond.Get(), arr.GetAddressOf())) || !arr)
        return;
    INT n = 0;
    if (FAILED(arr->get_Length(&n)))
        return;
    // 会话行的 Name 是多行文本（如「王婷\n已置顶\n[动画表情]\n13:34」），精确匹配不中；
    // 按前缀匹配选第一行（消息气泡的 Name 是消息文本，一般不会以会话名开头）。
    ComPtr<IUIAutomationElement> hit;
    std::wstring fullName;
    for (int i = 0; i < n && !hit; ++i) {
        ComPtr<IUIAutomationElement> e;
        if (FAILED(arr->GetElement(i, e.GetAddressOf())) || !e)
            continue;
        VARIANT vn{};
        if (FAILED(e->GetCurrentPropertyValue(UIA_NamePropertyId, &vn)))
            continue;
        const std::wstring nm = (vn.vt == VT_BSTR && vn.bstrVal) ? vn.bstrVal : L"";
        VariantClear(&vn);
        if (!nm.empty() && nm.compare(0, chat.size(), chat) == 0) {
            hit = e; // ComPtr 赋值会 AddRef
            fullName = nm;
        }
    }
    if (!hit) {
        Log(L"locate: 列表 %d 行里找不到以「%s」开头的行（可能不在可见行）", n, chat.c_str());
        return;
    }
    if (independent) {
        // 双击语义：微信不暴露单选（SelectionItem/Invoke 全是空操作），DoDefaultAction 实测 = 双击
        ComPtr<IUIAutomationLegacyIAccessiblePattern> leg;
        if (SUCCEEDED(hit->GetCurrentPattern(UIA_LegacyIAccessiblePatternId,
                                             reinterpret_cast<IUnknown**>(leg.GetAddressOf()))) &&
            leg) {
            const HRESULT hr = leg->DoDefaultAction();
            Log(L"locate: DoDefaultAction(%s) hr=0x%08X", chat.c_str(), unsigned(hr));
        }
        return;
    }
    // 单击语义（默认）：FindAll 元素读过属性后 pattern/rect 全被微信 provider 拒（E_FAIL），
    // 必须用精确 Name 条件 FindFirst 拿新鲜元素，再对行中心 PostMessage 鼠标三连——
    // 不挪真实光标，效果等同真实单击且无双击副作用（2026-12-05 POC 实测）。
    VARIANT vfull{};
    vfull.vt = VT_BSTR;
    vfull.bstrVal = SysAllocStringLen(fullName.c_str(), UINT(fullName.size()));
    ComPtr<IUIAutomationCondition> byName;
    const HRESULT chr =
        vfull.bstrVal ? uia->CreatePropertyCondition(UIA_NamePropertyId, vfull, byName.GetAddressOf()) : E_FAIL;
    VariantClear(&vfull);
    ComPtr<IUIAutomationElement> fresh;
    if (FAILED(chr) || !byName ||
        FAILED(root->FindFirst(TreeScope_Descendants, byName.Get(), fresh.GetAddressOf())) || !fresh) {
        Log(L"locate: 「%s」FindFirst 新鲜行失败，退回只开微信", chat.c_str());
        return;
    }
    RECT rc{};
    if (FAILED(fresh->get_CurrentBoundingRectangle(&rc))) {
        Log(L"locate: 「%s」拿不到行矩形，退回只开微信", chat.c_str());
        return;
    }
    const POINT pt{(rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2};
    POINT cl = pt;
    ScreenToClient(target, &cl);
    const LPARAM lp = MAKELPARAM(cl.x, cl.y);
    PostMessageW(target, WM_MOUSEMOVE, 0, lp);
    Sleep(30);
    PostMessageW(target, WM_LBUTTONDOWN, MK_LBUTTON, lp);
    Sleep(50);
    PostMessageW(target, WM_LBUTTONUP, 0, lp);
    Log(L"locate: 单击选中「%s」 屏幕(%ld,%ld) 客户(%ld,%ld)", chat.c_str(), pt.x, pt.y, cl.x, cl.y);
}

void ActivateWeChatAny()
{
    std::vector<std::pair<DWORD, std::wstring>> procs;
    DiscoverWeChatProcesses(procs);
    for (const auto& p : procs) {
        ActivateWeChat(p.first);
        HWND fg = GetForegroundWindow();
        if (!fg)
            continue;
        wchar_t cls[96]{};
        GetClassNameW(fg, cls, int(std::size(cls)));
        if (wcsstr(cls, L"QWindowIcon"))
            return;
    }
}

// ---------------- 一键诊断（--diag） ----------------
// 目的：别人说「我这儿不弹」，让他双击一次 exe 生成 diag.txt 发回来，
// 就能判断到底卡在运行库、微信版本、窗口类名、UIA 类名还是权限上。
namespace {

std::wstring FileVersionText(const std::wstring& path)
{
    if (path.empty())
        return L"未知";
    DWORD size = GetFileVersionInfoSizeW(path.c_str(), nullptr);
    if (!size)
        return L"未知";
    std::vector<BYTE> buf(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, buf.data()))
        return L"未知";
    VS_FIXEDFILEINFO* info = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(buf.data(), L"\\", reinterpret_cast<void**>(&info), &len) || !info ||
        len < sizeof(VS_FIXEDFILEINFO))
        return L"未知";
    return std::format(L"{}.{}.{}.{}", info->dwFileVersionMS >> 16, info->dwFileVersionMS & 0xFFFF,
                       info->dwFileVersionLS >> 16, info->dwFileVersionLS & 0xFFFF);
}

// 微信 4.x 把真实版本号放在安装目录的子文件夹（如 4.2.1.9），exe 自身的版本资源常为空。
std::wstring VersionFolderOf(const std::wstring& exe)
{
    const size_t at = exe.find_last_of(L"\\/");
    if (at == std::wstring::npos)
        return L"未知";
    const std::wstring dir = exe.substr(0, at);
    WIN32_FIND_DATAW fd{};
    HANDLE f = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE)
        return L"未知";
    std::wstring best;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            continue;
        const std::wstring name = fd.cFileName;
        if (name.empty() || !iswdigit(name[0]))
            continue;
        int dots = 0;
        bool digits = true;
        for (wchar_t c : name) {
            if (c == L'.')
                ++dots;
            else if (!iswdigit(c)) {
                digits = false;
                break;
            }
        }
        if (digits && dots == 3 && name > best)
            best = name;
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    return best.empty() ? L"未知" : best;
}

bool ProcessElevated(DWORD pid)
{
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p)
        return false;
    bool elevated = false;
    HANDLE token = nullptr;
    if (OpenProcessToken(p, TOKEN_QUERY, &token)) {
        TOKEN_ELEVATION e{};
        DWORD n = 0;
        if (GetTokenInformation(token, TokenElevation, &e, sizeof(e), &n))
            elevated = e.TokenIsElevated != 0;
        CloseHandle(token);
    }
    CloseHandle(p);
    return elevated;
}

std::wstring RegRead(const wchar_t* name)
{
    wchar_t buf[256]{};
    DWORD size = sizeof(buf);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", name, RRF_RT_REG_SZ, nullptr,
                     buf, &size) != ERROR_SUCCESS)
        return {};
    return buf;
}

std::wstring WindowsText()
{
    std::wstring out = RegRead(L"ProductName");
    if (out.empty())
        out = L"Windows";
    const std::wstring display = RegRead(L"DisplayVersion");
    const std::wstring build = RegRead(L"CurrentBuildNumber");
    // Win11 的 ProductName 注册表项里还是写着 "Windows 10 Pro"（微软自己没改），
    // 只能看 build 号：≥22000 就是 Win11，别让诊断报告把系统写错。
    if (!build.empty() && _wtoi(build.c_str()) >= 22000 && out.rfind(L"Windows 10", 0) == 0)
        out = L"Windows 11" + out.substr(wcslen(L"Windows 10"));
    if (!display.empty())
        out += L" " + display;
    if (!build.empty())
        out += L" build " + build;
    out += L" · 64 位";
    return out;
}

std::wstring OnOneLine(const std::wstring& s);

// ---- 诊断用：把主窗口的无障碍树摸个大概 ----
// 目的：区分「树是空的」（窗口隐藏/provider 没建树）和「树很大但没有会话行」（结构/类名变了）。
// 这两者处理方式完全不同，只报「命中 0」分不出来。
const wchar_t* ControlTypeName(int t)
{    switch (t) {
    case UIA_ButtonControlTypeId: return L"Button";
    case UIA_EditControlTypeId: return L"Edit";
    case UIA_ListControlTypeId: return L"List";
    case UIA_ListItemControlTypeId: return L"ListItem";
    case UIA_PaneControlTypeId: return L"Pane";
    case UIA_CustomControlTypeId: return L"Custom";
    case UIA_DocumentControlTypeId: return L"Document";
    case UIA_TextControlTypeId: return L"Text";
    case UIA_ImageControlTypeId: return L"Image";
    case UIA_GroupControlTypeId: return L"Group";
    case UIA_ToolBarControlTypeId: return L"ToolBar";
    case UIA_TabControlTypeId: return L"Tab";
    case UIA_TabItemControlTypeId: return L"TabItem";
    case UIA_TreeControlTypeId: return L"Tree";
    case UIA_TreeItemControlTypeId: return L"TreeItem";
    case UIA_ScrollBarControlTypeId: return L"ScrollBar";
    case UIA_WindowControlTypeId: return L"Window";
    case UIA_HyperlinkControlTypeId: return L"Hyperlink";
    case UIA_CheckBoxControlTypeId: return L"CheckBox";
    case UIA_ComboBoxControlTypeId: return L"ComboBox";
    case UIA_MenuControlTypeId: return L"Menu";
    case UIA_MenuItemControlTypeId: return L"MenuItem";
    case UIA_SplitButtonControlTypeId: return L"SplitButton";
    default: return L"Other";
    }
}

struct TreeStat {
    int total = 0;
    int children = 0;
    int depth = 0;
    std::map<std::wstring, int> byType;
};

void WalkTree(IUIAutomationTreeWalker* walker, IUIAutomationElement* e, int depth, int cap, TreeStat& st)
{
    if (!e || st.total >= cap)
        return;
    ++st.total;
    if (depth > st.depth)
        st.depth = depth;
    CONTROLTYPEID type = 0;
    if (SUCCEEDED(e->get_CurrentControlType(&type)))
        ++st.byType[ControlTypeName(type)];
    ComPtr<IUIAutomationElement> child;
    if (FAILED(walker->GetFirstChildElement(e, child.GetAddressOf())) || !child)
        return;
    while (child && st.total < cap) {
        if (depth == 0)
            ++st.children;
        WalkTree(walker, child.Get(), depth + 1, cap, st);
        ComPtr<IUIAutomationElement> next;
        if (FAILED(walker->GetNextSiblingElement(child.Get(), next.GetAddressOf())) || !next)
            break;
        child = std::move(next);
    }
}

std::wstring TreeOverview(IUIAutomation* uia, HWND h)
{
    std::wstring out;
    ComPtr<IUIAutomationElement> root;
    if (FAILED(uia->ElementFromHandle(h, root.GetAddressOf())) || !root) {
        out += L"    UIA 树：连根元素都拿不到（ElementFromHandle 失败）\r\n";
        return out;
    }
    ComPtr<IUIAutomationTreeWalker> walker;
    if (FAILED(uia->get_RawViewWalker(walker.GetAddressOf())) || !walker)
        return out;
    BSTR cls = nullptr, name = nullptr;
    root->get_CurrentClassName(&cls);
    root->get_CurrentName(&name);
    CONTROLTYPEID rt = 0;
    root->get_CurrentControlType(&rt);
    const std::wstring clsText = (cls && *cls) ? std::wstring(cls) : std::wstring(L"(无类名)");
    const std::wstring nameText = OnOneLine(name ? std::wstring(name) : std::wstring());
    out += std::format(L"    UIA 树根：{} / {} / \"{}\"\r\n", ControlTypeName(rt), clsText, nameText);
    SysFreeString(cls);
    SysFreeString(name);

    TreeStat st;
    WalkTree(walker.Get(), root.Get(), 0, 1200, st);
    out += std::format(L"    直接子节点 {} 个，后代 {} 个{}，最深 {} 层\r\n", st.children, st.total,
                       st.total >= 1200 ? L"（已截断）" : L"", st.depth);
    if (st.total <= 1) {
        out += L"    → 这棵树是空的：微信还没把无障碍树建出来。窗口收在托盘或最小化时就是这样，\r\n"
               L"      把微信窗口显示在桌面上、别最小化，再生成一次报告对比。\r\n";
        return out;
    }
    std::vector<std::pair<int, std::wstring>> rank;
    for (const auto& [k, n] : st.byType)
        rank.emplace_back(n, k);
    std::ranges::sort(rank, [](const auto& a, const auto& b) { return a.first > b.first; });
    out += L"    控件类型分布：";
    int shown = 0;
    for (const auto& [n, k] : rank) {
        if (shown++ >= 8)
            break;
        out += std::format(L"{} {}  ", k, n);
    }
    out += L"\r\n";
    return out;
}

ComPtr<IUIAutomation> CreateUia()
{
    ComPtr<IUIAutomation> uia;
    HRESULT hr = CoCreateInstance(__uuidof(CUIAutomation8), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(uia.GetAddressOf()));
    if (FAILED(hr))
        hr = CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(uia.GetAddressOf()));
    if (FAILED(hr))
        return {};
    ComPtr<IUIAutomation2> options;
    if (SUCCEEDED(uia.As(&options)) && options) {
        options->put_ConnectionTimeout(500);
        options->put_TransactionTimeout(500);
    }
    return uia;
}

int CountRows(IUIAutomation* uia, IUIAutomationCacheRequest* cache, HWND h, const std::wstring& cls)
{
    ComPtr<IUIAutomationCondition> one;
    VARIANT v{};
    v.vt = VT_BSTR;
    v.bstrVal = SysAllocString(cls.c_str());
    const HRESULT hr = uia->CreatePropertyCondition(UIA_ClassNamePropertyId, v, one.GetAddressOf());
    VariantClear(&v);
    if (FAILED(hr))
        return -1;
    ComPtr<IUIAutomationElement> root;
    ComPtr<IUIAutomationElementArray> all;
    if (FAILED(uia->ElementFromHandle(h, root.GetAddressOf())) || !root ||
        FAILED(root->FindAllBuildCache(TreeScope_Descendants, one.Get(), cache, all.GetAddressOf())) || !all)
        return -1;
    int n = 0;
    all->get_Length(&n);
    return n;
}

// 诊断用：某个 HWND 的元素后代数与 ListItem 数（-1 = 拿不到元素）
void CountOfHwnd(IUIAutomation* uia, HWND h, int& descendants, int& items)
{
    descendants = -1;
    items = -1;
    if (!uia || !h)
        return;
    ComPtr<IUIAutomationElement> root;
    if (FAILED(uia->ElementFromHandle(h, root.GetAddressOf())) || !root)
        return;
    ComPtr<IUIAutomationCondition> all;
    ComPtr<IUIAutomationElementArray> arr;
    if (SUCCEEDED(uia->CreateTrueCondition(all.GetAddressOf())) && all &&
        SUCCEEDED(root->FindAll(TreeScope_Descendants, all.Get(), arr.GetAddressOf())) && arr) {
        int n = 0;
        if (SUCCEEDED(arr->get_Length(&n)))
            descendants = n;
    }
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_I4;
    v.lVal = UIA_ListItemControlTypeId;
    ComPtr<IUIAutomationCondition> byType;
    if (SUCCEEDED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, v, byType.GetAddressOf())) && byType) {
        arr.Reset();
        if (SUCCEEDED(root->FindAll(TreeScope_Descendants, byType.Get(), arr.GetAddressOf())) && arr) {
            int n = 0;
            if (SUCCEEDED(arr->get_Length(&n)))
                items = n;
        }
    }
}

// 诊断用：主窗口 + 所有子窗口逐个报后代数 / ListItem，看会话列表到底挂在哪个 HWND 上。
// 要排除的可能：微信把会话列表放进了子窗口或另一个顶层窗口，我们只挂了主窗口，
// 于是永远读到空树——这种修法比强行触发重绘干净得多，值得先验一次。
std::wstring DumpHwndTree(IUIAutomation* uia, HWND target)
{
    struct Row {
        HWND h;
        int depth;
    };
    std::vector<Row> list{{target, 0}};
    struct Ctx {
        std::vector<Row>* out;
        HWND root;
        int over;
    } ctx{&list, target, 0};
    EnumChildWindows(
        target,
        [](HWND h, LPARAM l) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(l);
            if (c->out->size() >= 24) {
                ++c->over;
                return TRUE;
            }
            c->out->push_back({h, GetParent(h) == c->root ? 1 : 2});
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    std::wstring out = L"  主窗口 + 子窗口逐个探测（-1 = 拿不到元素）：\r\n";
    int bestD = -2, selfD = -1;
    HWND bestH = nullptr;
    for (const Row& r : list) {
        wchar_t cls[128] = {};
        GetClassNameW(r.h, cls, 128);
        wchar_t title[128] = {};
        GetWindowTextW(r.h, title, 128);
        std::wstring flat = title;
        for (wchar_t& c : flat)
            if (c == L'\r' || c == L'\n')
                c = L' ';
        RECT rc{};
        GetWindowRect(r.h, &rc);
        int d = -1, it = -1;
        CountOfHwnd(uia, r.h, d, it);
        if (r.depth == 0)
            selfD = d;
        if (d > bestD) {
            bestD = d;
            bestH = r.h;
        }
        const wchar_t* tag = r.depth == 0 ? L"[主]" : (r.depth == 1 ? L"[子]" : L"[孙]");
        out += std::format(L"    {} 类名={} 标题=\"{}\" 可见={} 尺寸={}x{} → 后代 {} / ListItem {}\r\n", tag, cls, flat,
                           int(IsWindowVisible(r.h) != 0), int(rc.right - rc.left), int(rc.bottom - rc.top), d, it);
    }
    if (ctx.over > 0)
        out += std::format(L"    （还有 {} 个子窗口未列出）\r\n", ctx.over);
    if (bestH && bestH != target)
        out += std::format(L"  → 后代最多的是子窗口 0x{:X}（{} 个），主窗口只有 {} 个："
                           L"列表可能在我们没挂的那个窗口上\r\n",
                           (unsigned)(ULONG_PTR)bestH, bestD, selfD);
    else
        out += L"  → 主窗口就是后代最多的那个：列表没被拆到别的 HWND 上\r\n";
    return out;
}

// 诊断用：一次「重布局试探」。微信把会话行的无障碍节点丢掉之后，只有让 Qt Quick
// 重新布局 / 重建 delegate 才可能找回来。这里把窗口尺寸 +1px 再复原，看能不能读到行。
// 只试一次；最小化跳过，最大化也跳过（改尺寸会把最大化状态弄丢，得让用户自己拉一下窗口）。
std::wstring ProbeRelayout(IUIAutomation* uia, HWND target)
{
    if (!uia || !target)
        return L"";
    if (IsIconic(target))
        return L"  · 重布局试探：窗口已最小化，跳过\r\n";
    if (IsZoomed(target))
        return L"  · 重布局试探：窗口最大化，跳过（先把窗口拉小一点再生成一次报告）\r\n";
    RECT r{};
    if (!GetWindowRect(target, &r))
        return L"  · 重布局试探：拿不到窗口尺寸，跳过\r\n";
    const int w = r.right - r.left, h = r.bottom - r.top;
    int d0 = -1, i0 = -1;
    CountOfHwnd(uia, target, d0, i0);
    SetWindowPos(target, nullptr, 0, 0, w + 1, h, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    Sleep(200);
    SetWindowPos(target, nullptr, 0, 0, w, h, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    Sleep(420);
    ActivateA11y(target, 1);
    Sleep(250);
    int d1 = -1, i1 = -1;
    CountOfHwnd(uia, target, d1, i1);
    std::wstring out = std::format(
        L"  · 重布局试探：窗口 {}x{} → 宽 +1px 再复原 → 后代 {}→{} / ListItem {}→{}\r\n", w, h, d0, d1, i0, i1);
    if (d0 > 4)
        out += L"    → 窗口本来就正常（树不空），抖动无影响——这台机器没这个问题\r\n";
    else if (d1 > d0 || i1 > i0)
        out += L"    → 抖动能把树找回来：说明「重建 delegate」有效，值得做成自动重试\r\n";
    else
        out += L"    → 抖动也救不回：根因不是 delegate 缓存，得换路子（或只用托盘闪烁兜底）\r\n";
    return out;
}

struct WinRow {
    HWND h;
    std::wstring cls;
    std::wstring title;
    bool visible;
    bool owned;
    bool hung;
    bool readable;
};

std::vector<WinRow> TopWindows(DWORD pid)
{
    struct Ctx {
        DWORD pid;
        std::vector<WinRow> rows;
    } ctx{pid, {}};
    EnumWindows(
        [](HWND h, LPARAM l) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(l);
            DWORD wpid = 0;
            GetWindowThreadProcessId(h, &wpid);
            if (wpid != c->pid)
                return TRUE;
            wchar_t cls[128]{}, title[256]{};
            GetClassNameW(h, cls, int(std::size(cls)));
            GetWindowTextW(h, title, int(std::size(title)));
            bool hung = false;
            const bool readable = ShouldReadWindow(h, c->pid, &hung);
            c->rows.push_back({h, cls, title, IsWindowVisible(h) != 0, GetWindow(h, GW_OWNER) != nullptr, hung, readable});
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    return ctx.rows;
}

std::wstring OnOneLine(const std::wstring& s)
{
    std::wstring out = s;
    for (wchar_t& c : out)
        if (c == L'\r' || c == L'\n' || c == L'\t')
            c = L' ';
    return out;
}

} // namespace

std::wstring BuildDiagnostics()
{
    std::wstring out;
    wchar_t self[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, self, DWORD(std::size(self)));

    out += L"WeChatNotify 诊断报告\r\n";
    out += L"（里面有会话名和消息摘要，发给别人前自己过一眼）\r\n\r\n";
    out += std::format(L"程序      {}\r\n", self);
    std::wstring selfVersion = FileVersionText(self);
    if (selfVersion == L"未知")
        selfVersion = std::wstring(WCN_VERSION_WSTR) + L"（版本资源读不到，按编译期）";
    out += std::format(L"程序版本  {}\r\n", selfVersion);
    const bool appElevated = ProcessElevated(GetCurrentProcessId());
    out += std::format(L"程序权限  {}\r\n", appElevated ? L"管理员" : L"普通");
    out += std::format(L"系统      {}\r\n", WindowsText());
    out += std::format(L"DPI       {}\r\n", GetDpiForSystem());

    std::vector<std::pair<DWORD, std::wstring>> procs;
    DiscoverWeChatProcesses(procs);
    out += std::format(L"\r\n微信进程 {} 个\r\n", procs.size());
    if (procs.empty())
        out += L"  没找到 Weixin.exe / WeChat.exe：微信没开，或者用的不是 Windows 版微信。\r\n";

    const ComPtr<IUIAutomation> uia = CreateUia();
    ComPtr<IUIAutomationCacheRequest> cache;
    if (uia)
        CreateRawCache(uia.Get(),
                       {UIA_ClassNamePropertyId, UIA_NamePropertyId, UIA_AutomationIdPropertyId, UIA_ValueValuePropertyId,
                        UIA_HelpTextPropertyId, UIA_ItemStatusPropertyId},
                       cache, true);
    else
        out += L"\r\nUI Automation 创建失败（系统组件异常，这个必须先解决）。\r\n";

    for (const auto& [pid, exe] : procs) {
        out += std::format(L"\r\n- pid {} {}\r\n", pid, exe.empty() ? L"(路径不可读)" : exe);
        out += std::format(L"  微信版本 {}（安装目录 {}）\r\n", FileVersionText(exe), VersionFolderOf(exe));
        const bool chatElevated = ProcessElevated(pid);
        out += std::format(L"  进程权限 {}\r\n", chatElevated ? L"管理员" : L"普通");
        if (chatElevated && !appElevated)
            out += L"  → 微信是管理员、本程序是普通权限：UIPI 会让 UIA 读不到，必须同权限运行。\r\n";

        const std::vector<WinRow> wins = TopWindows(pid);
        out += std::format(L"  顶层窗口 {} 个\r\n", wins.size());
        HWND target = nullptr;
        // 可读窗口可能有好几个（「微信」「Weixin」「图片和视频」预览窗都是 QWindowIcon）。
        // 以前取第一个，结果统计打到预览窗上，报告里全是 0 命中，看着像微信不曝光。
        int targetScore = -1;
        for (const WinRow& w : wins) {
            if (!w.readable)
                continue;
            int score = w.visible ? 10 : 0;
            if (w.title == L"微信" || _wcsicmp(w.title.c_str(), L"Weixin") == 0)
                score += 100;
            if (score > targetScore) {
                targetScore = score;
                target = w.h;
            }
        }
        int shownWins = 0, hiddenWins = 0;
        for (const WinRow& w : wins) {
            // 输入法/更新器那种不可见辅助窗口一大堆，只列可见的和判定为可读的。
            if (!w.visible && !w.readable) {
                ++hiddenWins;
                continue;
            }
            if (shownWins++ >= 12) {
                ++hiddenWins;
                continue;
            }
            out += std::format(L"    [{}] 类名={} 标题=\"{}\" 可见={} 有owner={} 挂起={} hwnd=0x{:X}\r\n",
                               w.readable ? L"可读" : L"非目标", w.cls, OnOneLine(w.title), int(w.visible), int(w.owned),
                               int(w.hung), reinterpret_cast<uintptr_t>(w.h));
        }
        if (hiddenWins > 0)
            out += std::format(L"    （还有 {} 个不可见的辅助窗口未列出）\r\n", hiddenWins);
        if (!target) {
            out += L"  → 没有可读窗口：微信主窗口没打开（只在托盘），或窗口类名不再含 QWindowIcon。\r\n";
            continue;
        }
        if (!uia || !cache)
            continue;

        RECT wr{};
        GetWindowRect(target, &wr);
        wchar_t ttitle[128]{};
        GetWindowTextW(target, ttitle, int(std::size(ttitle)));
        out += std::format(L"  目标窗口 \"{}\" 可见={} 最小化={} 在前台={} 尺寸={}x{}\r\n",
                           OnOneLine(ttitle), int(IsWindowVisible(target) != 0), int(IsIconic(target) != 0),
                           int(GetForegroundWindow() == target), int(wr.right - wr.left), int(wr.bottom - wr.top));
        // 诊断前先激活：Qt 窗口要真收到 WM_GETOBJECT 才建无障碍树。
        // 以前诊断直接读，读到的是未激活的空树，会把"能修的激活问题"误判成"微信不支持"。
        const bool a11ySent = ActivateA11y(target, 5);
        Sleep(300); // 最后一轮发完，留时间让 Qt 把树建出来
        out += std::format(L"  无障碍树：已发 WM_GETOBJECT 激活（{}），稍候再读\r\n",
                           a11ySent ? L"送达" : L"窗口未响应");
        out += TreeOverview(uia.Get(), target);

        out += L"  UIA 会话行（每个候选类名单独统计）\r\n";
        int best = 0;
        std::wstring bestCls;
        for (const wchar_t* cls : kRowClassCandidates) {
            const int n = CountRows(uia.Get(), cache.Get(), target, cls);
            out += std::format(L"    {:<24} 命中 {} 个\r\n", cls, n < 0 ? std::wstring(L"查询失败") : std::to_wstring(n));
            if (n > best) {
                best = n;
                bestCls = cls;
            }
        }

        // 候选全落空时，把 ListItem 的类名分布打出来——新类名一眼就能看到。
        bool anyHung = false;
        const std::vector<ListItemSample> items = CollectListItems(uia.Get(), pid, 2000, anyHung);
        if (items.empty()) {
            out += L"  → 一个 ListItem 都没有：UIA 树读不到（权限/微信未暴露），不是类名问题。\r\n";
        } else if (best == 0) {
            std::map<std::wstring, int> count;
            std::map<std::wstring, int> like;
            for (const ListItemSample& it : items) {
                ++count[it.cls];
                if (LooksLikeSessionRow(it.name))
                    ++like[it.cls];
            }
            out += L"  → 候选类名全没命中，ListItem 类名分布（次数 / 像会话行的条数）：\r\n";
            int shown = 0;
            for (const auto& [cls, n] : count) {
                if (shown++ >= 10)
                    break;
                out += std::format(L"      {:<44} {} / {}\r\n", cls, n, like[cls]);
            }
            // 诊断 A：候选类名命中 0 时，把 ListItem 原文也打出来。
            // 只看 CollectListItems 已抓到的 Name，不额外遍历 UIA 子树，避免把诊断做卡。
            out += L"  → ListItem 原文样例（前 8 条，换行折叠为 |）：\r\n";
            int shownRaw = 0;
            for (const ListItemSample& it : items) {
                if (shownRaw++ >= 8)
                    break;
                const WeChatRow parsed = ParseWeChatRow(it.name, {}, {});
                out += std::format(L"      [{}] cls={} raw={}\r\n", shownRaw - 1, OnOneLine(it.cls), OnOneLine(it.name));
                out += std::format(L"           解析: chat={} unread={} summary={}\r\n",
                                   parsed.chat.empty() ? L"(空)" : OnOneLine(parsed.chat), parsed.unread,
                                   OnOneLine(parsed.summary));
            }
        }

        // 读不到行时再做两件事：① 把主窗口和所有子窗口逐个探一遍，排除「列表在别的 HWND 上」；
        // ② 抖一下窗口尺寸，验证「重建 delegate 能不能把树找回来」。两个结论都直接决定下一步怎么修。
        if (best == 0 && IsWindowVisible(target) && !IsIconic(target)) {
            out += DumpHwndTree(uia.Get(), target);
            out += ProbeRelayout(uia.Get(), target);
        }

        if (best > 0) {
            out += std::format(L"  → 使用类名 {}，读到 {} 行，前 20 行 raw 原文与解析：\r\n", bestCls, best);
            ComPtr<IUIAutomationCondition> one;
            VARIANT v{};
            v.vt = VT_BSTR;
            v.bstrVal = SysAllocString(bestCls.c_str());
            if (SUCCEEDED(uia->CreatePropertyCondition(UIA_ClassNamePropertyId, v, one.GetAddressOf()))) {
                ComPtr<IUIAutomationElement> root;
                ComPtr<IUIAutomationElementArray> all;
                if (SUCCEEDED(uia->ElementFromHandle(target, root.GetAddressOf())) && root &&
                    SUCCEEDED(root->FindAllBuildCache(TreeScope_Descendants, one.Get(), cache.Get(), all.GetAddressOf())) && all) {
                    int n = 0;
                    all->get_Length(&n);
                    for (int i = 0; i < n && i < 20; ++i) {
                        ComPtr<IUIAutomationElement> e;
                        if (FAILED(all->GetElement(i, e.GetAddressOf())) || !e)
                            continue;
                        BSTR name = nullptr, status = nullptr;
                        e->get_CachedName(&name);
                        e->get_CachedItemStatus(&status);
                        const std::wstring raw = name ? name : L"";
                        const WeChatRow r = ParseWeChatRow(raw, {}, status ? status : L"");
                        const bool suspicious = r.summary.empty() || r.summary == L"\u65b0\u6d88\u606f";
                        out += std::format(L"      [{}] raw={}\r\n", i, OnOneLine(raw));
                        out += std::format(L"         解析: chat={} unread={} muted={} summary={}{}\r\n",
                                           r.chat.empty() ? L"(空)" : OnOneLine(r.chat), r.unread, int(r.muted),
                                           OnOneLine(r.summary), suspicious ? L"  <<< 摘要缺失/占位" : L"");
                        SysFreeString(name);
                        SysFreeString(status);
                    }
                }
            }
            VariantClear(&v);
        }
    }

    out += L"\r\n判定提示：\r\n";
    out += L"  · 程序都打不开 / 报缺 DLL        → 分发时运行库问题（v1.2.1 起已静态链接，不该再出现）\r\n";
    out += L"  · 微信进程 0 个                   → 微信没开，或用的不是 Windows 微信\r\n";
    out += L"  · 没有可读窗口                    → 主窗口收在托盘，先点开一次微信\r\n";
    out += L"  · 树概览「后代 1 个」              → UIA 树是空的：微信窗口隐藏/最小化时不建树，显示出来再生成\r\n";
    out += L"  · 树很大但 ListItem 0 个          → 微信这版换了控件类型，把「控件类型分布」那行发回来\r\n";
    out += L"  · 候选类名命中 0、ListItem 也很少 → 权限（微信管理员/程序普通）或 provider 未暴露；\r\n"
           L"    若树只有 Window/Pane 几个节点：托盘右键开「无障碍兼容模式」并重启微信一次\r\n";
    out += L"  · 命中 0 但有大量 ListItem        → 微信改了类名，把「类名分布」那几行发回来\r\n";
    out += L"  · 子窗口探测里某个子窗口后代很多  → 列表在别的 HWND 上、我们挂错了窗口，把那一行发回来\r\n";
    out += L"  · 重布局试探「后代变多」          → 抖窗口能把树找回来，可以做成自动重建\r\n";
    out += L"  · 重布局试探「没变化」            → 抖也救不回，这条路不通，只剩托盘闪烁兜底\r\n";
    out += L"  · 读到行但 unread 全 0            → 未读文本格式变了，把「前 5 行原文」发回来\r\n";
    return out;
}

} // namespace wcn
