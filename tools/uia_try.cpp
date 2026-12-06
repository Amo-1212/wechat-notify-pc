// UIA 选中微信会话——第二轮候选打法测试。
// 用法：uia_try.exe <模式>[:名字]
//   probe:名       全量枚举目标行支持的 UIA pattern（: 后缀可省 = 第 1 行）
//   accsel:名      LegacyIAccessible -> IAccessible::accSelect(SELFLAG_TAKEFOCUS|TAKESELECTION)
//   addsel:名      SelectionItem.AddToSelection()
//   setfocus:名    IUIAutomationElement::SetFocus()（纯焦点）
//   focuskey:名    SetFocus + SendInput 回车
//   postclick:名   PostMessage WM_MOUSEMOVE/LBUTTONDOWN/UP（不挪真实光标）
//   realclick:名   对照组：SetCursorPos + mouse_event 真实单击
// 结果回读：500ms 后重新枚举 ListItem 打印选中行。日志写 uia_try_out.txt。
#include <windows.h>
#include <uiautomation.h>
#include <oleacc.h>
#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

template <typename T>
struct ComPtr {
    T* p = nullptr;
    T** operator&() { return &p; }
    T* operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
    ~ComPtr() { if (p) p->Release(); }
};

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
    FILE* f = nullptr;
    _wfopen_s(&f, L"uia_try_out.txt", L"ab");
    if (f) { fwrite(b.data(), 1, strlen(b.data()), f); fclose(f); }
}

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

struct Row {
    std::wstring name;
    ComPtr<IUIAutomationElement> el;
};

// 按名字子串挑行；无名字挑第 1 行
static bool PickRow(IUIAutomation* uia, IUIAutomationElement* root,
                    const std::wstring& want, Row& out)
{
    VARIANT vt{};
    vt.vt = VT_I4;
    vt.lVal = UIA_ListItemControlTypeId;
    ComPtr<IUIAutomationCondition> byType;
    if (FAILED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vt, &byType.p)) || !byType)
        return false;
    ComPtr<IUIAutomationElementArray> arr;
    if (FAILED(root->FindAll(TreeScope_Descendants, byType.p, &arr.p)) || !arr)
        return false;
    INT n = 0;
    if (FAILED(arr.p->get_Length(&n)))
        return false;
    for (int i = 0; i < n; ++i) {
        try {
            ComPtr<IUIAutomationElement> e;
            if (FAILED(arr.p->GetElement(i, &e.p)) || !e)
                continue;
            Row r;
            r.name = Prop(e.p, UIA_NamePropertyId);
            if ((want.empty() && i == 0) || (!want.empty() && r.name.find(want) != std::wstring::npos)) {
                r.el.p = e.p;
                e.p->AddRef();
                out = std::move(r);
                return true;
            }
        } catch (...) { /* 元素销毁竞态 */ }
    }
    return false;
}

// 回读：重新枚举 ListItem，打印选中行
static void Readback(IUIAutomation* uia, IUIAutomationElement* root, const std::wstring& want)
{
    Sleep(500);
    VARIANT vt{};
    vt.vt = VT_I4;
    vt.lVal = UIA_ListItemControlTypeId;
    ComPtr<IUIAutomationCondition> byType;
    if (FAILED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vt, &byType.p)) || !byType)
        return;
    ComPtr<IUIAutomationElementArray> arr;
    if (FAILED(root->FindAll(TreeScope_Descendants, byType.p, &arr.p)) || !arr)
        return;
    INT n = 0;
    if (FAILED(arr.p->get_Length(&n)))
        return;
    Out(L"  回读（%d 行）：\n", n);
    for (int i = 0; i < n; ++i) {
        try {
            ComPtr<IUIAutomationElement> e;
            if (FAILED(arr.p->GetElement(i, &e.p)) || !e)
                continue;
            const std::wstring nm = Prop(e.p, UIA_NamePropertyId);
            const bool sel = Prop(e.p, UIA_SelectionItemIsSelectedPropertyId) == L"1";
            if (sel || nm.find(want) != std::wstring::npos)
                Out(L"    [%2d] sel=%d %s\n", i, sel ? 1 : 0, nm.empty() ? L"(无名)" : nm.c_str());
        } catch (...) { }
    }
}

// 正确姿势（实测）：FindAll 拿全名（名字读过就丢），再 FindFirst 精确名拿新鲜元素。
// FindAll 元素读过属性后再调 GetCurrentPattern 会被微信 provider 拒（E_FAIL）。
static bool FreshHit(IUIAutomation* uia, IUIAutomationElement* root,
                     const std::wstring& want, ComPtr<IUIAutomationElement>& hit)
{
    VARIANT vt{};
    vt.vt = VT_I4;
    vt.lVal = UIA_ListItemControlTypeId;
    ComPtr<IUIAutomationCondition> byType;
    if (FAILED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vt, &byType.p)) || !byType)
        return false;
    ComPtr<IUIAutomationElementArray> arr;
    if (FAILED(root->FindAll(TreeScope_Descendants, byType.p, &arr.p)) || !arr)
        return false;
    INT n = 0;
    arr.p->get_Length(&n);
    std::wstring full;
    for (int i = 0; i < n; ++i) {
        try {
            ComPtr<IUIAutomationElement> e;
            if (FAILED(arr.p->GetElement(i, &e.p)) || !e)
                continue;
            const std::wstring nm = Prop(e.p, UIA_NamePropertyId);
            if (nm.find(want) != std::wstring::npos) {
                full = nm;
                break;
            }
        } catch (...) { }
    }
    if (full.empty())
        return false;
    VARIANT vn{};
    vn.vt = VT_BSTR;
    vn.bstrVal = SysAllocStringLen(full.c_str(), UINT(full.size()));
    ComPtr<IUIAutomationCondition> byName;
    const HRESULT chr = uia->CreatePropertyCondition(UIA_NamePropertyId, vn, &byName.p);
    VariantClear(&vn);
    if (FAILED(chr) || !byName)
        return false;
    return SUCCEEDED(root->FindFirst(TreeScope_Descendants, byName.p, &hit.p)) && hit.p != nullptr;
}

int wmain(int argc, wchar_t** argv)
{
    FILE* ft = nullptr;
    _wfopen_s(&ft, L"uia_try_out.txt", L"wb");
    if (ft) fclose(ft);
    if (argc < 2) {
        Out(L"用法: uia_try.exe <mode>[:name]\n");
        return 1;
    }
    const std::wstring arg = argv[1];
    const size_t colon = arg.find(L':');
    const std::wstring mode = colon == std::wstring::npos ? arg : arg.substr(0, colon);
    const std::wstring want = colon == std::wstring::npos ? L"" : arg.substr(colon + 1);

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ComPtr<IUIAutomation> uia;
    if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IUIAutomation, (void**)&uia.p))) {
        Out(L"no uia\n");
        return 1;
    }
    HWND w = nullptr;
    EnumWindows(
        [](HWND h, LPARAM l) -> BOOL {
            if (!IsWindowVisible(h) || GetWindow(h, GW_OWNER))
                return TRUE;
            wchar_t cls[96]{};
            GetClassNameW(h, cls, 96);
            if (wcsstr(cls, L"QWindowIcon")) {
                *reinterpret_cast<HWND*>(l) = h;
                return FALSE;
            }
            return TRUE;
        },
        (LPARAM)&w);
    if (!w) {
        Out(L"no wechat window\n");
        return 1;
    }
    wchar_t title[128]{};
    GetWindowTextW(w, title, 128);
    Out(L"窗口 %p「%ls」 模式=%s want=%s\n", (void*)w, title, mode.c_str(),
        want.empty() ? L"(第1行)" : want.c_str());

    // 前台化（SetFocus / SendInput / 消息点击 都需要）；postbg 模式跳过，验证后台点击
    const bool needFg = (mode != L"postbg" && mode != L"postbg2");
    if (needFg) {
        if (IsIconic(w))
            ShowWindow(w, SW_RESTORE);
        SetForegroundWindow(w);
        if (GetForegroundWindow() != w)
            SwitchToThisWindow(w, TRUE);
        Sleep(400);
    }

    ComPtr<IUIAutomationElement> root;
    if (FAILED(uia->ElementFromHandle(w, &root.p)) || !root) {
        Out(L"no element\n");
        return 1;
    }
    Row row;
    if (!PickRow(uia.p, root.p, want, row)) {
        Out(L"找不到目标行\n");
        return 1;
    }
    Out(L"目标行「%s」\n", row.name.c_str());

    // 动作分支统一在执行前重新找新鲜行（缓存元素会被微信重渲染作废）
#define REPICK_ROW() \
    Row row2; \
    if (!PickRow(uia.p, root.p, want, row2)) { \
        Out(L"  找不到新鲜目标行\n"); \
        Out(L"done\n"); \
        CoUninitialize(); \
        return 1; \
    }

    if (mode == L"probe") {
        static const struct { UINT id; const wchar_t* nm; } pats[] = {
            {10000, L"Invoke"}, {10001, L"Dock"}, {10002, L"ExpandCollapse"},
            {10003, L"Grid"}, {10004, L"GridItem"}, {10005, L"MultipleView"},
            {10006, L"RangeValue"}, {10007, L"Scroll"}, {10008, L"ScrollItem"},
            {10009, L"Selection"}, {10010, L"SelectionItem"}, {10011, L"Table"},
            {10012, L"TableItem"}, {10013, L"Toggle"}, {10014, L"Transform"},
            {10015, L"Value"}, {10016, L"Window"}, {10017, L"Text"},
            {10018, L"LegacyIAccessible"}, {10019, L"AppCredential"},
            {10020, L"Dock2"}, {10021, L"Drag"}, {10022, L"DropTarget"},
            {10023, L"TextEdit"}, {10024, L"Spreadsheet"}, {10025, L"SpreadsheetItem"},
            {10026, L"Styles"}, {10027, L"SynchronizedInput"},
            {10028, L"ObjectModel"}, {10029, L"Annotation"},
            {10030, L"ItemContainer"}, {10031, L"VirtualizedItem"},
        };
        Out(L"  支持的模式（重试探测）：\n");
        for (UINT pid : {10000u, 10010u, 10018u, 10020u}) {
            bool got = false;
            for (int att = 0; att < 40 && !got; ++att) {
                try {
                    Row rr;
                    if (!PickRow(uia.p, root.p, want, rr))
                        continue;
                    IUnknown* unk = nullptr;
                    const HRESULT hr = rr.el.p->GetCurrentPattern(pid, &unk);
                    if (unk) unk->Release();
                    if (SUCCEEDED(hr) && unk) {
                        Out(L"    pattern %u: 第 %d 次尝试成功 hr=0x%08X\n", pid, att + 1, (unsigned)hr);
                        got = true;
                    }
                } catch (...) { }
                Sleep(50);
            }
            if (!got)
                Out(L"    pattern %u: 40 次尝试全部失败\n", pid);
        }
        Out(L"  全量单次扫描：\n");
        for (auto& p : pats) {
            try {
                // 微信重渲染极快，缓存元素立刻失效（E_FAIL）→ 每个模式都重新找新鲜行
                Row rr;
                if (!PickRow(uia.p, root.p, want, rr))
                    continue;
                IUnknown* unk = nullptr;
                const HRESULT hr = rr.el.p->GetCurrentPattern(p.id, &unk);
                if (unk) unk->Release();
                if (SUCCEEDED(hr) && unk)
                    Out(L"    %s (hr=0x%08X)\n", p.nm, (unsigned)hr);
                else if (FAILED(hr))
                    Out(L"    %s FAILED hr=0x%08X\n", p.nm, (unsigned)hr);
            } catch (...) { }
        }
        // 主窗口 / 容器也看一眼
        Out(L"  主窗口支持：\n");
        for (UINT id = 10000; id <= 10031; ++id) {
            try {
                IUnknown* unk = nullptr;
                if (SUCCEEDED(root.p->GetCurrentPattern(id, &unk)) && unk) {
                    unk->Release();
                    for (auto& p : pats)
                        if (p.id == id)
                            Out(L"    %s\n", p.nm);
                }
            } catch (...) { }
        }
    } else if (mode == L"ff") {
        // 复刻老成功打法：先拿全名 → FindFirst 精确 Name 条件 → 立刻 GetCurrentPattern/rect
        for (int att = 0; att < 20; ++att) {
            try {
                VARIANT vt{};
                vt.vt = VT_I4;
                vt.lVal = UIA_ListItemControlTypeId;
                ComPtr<IUIAutomationCondition> byType;
                if (FAILED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vt, &byType.p)) || !byType)
                    continue;
                ComPtr<IUIAutomationElementArray> arr;
                if (FAILED(root->FindAll(TreeScope_Descendants, byType.p, &arr.p)) || !arr)
                    continue;
                INT n = 0;
                arr.p->get_Length(&n);
                std::wstring full;
                for (int i = 0; i < n; ++i) {
                    ComPtr<IUIAutomationElement> e;
                    if (FAILED(arr.p->GetElement(i, &e.p)) || !e)
                        continue;
                    const std::wstring nm = Prop(e.p, UIA_NamePropertyId);
                    if (nm.find(want) != std::wstring::npos) {
                        full = nm;
                        break;
                    }
                }
                if (full.empty()) {
                    Out(L"  [%d] 列表里没有含「%s」的行\n", att + 1, want.c_str());
                    continue;
                }
                VARIANT vn{};
                vn.vt = VT_BSTR;
                vn.bstrVal = SysAllocStringLen(full.c_str(), UINT(full.size()));
                ComPtr<IUIAutomationCondition> byName;
                const HRESULT chr = uia->CreatePropertyCondition(UIA_NamePropertyId, vn, &byName.p);
                VariantClear(&vn);
                if (FAILED(chr) || !byName)
                    continue;
                ComPtr<IUIAutomationElement> hit;
                if (FAILED(root->FindFirst(TreeScope_Descendants, byName.p, &hit.p)) || !hit)
                    continue;
                // 立刻试模式
                const wchar_t* names[] = { L"Invoke", L"SelectionItem", L"Legacy", L"ScrollItem" };
                const UINT ids[] = { 10000, 10010, 10018, 10020 };
                for (int k = 0; k < 4; ++k) {
                    IUnknown* unk = nullptr;
                    const HRESULT hr = hit.p->GetCurrentPattern(ids[k], &unk);
                    if (unk) unk->Release();
                    Out(L"  [%d] %s: hr=0x%08X %s\n", att + 1, names[k], (unsigned)hr,
                        (SUCCEEDED(hr) && unk) ? L"OK" : L"FAIL");
                }
                RECT rc{};
                const HRESULT rhr = hit.p->get_CurrentBoundingRectangle(&rc);
                Out(L"  [%d] rect: hr=0x%08X (%ld,%ld)-(%ld,%ld)\n", att + 1, (unsigned)rhr,
                    rhr == S_OK ? rc.left : 0, rhr == S_OK ? rc.top : 0,
                    rhr == S_OK ? rc.right : 0, rhr == S_OK ? rc.bottom : 0);
                Out(L"done-ff\n");
                CoUninitialize();
                return 0;
            } catch (...) { Out(L"  [%d] 异常\n", att + 1); }
            Sleep(150);
        }
        Out(L"  ff 20 次全失败\n");
    } else if (mode == L"accsel") {
        ComPtr<IUIAutomationElement> hit;
        if (FreshHit(uia.p, root.p, want, hit)) {
            try {
                ComPtr<IUIAutomationLegacyIAccessiblePattern> leg;
                const HRESULT ghr = hit.p->GetCurrentPattern(UIA_LegacyIAccessiblePatternId,
                                                             (IUnknown**)&leg.p);
                if (SUCCEEDED(ghr) && leg) {
                    IAccessible* acc = nullptr;
                    const HRESULT ahr = leg->GetIAccessible(&acc);
                    if (SUCCEEDED(ahr) && acc) {
                        VARIANT self{};
                        self.vt = VT_I4;
                        self.lVal = CHILDID_SELF;
                        const HRESULT hr = acc->accSelect(SELFLAG_TAKEFOCUS | SELFLAG_TAKESELECTION, self);
                        Out(L"  accSelect(FOCUS|SELECT) hr=0x%08X\n", (unsigned)hr);
                        acc->Release();
                    } else {
                        Out(L"  GetIAccessible 失败 hr=0x%08X\n", (unsigned)ahr);
                    }
                } else {
                    Out(L"  Legacy.GetCurrentPattern 失败 hr=0x%08X\n", (unsigned)ghr);
                }
            } catch (...) { Out(L"  accSelect 异常\n"); }
        } else {
            Out(L"  FreshHit 失败\n");
        }
        Readback(uia.p, root.p, want);
    } else if (mode == L"addsel") {
        ComPtr<IUIAutomationElement> hit;
        if (FreshHit(uia.p, root.p, want, hit)) {
            try {
                ComPtr<IUIAutomationSelectionItemPattern> sel;
                const HRESULT ghr = hit.p->GetCurrentPattern(UIA_SelectionItemPatternId,
                                                             (IUnknown**)&sel.p);
                if (SUCCEEDED(ghr) && sel) {
                    const HRESULT hr = sel->AddToSelection();
                    Out(L"  SelectionItem.AddToSelection() hr=0x%08X\n", (unsigned)hr);
                } else {
                    Out(L"  SelectionItem.GetCurrentPattern 失败 hr=0x%08X\n", (unsigned)ghr);
                }
            } catch (...) { Out(L"  AddToSelection 异常\n"); }
        } else {
            Out(L"  FreshHit 失败\n");
        }
        Readback(uia.p, root.p, want);
    } else if (mode == L"setfocus") {
        ComPtr<IUIAutomationElement> hit;
        if (FreshHit(uia.p, root.p, want, hit)) {
            try {
                const HRESULT hr = hit.p->SetFocus();
                Out(L"  Element.SetFocus() hr=0x%08X\n", (unsigned)hr);
            } catch (...) { Out(L"  SetFocus 异常\n"); }
        } else {
            Out(L"  FreshHit 失败\n");
        }
        Readback(uia.p, root.p, want);
    } else if (mode == L"focuskey") {
        ComPtr<IUIAutomationElement> hit;
        if (FreshHit(uia.p, root.p, want, hit)) {
            try {
                const HRESULT hr = hit.p->SetFocus();
                Out(L"  SetFocus hr=0x%08X\n", (unsigned)hr);
                Sleep(200);
                INPUT in[2]{};
                in[0].type = INPUT_KEYBOARD;
                in[0].ki.wVk = VK_RETURN;
                in[1] = in[0];
                in[1].ki.dwFlags = KEYEVENTF_KEYUP;
                SendInput(2, in, sizeof(INPUT));
                Out(L"  SendInput 回车 已发\n");
            } catch (...) { Out(L"  focuskey 异常\n"); }
        } else {
            Out(L"  FreshHit 失败\n");
        }
        Readback(uia.p, root.p, want);
    } else if (mode == L"postclick" || mode == L"postbg" || mode == L"postbg2") {
        ComPtr<IUIAutomationElement> hit;
        if (FreshHit(uia.p, root.p, want, hit)) {
            RECT rc{};
            if (SUCCEEDED(hit.p->get_CurrentBoundingRectangle(&rc))) {
                POINT pt{ (rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2 };
                POINT cl = pt;
                ScreenToClient(w, &cl);
                Out(L"  屏幕点=(%ld,%ld) 客户点=(%ld,%ld) 前台=%s\n", pt.x, pt.y, cl.x, cl.y,
                    GetForegroundWindow() == w ? L"是" : L"否");
                const LPARAM lp = MAKELPARAM(cl.x, cl.y);
                if (mode != L"postbg2") {
                    PostMessage(w, WM_MOUSEMOVE, 0, lp);
                    Sleep(30);
                }
                PostMessage(w, WM_LBUTTONDOWN, MK_LBUTTON, lp);
                Sleep(50);
                PostMessage(w, WM_LBUTTONUP, 0, lp);
                Out(L"  PostMessage 已发（%s）\n",
                    mode == L"postbg2" ? L"仅 BUTTONDOWN/UP" : L"MOUSEMOVE+BUTTONDOWN/UP");
            } else {
                Out(L"  拿不到 BoundingRectangle\n");
            }
        } else {
            Out(L"  FreshHit 失败\n");
        }
        Readback(uia.p, root.p, want);
    } else if (mode == L"realclick") {
        ComPtr<IUIAutomationElement> hit;
        if (FreshHit(uia.p, root.p, want, hit)) {
            RECT rc{};
            if (SUCCEEDED(hit.p->get_CurrentBoundingRectangle(&rc))) {
                POINT pt{ (rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2 };
                POINT cur{};
                GetCursorPos(&cur);
                Out(L"  真实单击 (%ld,%ld)\n", pt.x, pt.y);
                SetCursorPos(pt.x, pt.y);
                Sleep(80);
                mouse_event(MOUSEEVENTF_LEFTDOWN, 0, 0, 0, 0);
                Sleep(40);
                mouse_event(MOUSEEVENTF_LEFTUP, 0, 0, 0, 0);
                SetCursorPos(cur.x, cur.y);
            } else {
                Out(L"  拿不到 BoundingRectangle\n");
            }
        } else {
            Out(L"  FreshHit 失败\n");
        }
        Readback(uia.p, root.p, want);
    } else {
        Out(L"未知模式 %s\n", mode.c_str());
    }

    Out(L"done\n");
    CoUninitialize();
    return 0;
}
