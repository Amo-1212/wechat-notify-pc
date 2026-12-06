// UIA 选中微信会话的可行性测试工具。
// 用法：uia_sel.exe [会话名子串]
//   无参 = 列出所有微信主窗口的会话行名字，然后选中第 1 行；
//   带参 = 选中名字含该子串的行。
// 步骤：枚举 QWindowIcon 主窗口 → UIA 找 ListItem → 打印名字/支持的模式 →
//       依次试 SelectionItem.Select / Invoke.Invoke / LegacyIAccessible.DoDefaultAction
//       → 500ms 后重新枚举各行 IsSelected 验证是否选中成功。
#include <windows.h>
#include <uiautomation.h>
#include <tlhelp32.h>
#include <cstdio>
#include <string>
#include <vector>
#include <memory>

template <typename T>
struct ComPtr {
    T* p = nullptr;
    T** operator&() { return &p; }
    T* operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
    ~ComPtr() { if (p) p->Release(); }
};

struct Row {
    std::wstring name;
    bool selected = false;
    bool hasSel = false, hasInvoke = false, hasLegacy = false, hasScroll = false;
    ComPtr<IUIAutomationElement> el;
};

static std::wstring Prop(IUIAutomationElement* e, UINT id)
{
    VARIANT v{};
    if (FAILED(e->GetCurrentPropertyValue(id, &v)))
        return L"";
    std::wstring out;
    if (v.vt == VT_BSTR && v.bstrVal)
        out = v.bstrVal;
    else if (v.vt == VT_BOOL)
        out = v.boolVal ? L"1" : L"0";
    VariantClear(&v);
    return out;
}

static bool HasPattern(IUIAutomationElement* e, UINT pid)
{
    IUnknown* unk = nullptr;
    if (FAILED(e->GetCurrentPattern(pid, &unk)) || !unk)
        return false;
    unk->Release();
    return true;
}


static std::string g_log;
static void Out(const wchar_t* fmt, ...)
{
    wchar_t buf[1024]{};
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, _TRUNCATE, fmt, ap);
    va_end(ap);
    const int n = WideCharToMultiByte(CP_UTF8, 0, buf, -1, nullptr, 0, nullptr, nullptr);
    std::vector<char> b(static_cast<size_t>(n));
    WideCharToMultiByte(CP_UTF8, 0, buf, -1, b.data(), n, nullptr, nullptr);
    g_log += b.data();
    FILE* f = nullptr;
    _wfopen_s(&f, L"uia_sel_out.txt", L"ab");
    if (f) { fwrite(b.data(), 1, strlen(b.data()), f); fclose(f); }
}

int wmain(int argc, wchar_t** argv)
{
    const std::wstring arg1 = argc >= 2 ? argv[1] : L"";
    // "invoke:名字" = 只对该行调 Invoke.Invoke()（不点鼠标）；否则真实鼠标单击
    const bool invokeOnly = arg1.rfind(L"invoke:", 0) == 0;
    const bool legacyOnly = arg1.rfind(L"legacy:", 0) == 0;
    const bool selinvOnly = arg1.rfind(L"selinv:", 0) == 0;
    const std::wstring want = (invokeOnly || legacyOnly || selinvOnly) ? arg1.substr(arg1.find(L':') + 1) : arg1;
    FILE* ft = nullptr;
    _wfopen_s(&ft, L"uia_sel_out.txt", L"wb");
    if (ft) fclose(ft); // 清空旧日志
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ComPtr<IUIAutomation> uia;
    if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IUIAutomation, (void**)&uia.p))) {
        Out(L"CoCreateInstance CUIAutomation 失败\n");
        return 1;
    }

    // 找微信主窗口
    std::vector<HWND> wins;
    EnumWindows(
        [](HWND h, LPARAM l) -> BOOL {
            if (!IsWindowVisible(h) || GetWindow(h, GW_OWNER))
                return TRUE;
            wchar_t cls[96]{};
            GetClassNameW(h, cls, 96);
            if (wcsstr(cls, L"QWindowIcon"))
                reinterpret_cast<std::vector<HWND>*>(l)->push_back(h);
            return TRUE;
        },
        (LPARAM)&wins);
    Out(L"微信主窗口数：%zu\n", wins.size());
    if (wins.empty())
        return 1;

    VARIANT vt{};
    vt.vt = VT_I4;
    vt.lVal = UIA_ListItemControlTypeId;
    ComPtr<IUIAutomationCondition> byType;
    if (FAILED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vt, &byType.p)))
        return 1;

    for (HWND w : wins) {
        // 先把微信拉到前台（点击落点按屏幕坐标，必须保证点的是微信）
        if (IsIconic(w))
            ShowWindow(w, SW_RESTORE);
        else
            ShowWindow(w, SW_SHOW);
        SetForegroundWindow(w);
        if (GetForegroundWindow() != w)
            SwitchToThisWindow(w, TRUE);
        Sleep(400);
        ComPtr<IUIAutomationElement> root;
        if (FAILED(uia->ElementFromHandle(w, &root.p)))
            continue;
        ComPtr<IUIAutomationElementArray> arr;
        if (FAILED(root->FindAll(TreeScope_Descendants, byType.p, &arr.p)) || !arr)
            continue;
        INT n = 0; if (FAILED(arr.p->get_Length(&n))) continue;
        Out(L"\n== 窗口 %p：ListItem %d 个 ==\n", w, n);
        std::vector<Row> rows;
        for (int i = 0; i < n; ++i) {
            try {
                ComPtr<IUIAutomationElement> e;
                if (FAILED(arr.p->GetElement(i, &e.p)) || !e)
                    continue;
                Row r;
                r.name = Prop(e.p, UIA_NamePropertyId);
                r.selected = Prop(e.p, UIA_SelectionItemIsSelectedPropertyId) == L"1";
                r.hasSel = HasPattern(e.p, UIA_SelectionItemPatternId);
                r.hasInvoke = HasPattern(e.p, UIA_InvokePatternId);
                r.hasLegacy = HasPattern(e.p, UIA_LegacyIAccessiblePatternId);
                r.hasScroll = HasPattern(e.p, UIA_ScrollItemPatternId);
                r.el.p = e.p;
                e.p->AddRef();
                rows.push_back(std::move(r));
            } catch (...) {
                Out(L"  [%d] 枚举异常（元素销毁竞态）\n", i);
            }
        }
        // 打印前 12 行概况
        for (size_t i = 0; i < rows.size() && i < 12; ++i) {
            Row& r = rows[i];
            Out(L"  [%2zu] sel=%d 模式(sel/%d inv/%d leg/%d scroll/%d) %s\n", i, r.selected ? 1 : 0,
                    r.hasSel, r.hasInvoke, r.hasLegacy, r.hasScroll,
                    r.name.empty() ? L"(无名)" : r.name.c_str());
        }
        if (rows.empty())
            continue;
        // 选目标行
        size_t target = rows.size();
        if (!want.empty()) {
            for (size_t i = 0; i < rows.size(); ++i)
                if (rows[i].name.find(want) != std::wstring::npos) {
                    target = i;
                    break;
                }
            if (target == rows.size()) {
                Out(L"  找不到名字含「%s」的行（可能不在可见行里）\n", want.c_str());
                continue;
            }
        } else {
            target = 0;
        }
        Out(L"  → 目标 [%zu]「%s」，尝试选中\n", target, rows[target].name.c_str());

        // 选中动作：invoke: 前缀 = 只调 Invoke.Invoke()（按名重找新鲜元素）；
        // 否则真实鼠标单击（单击=切换会话；双击会弹出独立会话窗口，UIA Invoke/DoDefaultAction
        // 实测等价于双击，不能用）。
        bool done = false;
        if (invokeOnly) {
            VARIANT vt2{}; vt2.vt = VT_BSTR;
            const std::wstring nm = rows[target].name;
            vt2.bstrVal = SysAllocStringLen(nm.c_str(), UINT(nm.size()));
            ComPtr<IUIAutomationCondition> byName;
            if (SUCCEEDED(uia->CreatePropertyCondition(UIA_NamePropertyId, vt2, &byName.p)) && byName) {
                VariantClear(&vt2);
                ComPtr<IUIAutomationElement> hit;
                if (SUCCEEDED(root->FindFirst(TreeScope_Descendants, byName.p, &hit.p)) && hit) {
                    try {
                        ComPtr<IUIAutomationInvokePattern> inv;
                        const HRESULT ghr = hit.p->GetCurrentPattern(UIA_InvokePatternId, (IUnknown**)&inv.p);
                        if (SUCCEEDED(ghr) && inv) {
                            const HRESULT hr = inv->Invoke();
                            Out(L"  Invoke.Invoke() hr=0x%08X\n", (unsigned)hr);
                            done = SUCCEEDED(hr);
                        } else {
                            Out(L"  Invoke.GetCurrentPattern 失败 hr=0x%08X\n", (unsigned)ghr);
                        }
                    } catch (...) { Out(L"  Invoke 调用异常\n"); }
                } else {
                    Out(L"  按名重找元素失败\n");
                }
            }
        } else if (selinvOnly) {
            VARIANT vt2{}; vt2.vt = VT_BSTR;
            const std::wstring nm = rows[target].name;
            vt2.bstrVal = SysAllocStringLen(nm.c_str(), UINT(nm.size()));
            ComPtr<IUIAutomationCondition> byName;
            if (SUCCEEDED(uia->CreatePropertyCondition(UIA_NamePropertyId, vt2, &byName.p)) && byName) {
                VariantClear(&vt2);
                ComPtr<IUIAutomationElement> hit;
                if (SUCCEEDED(root->FindFirst(TreeScope_Descendants, byName.p, &hit.p)) && hit) {
                    try {
                        ComPtr<IUIAutomationSelectionItemPattern> sel;
                        const HRESULT sghr = hit.p->GetCurrentPattern(UIA_SelectionItemPatternId, (IUnknown**)&sel.p);
                        if (SUCCEEDED(sghr) && sel) {
                            const HRESULT shr = sel->Select();
                            Out(L"  SelectionItem.Select() hr=0x%08X\n", (unsigned)shr);
                            if (SUCCEEDED(shr)) done = true;
                        } else {
                            Out(L"  SelectionItem.GetCurrentPattern 失败 hr=0x%08X\n", (unsigned)sghr);
                        }
                        ComPtr<IUIAutomationInvokePattern> inv;
                        const HRESULT ighr = hit.p->GetCurrentPattern(UIA_InvokePatternId, (IUnknown**)&inv.p);
                        if (SUCCEEDED(ighr) && inv) {
                            const HRESULT ihr = inv->Invoke();
                            Out(L"  Invoke.Invoke() hr=0x%08X\n", (unsigned)ihr);
                            if (SUCCEEDED(ihr)) done = true;
                        } else {
                            Out(L"  Invoke.GetCurrentPattern 失败 hr=0x%08X\n", (unsigned)ighr);
                        }
                    } catch (...) { Out(L"  调用异常\n"); }
                } else {
                    Out(L"  按名重找元素失败\n");
                }
            }
        } else if (legacyOnly) {
            VARIANT vt2{}; vt2.vt = VT_BSTR;
            const std::wstring nm = rows[target].name;
            vt2.bstrVal = SysAllocStringLen(nm.c_str(), UINT(nm.size()));
            ComPtr<IUIAutomationCondition> byName;
            if (SUCCEEDED(uia->CreatePropertyCondition(UIA_NamePropertyId, vt2, &byName.p)) && byName) {
                VariantClear(&vt2);
                ComPtr<IUIAutomationElement> hit;
                if (SUCCEEDED(root->FindFirst(TreeScope_Descendants, byName.p, &hit.p)) && hit) {
                    try {
                        ComPtr<IUIAutomationLegacyIAccessiblePattern> leg;
                        const HRESULT ghr = hit.p->GetCurrentPattern(UIA_LegacyIAccessiblePatternId, (IUnknown**)&leg.p);
                        if (SUCCEEDED(ghr) && leg) {
                            const HRESULT hr = leg->DoDefaultAction();
                            Out(L"  LegacyIAccessible.DoDefaultAction() hr=0x%08X\n", (unsigned)hr);
                            done = SUCCEEDED(hr);
                        } else {
                            Out(L"  Legacy.GetCurrentPattern 失败 hr=0x%08X\n", (unsigned)ghr);
                        }
                    } catch (...) { Out(L"  Legacy 调用异常\n"); }
                } else {
                    Out(L"  按名重找元素失败\n");
                }
            }
        } else {
            VARIANT vt2{}; vt2.vt = VT_BSTR;
            const std::wstring nm = rows[target].name;
            vt2.bstrVal = SysAllocStringLen(nm.c_str(), UINT(nm.size()));
            ComPtr<IUIAutomationCondition> byName;
            if (SUCCEEDED(uia->CreatePropertyCondition(UIA_NamePropertyId, vt2, &byName.p)) && byName) {
                VariantClear(&vt2);
                ComPtr<IUIAutomationElement> hit;
                if (SUCCEEDED(root->FindFirst(TreeScope_Descendants, byName.p, &hit.p)) && hit) {
                    RECT rc{};
                    if (SUCCEEDED(hit.p->get_CurrentBoundingRectangle(&rc))) {
                        POINT pt{ (rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2 };
                        POINT cur{};
                        GetCursorPos(&cur); // 记住原位置，点完还原
                        HWND fg = GetForegroundWindow();
                        wchar_t cls[96]{};
                        GetClassNameW(fg, cls, 96);
                        Out(L"  前台窗口类名=%s 目标点=(%ld,%ld) 行矩形=(%ld,%ld)-(%ld,%ld)\n",
                            cls, pt.x, pt.y, rc.left, rc.top, rc.right, rc.bottom);
                        SetCursorPos(pt.x, pt.y);
                        Sleep(80);
                        mouse_event(MOUSEEVENTF_LEFTDOWN, 0, 0, 0, 0);
                        Sleep(40);
                        mouse_event(MOUSEEVENTF_LEFTUP, 0, 0, 0, 0);
                        SetCursorPos(cur.x, cur.y);
                        done = wcsstr(cls, L"QWindowIcon") != nullptr;
                    } else {
                        Out(L"  拿不到 BoundingRectangle\n");
                    }
                } else {
                    Out(L"  按名重找元素失败（可能不在可见行）\n");
                }
            }
        }
        if (!done && !invokeOnly && !legacyOnly && !selinvOnly)
            Out(L"  单击未执行\n");

        // 500ms 后重新枚举 ListItems，回读选中状态（缓存元素会失效，必须新鲜枚举）
        Sleep(500);
        {
            ComPtr<IUIAutomationElementArray> arr2;
            if (SUCCEEDED(root->FindAll(TreeScope_Descendants, byType.p, &arr2.p)) && arr2) {
                INT n2 = 0;
                if (SUCCEEDED(arr2.p->get_Length(&n2))) {
                    Out(L"  回读选中状态（新枚举 %d 项）：\n", n2);
                    for (int i = 0; i < n2; ++i) {
                        try {
                            ComPtr<IUIAutomationElement> e2;
                            if (FAILED(arr2.p->GetElement(i, &e2.p)) || !e2) continue;
                            const std::wstring nm2 = Prop(e2.p, UIA_NamePropertyId);
                            const bool sel2 = Prop(e2.p, UIA_SelectionItemIsSelectedPropertyId) == L"1";
                            if (sel2 || nm2.find(want) != std::wstring::npos)
                                Out(L"    [%2d] sel=%d %s\n", i, sel2 ? 1 : 0, nm2.empty() ? L"(无名)" : nm2.c_str());
                        } catch (...) {
                            Out(L"    [%2d] 回读异常\n", i);
                        }
                    }
                }
            }
        }
    }
    CoUninitialize();
    return 0;
}
