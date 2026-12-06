// 调试用：把微信主窗口的 UIA 树打出来（只读）。
// 用法：uiaprobe.exe [最大深度] [最大节点数]
#include <windows.h>
#include <ole2.h>
#include <uiautomation.h>
#include <cstdio>
#include <cstdlib>

static IUIAutomation* g_uia = nullptr;
static int g_maxDepth = 6, g_maxNodes = 400, g_nodes = 0;

static const char* TypeOf(CONTROLTYPEID id)
{
    switch (id) {
    case UIA_WindowControlTypeId: return "Window";
    case UIA_PaneControlTypeId: return "Pane";
    case UIA_ListControlTypeId: return "List";
    case UIA_ListItemControlTypeId: return "ListItem";
    case UIA_TextControlTypeId: return "Text";
    case UIA_EditControlTypeId: return "Edit";
    case UIA_ButtonControlTypeId: return "Button";
    case UIA_GroupControlTypeId: return "Group";
    case UIA_ImageControlTypeId: return "Image";
    case UIA_CustomControlTypeId: return "Custom";
    case UIA_DocumentControlTypeId: return "Document";
    case UIA_ScrollBarControlTypeId: return "ScrollBar";
    case UIA_TreeControlTypeId: return "Tree";
    case UIA_TabControlTypeId: return "Tab";
    default: return "?";
    }
}

static void Dump(IUIAutomationElement* el, int depth)
{
    if (depth > g_maxDepth || g_nodes >= g_maxNodes)
        return;
    ++g_nodes;
    BSTR name = nullptr, cls = nullptr, aid = nullptr;
    el->get_CurrentName(&name);
    el->get_CurrentClassName(&cls);
    el->get_CurrentAutomationId(&aid);
    CONTROLTYPEID type = 0;
    el->get_CurrentControlType(&type);
    RECT r{};
    el->get_CurrentBoundingRectangle(&r);
    printf("%*s%s [%ls] aid=%ls (%ld,%ld %ldx%ld) %ls\n", depth * 2, "", TypeOf(type), cls ? cls : L"",
           aid ? aid : L"", r.left, r.top, r.right - r.left, r.bottom - r.top,
           name && *name ? name : L"");
    if (name) SysFreeString(name);
    if (cls) SysFreeString(cls);
    if (aid) SysFreeString(aid);

    IUIAutomationTreeWalker* walker = nullptr;
    if (FAILED(g_uia->get_RawViewWalker(&walker)) || !walker)
        return;
    IUIAutomationElement* child = nullptr;
    walker->GetFirstChildElement(el, &child);
    while (child && g_nodes < g_maxNodes) {
        Dump(child, depth + 1);
        IUIAutomationElement* next = nullptr;
        walker->GetNextSiblingElement(child, &next);
        child->Release();
        child = next;
    }
    if (child)
        child->Release();
    walker->Release();
}

int main(int argc, char** argv)
{
    if (argc > 2)
        g_maxDepth = std::atoi(argv[1]);
    if (argc > 3)
        g_maxNodes = std::atoi(argv[2]);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g_uia)))) {
        printf("no uia\n");
        return 1;
    }

    // 找标题含「微信」的可见顶层窗口
    HWND target = nullptr;
    struct Ctx {
        HWND* out;
    } ctx{&target};
    EnumWindows(
        [](HWND h, LPARAM lp) -> BOOL {
            if (!IsWindowVisible(h))
                return TRUE;
            wchar_t title[128]{}, cls[128]{};
            GetWindowTextW(h, title, 128);
            GetClassNameW(h, cls, 128);
            if (wcsstr(cls, L"QWindowIcon") && wcsstr(title, L"微信")) {
                *reinterpret_cast<HWND*>(lp) = h;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(ctx.out));
    if (!target) {
        printf("no wechat window\n");
        return 1;
    }
    wchar_t title[128]{};
    GetWindowTextW(target, title, 128);
    printf("window %p \"%ls\"\n", (void*)target, title);

    IUIAutomationElement* root = nullptr;
    if (FAILED(g_uia->ElementFromHandle(target, &root)) || !root) {
        printf("no element\n");
        return 1;
    }
    if (argc > 1 && (lstrcmpA(argv[1], "list") == 0)) {
        // 只打聊天消息列表的子树：看消息气泡的结构和位置
        VARIANT v{};
        v.vt = VT_BSTR;
        v.bstrVal = SysAllocString(L"chat_message_list");
        IUIAutomationCondition* cond = nullptr;
        g_uia->CreatePropertyCondition(UIA_AutomationIdPropertyId, v, &cond);
        VariantClear(&v);
        IUIAutomationElement* list = nullptr;
        if (!cond || FAILED(root->FindFirst(TreeScope_Descendants, cond, &list)) || !list) {
            printf("no chat_message_list\n");
            return 1;
        }
        IUIAutomationCondition* allc = nullptr;
        g_uia->CreateTrueCondition(&allc);
        IUIAutomationElementArray* arr = nullptr;
        if (!allc || FAILED(list->FindAll(TreeScope_Descendants, allc, &arr)) || !arr) {
            printf("find failed\n");
            return 1;
        }
        int n = 0;
        arr->get_Length(&n);
        printf("children=%d\n", n);
        for (int i = 0; i < n; ++i) {
            IUIAutomationElement* el = nullptr;
            if (FAILED(arr->GetElement(i, &el)) || !el)
                continue;
            BSTR cls = nullptr, name = nullptr;
            el->get_CurrentClassName(&cls);
            el->get_CurrentName(&name);
            CONTROLTYPEID type = 0;
            el->get_CurrentControlType(&type);
            RECT r{};
            el->get_CurrentBoundingRectangle(&r);
            printf("%-8s [%ls] (%ld,%ld %ldx%ld) %ls\n", TypeOf(type), cls ? cls : L"", r.left, r.top, r.right - r.left,
                   r.bottom - r.top, name && *name ? name : L"");
            if (cls) SysFreeString(cls);
            if (name) SysFreeString(name);
            el->Release();
        }
        arr->Release();
        allc->Release();
        list->Release();
        cond->Release();
        root->Release();
        g_uia->Release();
        CoUninitialize();
        return 0;
    }
    if (argc > 1 && (lstrcmpA(argv[1], "find") == 0)) {
        // FindAll(Descendants) 里挑出类名带 Chat/Message/List/Item 的元素：虚拟列表只能这么找。
        IUIAutomationCondition* all = nullptr;
        g_uia->CreateTrueCondition(&all);
        IUIAutomationElementArray* arr = nullptr;
        if (!all || FAILED(root->FindAll(TreeScope_Descendants, all, &arr)) || !arr) {
            printf("find failed\n");
            return 1;
        }
        int n = 0;
        arr->get_Length(&n);
        printf("total descendants=%d\n", n);
        for (int i = 0; i < n; ++i) {
            IUIAutomationElement* el = nullptr;
            if (FAILED(arr->GetElement(i, &el)) || !el)
                continue;
            BSTR cls = nullptr, name = nullptr, aid = nullptr;
            el->get_CurrentClassName(&cls);
            el->get_CurrentName(&name);
            el->get_CurrentAutomationId(&aid);
            const wchar_t* c = cls ? cls : L"";
            if (wcsstr(c, L"Chat") || wcsstr(c, L"Message") || wcsstr(c, L"List") || wcsstr(aid ? aid : L"", L"List")) {
                CONTROLTYPEID type = 0;
                el->get_CurrentControlType(&type);
                RECT r{};
                el->get_CurrentBoundingRectangle(&r);
                printf("%s [%ls] aid=%ls (%ld,%ld %ldx%ld) %ls\n", TypeOf(type), c, aid ? aid : L"", r.left, r.top,
                       r.right - r.left, r.bottom - r.top, name && *name ? name : L"");
            }
            if (cls) SysFreeString(cls);
            if (name) SysFreeString(name);
            if (aid) SysFreeString(aid);
            el->Release();
        }
        arr->Release();
        all->Release();
        root->Release();
        g_uia->Release();
        CoUninitialize();
        return 0;
    }
    Dump(root, 0);
    root->Release();
    g_uia->Release();
    CoUninitialize();
    return 0;
}
