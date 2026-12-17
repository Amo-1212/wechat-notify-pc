// 微信 4.x「无障碍读取控件」补丁 —— 已并入主程序（托盘右键 →「修复读不到会话…」）
//
// 原来是独立的 WeChatA11yPatch.exe（自带窗口 + 消息循环 + 命令行三种入口）。
// 并入后只留下图形面板：窗口由主程序的消息循环驱动，不再自己 GetMessage，
// 关窗也不会 PostQuitMessage，否则会把托盘主程序一起退出。
//
// 原理（移植自 BetterWX 2.2.0 的 uia 功能）：
//   微信内部有全局开关 accessibility_enable_scheme（初始值 1）。
//   启动后微信会按自己的配置把它写成 0，UIA 树就只剩「瘦身版」；
//   写开关的 setter 函数是 mov byte ptr [rip+X], cl; ret。
//   补丁把 setter 第一个字节改成 C3（ret），开关永远保持 1，
//   微信始终加载完整无障碍树——和系统屏幕阅读器标志无关，
//   开机即全树，不依赖 WeChatNotify 的 WM_GETOBJECT 激活。
//
// 定位算法（已在 Weixin.dll 4.2.1.11 上验证唯一命中）：
//   1. 全文件搜字符串 "accessibility_enable_scheme\0"；
//   2. 在 .text 里找引用它的 lea（[48|4C] 8D modrm(rip相对) disp32），
//      用 .pdata 函数表定位这些 lea 所在函数；
//   3. 只在这些函数里收集 E8 直接调用目标；
//   4. 目标必须是 setter 形状（88 0D disp32 C3，或已补丁的 C3 0D .. C3），
//      且 flag 初始值为 1；要求全局唯一。
//
// 用法：
//   WeChatA11yPatch.exe                 查看状态
//   备份：Weixin.dll.bak → .bakk → .bakkk 顺延，已有的一份都不覆盖
//   WeChatA11yPatch.exe restore [文件]  还原备份
//   WeChatA11yPatch.exe status [文件]   查看状态
//   文件可指定 Weixin.dll / Weixin.exe / 安装目录，省略时自动扫描。

#include "log.h"

#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <commdlg.h>
#include <d2d1.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <wrl/client.h>
#include <tlhelp32.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>
#include <map>

namespace {

// 无障碍配置键：不同微信版本键名不同，逐个尝试适配。
// 老 key 用于 4.2.1.11/4.2.1.52 等；新 key 用于后续版本。
static const char* const kKeys[] = {
    "accessibility_enable_scheme\0",
    "accessibility_mode_show_scheme\0",
};

struct Section {
    std::string name;
    uint32_t va = 0, vsize = 0, ptr = 0, rsize = 0, chars = 0;
};

struct PeImage {
    std::vector<uint8_t> data;
    uint64_t image_base = 0;
    std::vector<Section> sections;
    // .pdata 函数表（按起始 RVA 排序）
    std::vector<std::pair<uint32_t, uint32_t>> funcs;

    const Section* Find(const char* n) const {
        for (auto& s : sections)
            if (s.name == n) return &s;
        return nullptr;
    }
    bool RvaToOff(uint32_t rva, size_t& off) const {
        for (auto& s : sections) {
            const uint32_t span = std::max(s.vsize, s.rsize);
            if (rva >= s.va && rva < s.va + span) {
                const uint32_t delta = rva - s.va;
                if (delta >= s.rsize) return false; // 落在 bss 区
                off = s.ptr + delta;
                return true;
            }
        }
        return false;
    }
    bool OffToRva(size_t off, uint32_t& rva) const {
        for (auto& s : sections)
            if (off >= s.ptr && off < s.ptr + s.rsize) {
                rva = s.va + uint32_t(off - s.ptr);
                return true;
            }
        return false;
    }
    const uint32_t* FuncOf(uint32_t rva) const {
        auto it = std::upper_bound(funcs.begin(), funcs.end(), rva,
            [](uint32_t v, const std::pair<uint32_t, uint32_t>& f) { return v < f.first; });
        if (it == funcs.begin()) return nullptr;
        --it;
        return (rva < it->second) ? &it->first : nullptr;
    }
};

bool WeChatRunning()
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (_wcsicmp(pe.szExeFile, L"Weixin.exe") == 0 ||   // 微信 4.x
            _wcsicmp(pe.szExeFile, L"WeChat.exe") == 0) {   // 微信 3.x
            found = true;
            break;
        }
    }
    CloseHandle(snap);
    return found;
}

bool ReadFileAll(const std::wstring& path, std::vector<uint8_t>& out)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size) || size.QuadPart <= 0) { CloseHandle(h); return false; }
    out.resize(size_t(size.QuadPart));
    DWORD got = 0;
    BOOL ok = ReadFile(h, out.data(), (DWORD)out.size(), &got, nullptr) && got == out.size();
    CloseHandle(h);
    return ok;
}

// 分块比较「磁盘上的文件」和「已经在内存里的那份内容」，用来判断备份是不是同一个版本。
// 不能先把备份整份读进来再比：Weixin.dll 现在 200MB 左右，比一次就多占 200MB 提交内存。
bool SameAsFile(const std::wstring& path, const std::vector<uint8_t>& data)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size) || uint64_t(size.QuadPart) != data.size()) { CloseHandle(h); return false; }
    std::vector<uint8_t> buf(1 << 20);
    size_t off = 0;
    bool same = true;
    while (off < data.size()) {
        const DWORD want = DWORD((std::min)(buf.size(), data.size() - off));
        DWORD got = 0;
        if (!ReadFile(h, buf.data(), want, &got, nullptr) || got != want ||
            memcmp(buf.data(), data.data() + off, want) != 0) {
            same = false;
            break;
        }
        off += want;
    }
    CloseHandle(h);
    return same;
}

bool ParsePe(const std::vector<uint8_t>& d, PeImage& img)
{
    if (d.size() < 0x1000) return false;
    const uint32_t e_lfanew = *(const uint32_t*)&d[0x3C];
    if (e_lfanew + 24 > d.size() || memcmp(&d[e_lfanew], "PE\0\0", 4) != 0) return false;
    const size_t coff = e_lfanew + 4;
    const uint16_t machine = *(const uint16_t*)&d[coff];
    if (machine != 0x8664) return false; // 只支持 x64
    const uint16_t nsec = *(const uint16_t*)&d[coff + 6];
    const uint16_t opt_size = *(const uint16_t*)&d[coff + 16];
    const size_t opt = coff + 20;
    if (opt + opt_size > d.size()) return false;
    if (*(const uint16_t*)&d[opt] != 0x20B) return false; // PE32+
    img.image_base = *(const uint64_t*)&d[opt + 24];
    const size_t sec_off = opt + opt_size;
    if (sec_off + size_t(nsec) * 40 > d.size()) return false;
    for (uint16_t i = 0; i < nsec; ++i) {
        const uint8_t* p = &d[sec_off + size_t(i) * 40];
        Section s;
        s.name.assign((const char*)p, 8);
        while (!s.name.empty() && s.name.back() == '\0') s.name.pop_back();
        s.vsize = *(const uint32_t*)(p + 8);
        s.va = *(const uint32_t*)(p + 12);
        s.rsize = *(const uint32_t*)(p + 16);
        s.ptr = *(const uint32_t*)(p + 20);
        s.chars = *(const uint32_t*)(p + 36);
        img.sections.push_back(s);
    }
    // .pdata 函数表
    if (const Section* pd = img.Find(".pdata")) {
        for (size_t i = 0; i + 12 <= pd->rsize; i += 12) {
            const uint8_t* p = &d[pd->ptr + i];
            const uint32_t start = *(const uint32_t*)p, end = *(const uint32_t*)(p + 4);
            if (start && end > start) img.funcs.emplace_back(start, end);
        }
        std::sort(img.funcs.begin(), img.funcs.end());
    }
    return true;
}

struct SetterSite {
    size_t patch_off = 0;      // setter 指令首字节的文件偏移
    uint32_t flag_rva = 0;
    size_t flag_off = 0;
    bool patched = false;      // 已是 C3
};

// 在函数 [fstart, fend)（RVA）里收集落在 setter 形状上的直接调用目标
void CollectSetters(const PeImage& img, uint32_t fstart, uint32_t fend,
                    const Section& text, std::map<uint32_t, SetterSite>& out)
{
    const uint8_t* d = img.data.data();
    const uint32_t text_end_off = text.ptr + text.rsize;
    size_t foff = 0;
    if (!img.RvaToOff(fstart, foff)) return;
    const size_t flen = fend - fstart;
    if (foff + flen > img.data.size()) return;
    for (size_t j = 0; j + 5 <= flen; ++j) {
        if (d[foff + j] != 0xE8) continue;
        const int32_t rel = *(const int32_t*)&d[foff + j + 1];
        const uint32_t target_rva = fstart + uint32_t(j) + 5 + uint32_t(rel);
        if (target_rva < text.va || target_rva >= text.va + text.vsize) continue;
        size_t t = 0;
        if (!img.RvaToOff(target_rva, t) || t + 7 > text_end_off) continue;
        const uint8_t b0 = d[t], b1 = d[t + 1], b6 = d[t + 6];
        bool patched = false;
        if (b0 == 0x88 && b1 == 0x0D && b6 == 0xC3) patched = false;
        else if (b0 == 0xC3 && b1 == 0x0D && b6 == 0xC3) patched = true;
        else continue;
        const int32_t disp = *(const int32_t*)&d[t + 2];
        const uint64_t rip = img.image_base + text.va + uint32_t(t + 6 - text.ptr);
        const uint32_t flag_rva = uint32_t(rip + uint64_t(disp) - img.image_base);
        size_t fo = 0;
        if (!img.RvaToOff(flag_rva, fo)) continue;
        SetterSite s;
        s.patch_off = t;
        s.flag_rva = flag_rva;
        s.flag_off = fo;
        s.patched = patched;
        out[flag_rva] = s; // 同一 flag 只留一份
    }
}

// 返回 0=成功；否则错误信息
int Analyze(PeImage& img, const Section*& text, std::map<uint32_t, SetterSite>& found,
            std::string& err)
{
    text = img.Find(".text");
    if (!text) { err = "找不到 .text 节"; return 1; }

    // 逐个 key 尝试完整定位；命中即成功。保留最后一个失败原因，便于诊断。
    for (const char* key : kKeys) {
        found.clear();
        std::string localErr;
        // 1. 全文件搜该 key 字符串（含结尾 \0）
        std::vector<size_t> key_offs;
        const size_t klen = strlen(key) + 1;
        for (size_t i = 0; i + klen <= img.data.size(); ++i) {
            if (img.data[i] == key[0] && memcmp(&img.data[i], key, klen) == 0)
                key_offs.push_back(i);
        }
        if (key_offs.empty()) { localErr = "找不到无障碍配置键（版本可能不适用）"; err = localErr; continue; }
        // 2. .text 里找引用 key 的 lea，定位所在函数。
        //    near=0 精确匹配 key_va（老版本）；near=1 收集 lea 目标落在 key 邻接
        //    hash 区（key_rva 起 0x200）的函数——新版本（4.2.1.53）key 只在配置表、
        //    无直接 lea 引用，代码改引用其邻接 hash 串。
        auto gatherRefFuncs = [&](bool nearby, std::vector<uint32_t>& refs) {
            for (size_t ki = 0; ki < key_offs.size(); ++ki) {
                uint32_t key_rva = 0;
                if (!img.OffToRva(key_offs[ki], key_rva)) continue;
                const uint64_t key_va = img.image_base + key_rva;
                for (size_t i = 0; i + 7 <= text->rsize; ++i) {
                    const uint8_t* p = &img.data[text->ptr + i];
                    if ((p[0] != 0x48 && p[0] != 0x4C) || p[1] != 0x8D) continue;
                    if ((p[2] & 0xC7) != 0x05) continue;
                    const int32_t disp = *(const int32_t*)&p[3];
                    const uint64_t target = img.image_base + text->va + uint32_t(i + 7) + uint64_t(disp);
                    if (nearby) {
                        if (!(target > key_va && target < key_va + 0x200)) continue;
                    } else if (target != key_va) continue;
                    if (const uint32_t* f = img.FuncOf(text->va + uint32_t(i))) {
                        if (std::find(refs.begin(), refs.end(), *f) == refs.end())
                            refs.push_back(*f);
                    }
                }
            }
        };
        auto collectFromFuncs = [&](const std::vector<uint32_t>& refs) {
            found.clear();
            for (uint32_t f : refs) {
                auto it = std::upper_bound(img.funcs.begin(), img.funcs.end(), f,
                    [](uint32_t v, const std::pair<uint32_t, uint32_t>& e) { return v < e.first; });
                uint32_t fend = (it == img.funcs.begin()) ? f + 0x1000 : (it - 1)->second;
                CollectSetters(img, f, fend, *text, found);
            }
        };
        std::vector<uint32_t> ref_funcs;
        gatherRefFuncs(false, ref_funcs);            // 精确
        collectFromFuncs(ref_funcs);
        if (found.empty()) {                         // 精确无 setter（含无引用）→ 试邻域
            std::vector<uint32_t> near_funcs;
            gatherRefFuncs(true, near_funcs);
            collectFromFuncs(near_funcs);
        }
        if (found.empty()) { localErr = "找不到引用无障碍配置键的代码及其 setter"; err = localErr; continue; }
        // 3+4. 这些函数里的调用目标 → setter 形状
        if (found.empty()) { localErr = "无法唯一定位无障碍开关写入函数（调用目标没有 setter 形状）"; err = localErr; continue; }
        if (found.size() > 1) {
            localErr = "无法唯一定位无障碍开关写入函数：";
            char buf[64];
            for (auto& [rva, s] : found) {
                snprintf(buf, sizeof buf, " flag=0x%X", rva);
                localErr += buf;
            }
            err = localErr; continue;
        }
        const SetterSite& s = found.begin()->second;
        if (img.data[s.flag_off] != 1) { localErr = "无障碍开关的初始值与预期不同"; err = localErr; continue; }
        return 0; // 命中
    }
    if (err.empty()) err = "找不到无障碍配置键（版本可能不适用）";
    return 1;
}

// ---------- 目标文件解析 ----------

std::wstring TrimSlash(std::wstring p) {
    while (!p.empty() && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    return p;
}

bool IsVersionDir(const WIN32_FIND_DATAW& fd) {
    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
    int dots = 0, nums = 0;
    for (const wchar_t* c = fd.cFileName; *c; ++c) {
        if (*c == L'.') { if (!nums) return false; dots++; nums = 0; }
        else if (*c >= L'0' && *c <= L'9') nums++;
        else return false;
    }
    return nums && dots == 3;
}

// 目录 → 最新版本的 Weixin.dll
std::wstring PickNewestDll(const std::wstring& dir)
{
    std::wstring best, bestName;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return L"";
    do {
        if (!IsVersionDir(fd)) continue;
        const std::wstring dll = dir + L"\\" + fd.cFileName + L"\\Weixin.dll";
        if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        if (fd.cFileName > bestName) { bestName = fd.cFileName; best = dll; } // 字典序≈版本序
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return best;
}

std::wstring AppDataWeixinDir()
{
    wchar_t* p = nullptr;
    if (_wdupenv_s(&p, nullptr, L"APPDATA") == 0 && p) {
        std::wstring dir = std::wstring(p) + L"\\Tencent\\Weixin";
        free(p);
        return dir;
    }
    return L"";
}

// 解析目标：无参 → 注册表/默认目录自动扫描；exe → 版本目录下的 dll；dll → 直接用
bool ResolveTarget(std::vector<std::wstring> args, std::wstring& dll, std::wstring& err)
{
    if (!args.empty()) {
        std::wstring p = args[0];
        DWORD attr = GetFileAttributesW(p.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES) { err = L"找不到指定文件：" + p; return false; }
        if (attr & FILE_ATTRIBUTE_DIRECTORY) {
            dll = PickNewestDll(TrimSlash(p));
            if (dll.empty()) err = L"目录里找不到版本化的 Weixin.dll";
            return !dll.empty();
        }
        // exe：转成同目录版本子目录下的 dll；dll：直接用
        if (p.size() > 4 && _wcsicmp(p.c_str() + p.size() - 4, L".exe") == 0) {
            std::wstring dir = TrimSlash(p.substr(0, p.find_last_of(L"/\\")));
            dll = PickNewestDll(dir);
            if (dll.empty()) err = L"exe 旁边找不到版本化的 Weixin.dll";
            return !dll.empty();
        }
        dll = p;
        return true;
    }
    // 注册表 InstallPath
    wchar_t path[MAX_PATH]{};
    DWORD cb = sizeof path;
    std::wstring dir;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Tencent\\Weixin", L"InstallPath",
                     RRF_RT_REG_SZ, nullptr, path, &cb) == ERROR_SUCCESS)
        dir = path;
    if (dir.empty()) dir = AppDataWeixinDir();
    if (!dir.empty()) {
        dll = PickNewestDll(dir);
        if (!dll.empty()) return true;
    }
    err = L"注册表没有微信信息，找不到微信安装目录；请点「打开」手动选择 Weixin.dll，或把文件拖到本程序图标上";
    return false;
}

std::wstring StatusText(const PeImage& img, const std::map<uint32_t, SetterSite>& found,
                        const std::wstring& dll)
{
    const SetterSite& s = found.begin()->second;
    uint32_t patch_rva = 0;
    img.OffToRva(s.patch_off, patch_rva);
    wchar_t buf[512]{};
    swprintf(buf, 512,
             L"目标：%ls\r\n补丁点 RVA=0x%08X    开关 RVA=0x%08X    初始值=%d\r\n%s",
             dll.c_str(), patch_rva, s.flag_rva, img.data[s.flag_off],
             s.patched ? L"状态：已打补丁（无障碍读取控件常开）"
                       : L"状态：未打补丁（微信按自己的配置关掉无障碍树）");
    return buf;
}

} // namespace

// ---------- 共用核心（命令行 / 图形界面共用） ----------

struct Core {
    PeImage img;
    const Section* text = nullptr;
    std::map<uint32_t, SetterSite> found;
    std::wstring dll;
    std::wstring error; // 非空 = 解析/定位失败
};

// ---- 权限 / 目录可写性（从独立工具 WeChatA11yPatch 同步，2026-12-05） ----

// 当前进程是否带管理员令牌
static bool IsElevated()
{
    BOOL admin = FALSE;
    PSID group = nullptr;
    SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
    if (AllocateAndInitializeSid(&nt, 2, SECURITY_BUILTIN_DOMAIN_RID,
                                 DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &group)) {
        CheckTokenMembership(nullptr, group, &admin);
        FreeSid(group);
    }
    return admin != FALSE;
}

// 在目录里建个临时文件再删掉，探测是否可写（不留垃圾）
static bool DirWritable(const std::wstring& dir, DWORD& err)
{
    const std::wstring probe = dir + L"\\__wcn_write_test.tmp";
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (h == INVALID_HANDLE_VALUE) { err = GetLastError(); return false; }
    CloseHandle(h);
    DeleteFileW(probe.c_str());
    return true;
}

// 结果里是否带「需要管理员权限」（只有未提权时的报错文案才含这个短语，
// 已提权仍被拒的杀软文案不含，避免提权死循环）
static bool NeedsAdmin(const std::vector<std::wstring>& lines)
{
    for (auto& l : lines)
        if (l.find(L"需要管理员权限") != std::wstring::npos)
            return true;
    return false;
}

// err=5 时的详细说明（带目标路径 + 原因，界面逐行显示）
static void AppendAccessDeniedLines(std::vector<std::wstring>& out, const std::wstring& dll)
{
    out.push_back(L"目标：" + dll);
    if (IsElevated())
        out.push_back(L"已是管理员权限仍被拒绝：多半是杀软保护了微信目录，把微信通知加入杀软白名单后重试。");
    else
        out.push_back(L"目标目录受保护（微信装在 Program Files 之类位置），需要管理员权限。");
}

void CoreLoad(Core& c, const std::vector<std::wstring>& extra_args)
{
    c = Core{};
    std::wstring dll, err;
    if (!ResolveTarget(extra_args, dll, err)) { c.error = err; return; }
    if (!ReadFileAll(dll, c.img.data)) {
        c.error = L"读不了文件：" + dll + L"（微信开着会锁文件）";
        return;
    }
    if (!ParsePe(c.img.data, c.img)) { c.error = L"不是支持的 x64 PE 文件"; return; }
    std::string aerr;
    if (Analyze(c.img, c.text, c.found, aerr)) {
        // aerr 是 UTF-8 字节（工程 /utf-8 编译）。按字节直接 assign 到 wstring 会把
        // 每个 UTF-8 字节当成一个 wchar_t，中文显示为乱码（错误：ﾆｸ...）。正确解码：
        const int n = MultiByteToWideChar(CP_UTF8, 0, aerr.data(), int(aerr.size()), nullptr, 0);
        c.error.assign(size_t(n), L'\0');
        if (n > 0)
            MultiByteToWideChar(CP_UTF8, 0, aerr.data(), int(aerr.size()), c.error.data(), n);
        return;
    }
    c.dll = dll;
}

// ---- 备份文件命名 ----
// Weixin.dll.bak → Weixin.dll.bakk → Weixin.dll.bakkk …
// 原先是「备份内容不一样就覆盖 .bak」，微信升级几次之后最早那份原版就没了；
// 现在改成顺延新文件，一份都不覆盖（同版本重复打补丁不会再备份）。
std::wstring BakPath(const std::wstring& dll, int level)
{
    std::wstring p = dll + L".bak";
    for (int i = 0; i < level; ++i)
        p += L'k';
    return p;
}

// 已存在的最高一级备份；-1 = 一份都没有
int LastBakLevel(const std::wstring& dll)
{
    int last = -1;
    for (int i = 0; i < 9; ++i) {
        const std::wstring p = BakPath(dll, i);
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) {
            last = i;
        } else if (i > 0) {
            break; // 后缀是连续的，遇到空位就停
        }
    }
    return last;
}

// 下一份该用的备份路径（第一个不存在的级别）
std::wstring NextBakPath(const std::wstring& dll)
{
    for (int i = 0; i < 9; ++i) {
        const std::wstring p = BakPath(dll, i);
        if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES)
            return p;
    }
    return BakPath(dll, 8);
}

std::vector<std::wstring> CorePatch(Core& c, bool& ok)
{
    std::vector<std::wstring> out;
    ok = false;
    if (!c.error.empty()) { out.push_back(L"错误：" + c.error); return out; }
    const SetterSite& s = c.found.begin()->second;
    if (s.patched) {
        ok = true;
        out.push_back(L"已是补丁状态，无需重复打补丁。");
        return out;
    }
    if (WeChatRunning()) {
        out.push_back(L"错误：微信正在运行，请先完全退出微信再打补丁。");
        return out;
    }
    // 当前这版是否已经备份过：只看最新那份的字节（同版本重复打补丁就不再多存一份）
    bool needBak = true;
    if (const int last = LastBakLevel(c.dll); last >= 0) {
        if (SameAsFile(BakPath(c.dll, last), c.img.data))
            needBak = false;
    }
    if (needBak) {
        const std::wstring bak = NextBakPath(c.dll);
        if (!CopyFileW(c.dll.c_str(), bak.c_str(), TRUE)) {
            const DWORD e = GetLastError();
            out.push_back(L"错误：创建备份失败 err=" + std::to_wstring(e));
            if (e == ERROR_ACCESS_DENIED)
                AppendAccessDeniedLines(out, c.dll);
            return out;
        }
        out.push_back(L"已备份：" + bak);
    }
    HANDLE h = CreateFileW(c.dll.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        out.push_back(L"错误：写不了文件 err=" + std::to_wstring(e) +
                      L"（微信开着会锁文件）");
        if (e == ERROR_ACCESS_DENIED)
            AppendAccessDeniedLines(out, c.dll);
        return out;
    }
    LARGE_INTEGER pos{};
    pos.QuadPart = LONGLONG(s.patch_off);
    BOOL w = SetFilePointerEx(h, pos, nullptr, FILE_BEGIN);
    const BYTE c3 = 0xC3;
    DWORD wrote = 0;
    w = w && WriteFile(h, &c3, 1, &wrote, nullptr) && wrote == 1;
    CloseHandle(h);
    if (!w) {
        out.push_back(L"错误：写入补丁字节失败 err=" + std::to_wstring(GetLastError()));
        return out;
    }
    // 打完补丁不用再把 200MB 文件整份重读一遍来「确认状态」：内存里这份副本只要把那一个
    // 字节改成补丁值，就和磁盘上一致了（Analyze 认 0x88→0xC3 这个变化来判定 patched）。
    c.img.data[s.patch_off] = c3;
    c.found.begin()->second.patched = true;
    ok = true;
    out.push_back(L"补丁完成：启动微信即加载完整无障碍树，与系统屏幕阅读器标志无关。");
    return out;
}

std::vector<std::wstring> CoreRestore(Core& c, bool& ok)
{
    std::vector<std::wstring> out;
    ok = false;
    if (c.dll.empty()) {
        out.push_back(L"错误：" + (c.error.empty() ? std::wstring(L"没有目标文件") : c.error));
        return out;
    }
    const int last = LastBakLevel(c.dll);
    if (last < 0) {
        out.push_back(L"错误：找不到备份（" + BakPath(c.dll, 0) + L"）");
        return out;
    }
    const std::wstring bak = BakPath(c.dll, last); // 还原用最新的一份
    if (WeChatRunning()) {
        out.push_back(L"错误：微信正在运行，请先完全退出微信再还原。");
        return out;
    }
    if (!CopyFileW(bak.c_str(), c.dll.c_str(), FALSE)) {
        const DWORD e = GetLastError();
        out.push_back(L"错误：还原失败 err=" + std::to_wstring(e));
        if (e == ERROR_ACCESS_DENIED)
            AppendAccessDeniedLines(out, c.dll);
        return out;
    }
    CoreLoad(c, {});
    ok = true;
    out.push_back(L"已还原原版。");
    return out;
}

// ---------- 图形界面（WeChatNotify 设置面板同款风格：D2D 自绘卡片窗口） ----------

namespace {

using Microsoft::WRL::ComPtr;

constexpr float kW = 480, kH = 440;
constexpr int kHitNone = 0, kHitPatch = 1, kHitRestore = 2, kHitReload = 3, kHitClose = 4, kHitOpen = 5;

HWND g_wnd = nullptr;
ComPtr<ID2D1Factory> g_d2d;
ComPtr<IDWriteFactory> g_dw;
ComPtr<ID2D1HwndRenderTarget> g_rt;
ComPtr<IDWriteTextFormat> g_fTitle, g_fBody, g_fSmall;
float g_s = 1.0f;
Core g_core;
std::vector<std::wstring> g_args; // 拖拽 / 命令行带的路径
bool g_dark = false;
int g_hover = kHitNone;
std::vector<std::wstring> g_result; // 最近一次操作的输出
bool g_resultOk = false;
std::wstring g_adminNote; // 目录可写性预检提示（C）：空 = 无问题

struct Palette {
    D2D1_COLOR_F bg, card, border, text, sub, accent, ctrlBg, err, hover;
};

Palette PaletteNow()
{
    if (g_dark)
        return {{32 / 255.0f, 32 / 255.0f, 32 / 255.0f, 1},
                {43 / 255.0f, 43 / 255.0f, 43 / 255.0f, 1},
                {58 / 255.0f, 58 / 255.0f, 58 / 255.0f, 1},
                {245 / 255.0f, 245 / 255.0f, 245 / 255.0f, 1},
                {168 / 255.0f, 168 / 255.0f, 168 / 255.0f, 1},
                {7 / 255.0f, 214 / 255.0f, 106 / 255.0f, 1},
                {56 / 255.0f, 56 / 255.0f, 56 / 255.0f, 1},
                {209 / 255.0f, 71 / 255.0f, 64 / 255.0f, 1},
                {1, 1, 1, 0.06f}};
    return {{243 / 255.0f, 243 / 255.0f, 243 / 255.0f, 1},
            {1, 1, 1, 1},
            {227 / 255.0f, 227 / 255.0f, 227 / 255.0f, 1},
            {27 / 255.0f, 27 / 255.0f, 27 / 255.0f, 1},
            {103 / 255.0f, 103 / 255.0f, 103 / 255.0f, 1},
            {7 / 255.0f, 193 / 255.0f, 96 / 255.0f, 1},
            {235 / 255.0f, 235 / 255.0f, 235 / 255.0f, 1},
            {209 / 255.0f, 71 / 255.0f, 64 / 255.0f, 1},
            {0, 0, 0, 0.04f}};
}

bool SystemDark()
{
    DWORD v = 1, cb = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &v, &cb) != ERROR_SUCCESS)
        return false;
    return v == 0;
}

void Text(const std::wstring& t, float x, float y, float w, float h, IDWriteTextFormat* f, ID2D1Brush* b,
          DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING)
{
    if (!f || t.empty())
        return;
    f->SetTextAlignment(align);
    ComPtr<IDWriteTextLayout> lay;
    if (FAILED(g_dw->CreateTextLayout(t.c_str(), UINT(t.size()), f, w, h, lay.GetAddressOf())) || !lay)
        return;
    g_rt->DrawTextLayout(D2D1::Point2F(x, y), lay.Get(), b);
}

void TextClipped(const std::wstring& t, float x, float y, float w, float h, IDWriteTextFormat* f, ID2D1Brush* b)
{
    if (!f || t.empty() || w <= 0)
        return;
    f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    ComPtr<IDWriteTextLayout> lay;
    if (FAILED(g_dw->CreateTextLayout(t.c_str(), UINT(t.size()), f, w, h, lay.GetAddressOf())) || !lay)
        return;
    ComPtr<IDWriteInlineObject> sign;
    g_dw->CreateEllipsisTrimmingSign(f, sign.GetAddressOf());
    DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    lay->SetTrimming(&trimming, sign.Get());
    g_rt->DrawTextLayout(D2D1::Point2F(x, y), lay.Get(), b);
}

bool InRect(const D2D1_RECT_F& r, float x, float y)
{
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

int HitAt(float px, float py)
{
    const float x = px / g_s, y = py / g_s;
    const D2D1_RECT_F rClose{kW - 44, 12, kW - 16, 40};
    // 底部 4 颗按钮统一 103 宽、间距 12（448 = 4×103 + 3×12）
    const D2D1_RECT_F rBtnPatch{16, kH - 64, 119, kH - 28};
    const D2D1_RECT_F rBtnRestore{131, kH - 64, 234, kH - 28};
    const D2D1_RECT_F rBtnOpen{246, kH - 64, 349, kH - 28};
    const D2D1_RECT_F rBtnReload{361, kH - 64, 464, kH - 28};
    if (InRect(rClose, x, y)) return kHitClose;
    if (InRect(rBtnPatch, x, y)) return kHitPatch;
    if (InRect(rBtnRestore, x, y)) return kHitRestore;
    if (InRect(rBtnOpen, x, y)) return kHitOpen;
    if (InRect(rBtnReload, x, y)) return kHitReload;
    return kHitNone;
}

void Render()
{
    if (!g_rt) {
        const D2D1_SIZE_U px = D2D1::SizeU(UINT(kW * g_s), UINT(kH * g_s));
        const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_UNKNOWN, D2D1_ALPHA_MODE_UNKNOWN), 96, 96);
        if (FAILED(g_d2d->CreateHwndRenderTarget(props, D2D1::HwndRenderTargetProperties(g_wnd, px), g_rt.GetAddressOf())) ||
            !g_rt)
            return;
    }
    const Palette p = g_dark ? PaletteNow() : PaletteNow();
    g_rt->BeginDraw();
    g_rt->SetTransform(D2D1::Matrix3x2F::Scale(g_s, g_s));
    g_rt->Clear(p.bg);

    ComPtr<ID2D1SolidColorBrush> text, sub, card, border, accent, err, hover, white, ctrlBg;
    g_rt->CreateSolidColorBrush(p.text, text.GetAddressOf());
    g_rt->CreateSolidColorBrush(p.sub, sub.GetAddressOf());
    g_rt->CreateSolidColorBrush(p.card, card.GetAddressOf());
    g_rt->CreateSolidColorBrush(p.border, border.GetAddressOf());
    g_rt->CreateSolidColorBrush(p.accent, accent.GetAddressOf());
    g_rt->CreateSolidColorBrush(p.err, err.GetAddressOf());
    g_rt->CreateSolidColorBrush(p.hover, hover.GetAddressOf());
    g_rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1), white.GetAddressOf());
    g_rt->CreateSolidColorBrush(p.ctrlBg, ctrlBg.GetAddressOf());

    const float pad = 16;

    // 标题栏：琥珀色「!」警示徽标 + 标题（风险提醒）
    {
        ComPtr<ID2D1SolidColorBrush> amber;
        g_rt->CreateSolidColorBrush(D2D1::ColorF(0.902f, 0.635f, 0.235f), amber.GetAddressOf());
        g_rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(pad, pad, pad + 24, pad + 24), 6, 6), amber.Get());
        Text(L"!", pad, pad, 24, 24, g_fTitle.Get(), white.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
        Text(L"风险提醒", pad + 36, pad + 1, 200, 28, g_fTitle.Get(), text.Get());
    }

    // 关闭按钮
    const D2D1_RECT_F rClose{kW - 44, 12, kW - 16, 40};
    if (g_hover == kHitClose)
        g_rt->FillRoundedRectangle(D2D1::RoundedRect(rClose, 6, 6), hover.Get());
    {
        ComPtr<ID2D1SolidColorBrush> x;
        g_rt->CreateSolidColorBrush(g_hover == kHitClose ? p.text : p.sub, x.GetAddressOf());
        const float cx = (rClose.left + rClose.right) / 2, cy = (rClose.top + rClose.bottom) / 2;
        g_rt->DrawLine(D2D1::Point2F(cx - 5, cy - 5), D2D1::Point2F(cx + 5, cy + 5), x.Get(), 1.4f);
        g_rt->DrawLine(D2D1::Point2F(cx + 5, cy - 5), D2D1::Point2F(cx - 5, cy + 5), x.Get(), 1.4f);
    }

    // 卡片（实现原理页同款）
    const D2D1_RECT_F rCard{pad, 56, kW - pad, kH - 76};
    g_rt->FillRoundedRectangle(D2D1::RoundedRect(rCard, 8, 8), card.Get());
    g_rt->DrawRoundedRectangle(D2D1::RoundedRect(rCard, 8, 8), border.Get(), 1.0f);

    const float left = pad + 20, textW = kW - pad * 2 - 40;
    float y = rCard.top + 18;

    // 正文（风险提醒）
    Text(L"本工具将修改微信文件，强制开启无障碍阅读。", left, y, textW, 25, g_fBody.Get(), text.Get());
    y += 25 + 12;

    // 分隔线
    g_rt->DrawLine(D2D1::Point2F(left, y), D2D1::Point2F(left + textW, y), border.Get(), 1.0f);
    y += 16;

    // 注意事项（圆点 + 括号补充说明，实现原理页同款）
    auto bullet = [&](const wchar_t* main, const wchar_t* note, bool last) {
        g_rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(left + 4, y + 12.5f + 1), 2.2f, 2.2f), accent.Get());
        Text(main, left + 14, y, textW - 14, 25, g_fBody.Get(), text.Get());
        y += 25;
        Text(note, left + 14, y, textW - 14, 21, g_fSmall.Get(), sub.Get());
        y += 21 + (last ? 0 : 12);
    };
    bullet(L"打补丁前请完全退出微信", L"（微信运行时文件被占用，无法写入）", false);
    bullet(L"原文件备份为 Weixin.dll.bak", L"（已有 .bak 就顺延为 .bakk、.bakkk）", true);
    y += 6;

    // 状态区
    if (!g_core.error.empty()) {
        TextClipped(L"错误：" + g_core.error, left, y, textW, 18, g_fSmall.Get(), err.Get());
        y += 18;
    } else if (g_core.dll.empty()) {
        Text(L"正在分析微信文件……", left, y, textW, 18, g_fSmall.Get(), sub.Get());
        y += 18;
    } else {
        TextClipped(L"目标：" + g_core.dll, left, y, textW, 18, g_fSmall.Get(), sub.Get());
        y += 18;
        const SetterSite& st = g_core.found.begin()->second;
        wchar_t line[128]{};
        uint32_t patch_rva = 0;
        g_core.img.OffToRva(st.patch_off, patch_rva);
        swprintf(line, 128, L"补丁点 RVA=0x%08X    开关 RVA=0x%08X    初始值=%d", patch_rva, st.flag_rva,
                 g_core.img.data[st.flag_off]);
        Text(line, left, y, textW, 18, g_fSmall.Get(), sub.Get());
        y += 18;
        Text(st.patched ? L"状态：已打补丁（无障碍读取控件常开）" : L"状态：未打补丁（微信按自己的配置关掉无障碍树）",
             left, y, textW, 18, g_fSmall.Get(), st.patched ? accent.Get() : sub.Get());
        y += 18;
        if (!g_adminNote.empty()) {
            TextClipped(g_adminNote, left, y, textW, 18, g_fSmall.Get(), err.Get());
            y += 18;
        }
    }

    // 操作结果（最多 2 行，成功绿 / 失败红）
    size_t n = 0;
    for (auto& l : g_result) {
        TextClipped(l, left, y, textW, 18, g_fSmall.Get(), g_resultOk ? accent.Get() : err.Get());
        y += 18;
        if (++n >= 2)
            break;
    }

    // 按钮（关于页同款；打补丁用主色强调）
    auto btn = [&](const D2D1_RECT_F& r, const wchar_t* label, int hit, bool primary) {
        const bool hot = g_hover == hit;
        if (primary) {
            g_rt->FillRoundedRectangle(D2D1::RoundedRect(r, 6, 6), accent.Get());
            Text(label, r.left, r.top, r.right - r.left, r.bottom - r.top, g_fBody.Get(), white.Get(),
                 DWRITE_TEXT_ALIGNMENT_CENTER);
        } else {
            g_rt->FillRoundedRectangle(D2D1::RoundedRect(r, 6, 6), hot ? ctrlBg.Get() : card.Get());
            g_rt->DrawRoundedRectangle(D2D1::RoundedRect(r, 6, 6), border.Get(), 1.0f);
            Text(label, r.left, r.top, r.right - r.left, r.bottom - r.top, g_fBody.Get(), text.Get(),
                 DWRITE_TEXT_ALIGNMENT_CENTER);
        }
    };
    btn(D2D1_RECT_F{16, kH - 64, 119, kH - 28}, L"打补丁", kHitPatch, false);
    btn(D2D1_RECT_F{131, kH - 64, 234, kH - 28}, L"还原", kHitRestore, false);
    btn(D2D1_RECT_F{246, kH - 64, 349, kH - 28}, L"打开", kHitOpen, false);
    btn(D2D1_RECT_F{361, kH - 64, 464, kH - 28}, L"刷新状态", kHitReload, false);

    g_rt->EndDraw();
}

// 装载/重载后探测目标目录可写性（C），提前在状态区提示
void ProbeWritable()
{
    g_adminNote.clear();
    if (g_core.dll.empty()) return;
    const std::wstring dir = g_core.dll.substr(0, g_core.dll.find_last_of(L"\\"));
    DWORD probeErr = 0;
    if (DirWritable(dir, probeErr)) return;
    if (IsElevated())
        g_adminNote = L"⚠ 目录写入被拒绝（杀软？）：补丁可能失败";
    else
        g_adminNote = L"⚠ 目标目录需要管理员权限：打补丁时会自动请求提权（UAC 弹窗）";
}

// 撞权限墙（err=5 且未提权）后（B）：弹 UAC 用管理员身份重跑补丁子命令，
// 结果写临时文件带回面板显示（独立工具 WeChatA11yPatch 同款套路）
void TryElevateAndRun(int hit)
{
    if (MessageBoxW(g_wnd,
                    L"微信目录需要管理员权限才能写入。\n是否以管理员身份重新执行？",
                    L"修复读不到会话", MB_YESNO | MB_ICONQUESTION) != IDYES) {
        g_result.assign({L"已取消管理员授权，未执行。"});
        g_resultOk = false;
        return;
    }
    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring resFile = std::wstring(tmp) + L"wcn_a11y_result.txt";
    DeleteFileW(resFile.c_str());
    std::wstring params = L"--a11y-elevated ";
    params += hit == kHitRestore ? L"restore" : L"patch";
    for (auto& a : g_args) params += L" \"" + a + L"\"";
    params += L" --a11y-out=\"" + resFile + L"\"";
    SHELLEXECUTEINFOW sei{sizeof sei};
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = self;
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;
    if (ShellExecuteExW(&sei) && sei.hProcess) {
        WaitForSingleObject(sei.hProcess, 180000);
        CloseHandle(sei.hProcess);
        // 读回 UTF-8 结果（首行 OK/FAIL，其后为输出行）
        HANDLE fh = CreateFileW(resFile.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                nullptr, OPEN_EXISTING, 0, nullptr);
        if (fh != INVALID_HANDLE_VALUE) {
            std::string raw;
            char buf[4096];
            DWORD got = 0;
            while (ReadFile(fh, buf, sizeof buf, &got, nullptr) && got)
                raw.append(buf, got);
            CloseHandle(fh);
            DeleteFileW(resFile.c_str());
            const int wn = MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), int(raw.size()), nullptr, 0);
            std::vector<std::wstring> lines;
            if (wn > 0) {
                std::wstring wraw(size_t(wn), L'\0');
                MultiByteToWideChar(CP_UTF8, 0, raw.c_str(), int(raw.size()), wraw.data(), wn);
                size_t pos = 0;
                while (pos <= wraw.size()) {
                    const size_t nl = wraw.find(L'\n', pos);
                    std::wstring line = wraw.substr(pos, nl == std::wstring::npos ? std::wstring::npos : nl - pos);
                    if (!line.empty() && line.back() == L'\r') line.pop_back();
                    if (!line.empty()) lines.push_back(line);
                    if (nl == std::wstring::npos) break;
                    pos = nl + 1;
                }
            }
            g_resultOk = !lines.empty() && lines.front() == L"OK";
            if (!lines.empty())
                lines.erase(lines.begin());
            g_result = lines;
        } else {
            g_result.assign({L"管理员进程的结果没读回来，可点「刷新状态」查看。"});
            g_resultOk = false;
        }
    } else {
        g_result.assign({L"已取消管理员授权，未执行。"});
        g_resultOk = false;
    }
}

void DoAction(int hit)
{
    SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    UpdateWindow(g_wnd);
    if (hit == kHitReload) {
        g_result.clear();
        CoreLoad(g_core, g_args);
        ProbeWritable();
    } else if (hit == kHitPatch) {
        if (!g_core.error.empty() && g_core.dll.empty())
            CoreLoad(g_core, g_args);
        bool ok = false;
        g_result = CorePatch(g_core, ok);
        g_resultOk = ok;
        if (!ok && NeedsAdmin(g_result) && !IsElevated())
            TryElevateAndRun(hit);
    } else if (hit == kHitRestore) {
        bool ok = false;
        g_result = CoreRestore(g_core, ok);
        g_resultOk = ok;
        if (!ok && NeedsAdmin(g_result) && !IsElevated())
            TryElevateAndRun(hit);
    } else if (hit == kHitOpen) {
        // 注册表没有微信信息时的手动入口：文件对话框选择 Weixin.dll
        wchar_t file[MAX_PATH * 2]{};
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof ofn;
        ofn.hwndOwner = g_wnd;
        ofn.lpstrFilter = L"Weixin.dll\0Weixin.dll\0所有文件\0*.*\0";
        ofn.lpstrFile = file;
        ofn.nMaxFile = MAX_PATH * 2;
        ofn.lpstrTitle = L"选择微信安装目录下的 Weixin.dll";
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
        if (GetOpenFileNameW(&ofn)) {
            g_args.assign(1, file);
            g_result.clear();
            CoreLoad(g_core, g_args);
            ProbeWritable();
        }
    }
    SetCursor(LoadCursorW(nullptr, IDC_ARROW));
    InvalidateRect(g_wnd, nullptr, FALSE);
    UpdateWindow(g_wnd);
}

bool g_tracking = false;

LRESULT CALLBACK WndProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_PAINT:
        Render();
        ValidateRect(wnd, nullptr);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_MOUSEMOVE: {
        const int hit = HitAt(float(GET_X_LPARAM(lp)), float(GET_Y_LPARAM(lp)));
        if (hit != g_hover) {
            g_hover = hit;
            InvalidateRect(wnd, nullptr, FALSE);
        }
        if (!g_tracking) {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, wnd, 0};
            TrackMouseEvent(&tme);
            g_tracking = true;
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        g_tracking = false;
        if (g_hover != kHitNone) {
            g_hover = kHitNone;
            InvalidateRect(wnd, nullptr, FALSE);
        }
        return 0;
    case WM_LBUTTONDOWN:
        SetCapture(wnd);
        return 0;
    case WM_LBUTTONUP: {
        ReleaseCapture();
        const int hit = HitAt(float(GET_X_LPARAM(lp)), float(GET_Y_LPARAM(lp)));
        if (hit == kHitClose)
            DestroyWindow(wnd);
        else if (hit != kHitNone)
            DoAction(hit);
        return 0;
    }
    case WM_NCHITTEST: {
        // 标题栏区域可拖动（关闭按钮除外）
        POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(wnd, &pt);
        if (HitAt(float(pt.x), float(pt.y)) == kHitNone && pt.y / g_s < 48)
            return HTCAPTION;
        return HTCLIENT;
    }
    case WM_DESTROY:
        // 这里是主程序里的一个面板，绝不能用 PostQuitMessage，
        // 否则关掉补丁面板会把整个托盘程序退掉。清空句柄，下次还能重新开。
        g_wnd = nullptr;
        g_rt.Reset(); // D2D target 绑在旧窗口上，不释放的话重开面板会画不出来
        g_hover = kHitNone;
        g_tracking = false;
        // 面板一打开就会把整份 Weixin.dll（~200MB）读进 g_core 做特征扫描。关掉必须还回去，
        // 否则这块内存会在托盘进程里常驻到退出（v1.9 的补丁是独立 exe，读完随进程消失，看
        // 不出这个问题；v2.0 内置成面板后就暴露了）。下次打开会重新读一遍，代价就是那 1–2 秒。
        g_core = Core{};
        g_result.clear();
        g_args.clear();
        // D2D/DWrite 工厂与字体格式也一起放掉（ShowPanel 里都有 !ptr 判断，下次打开会重建）。
        // 留着它们等于把字体缓存和渲染缓存钉在托盘进程里，白白多占几十 MB。
        g_fSmall.Reset();
        g_fBody.Reset();
        g_fTitle.Reset();
        g_dw.Reset();
        g_d2d.Reset();
        return 0;
    }
    return DefWindowProcW(wnd, msg, wp, lp);
}

bool ShowPanel(HINSTANCE inst)
{
    // 已经开着就前置，不重复创建（菜单连点两次不会出两个面板）
    if (g_wnd && IsWindow(g_wnd)) {
        ShowWindow(g_wnd, SW_SHOW);
        SetForegroundWindow(g_wnd);
        return true;
    }
    g_args.clear(); // 从托盘菜单进来没有拖入的文件，走自动扫描
    g_dark = SystemDark();

    if (!g_d2d && FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, g_d2d.GetAddressOf())))
        return false;
    if (!g_dw && FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                            reinterpret_cast<IUnknown**>(g_dw.GetAddressOf()))))
        return false;
    if (!g_fTitle) {
        auto fmt = [&](ComPtr<IDWriteTextFormat>& out, float size, DWRITE_FONT_WEIGHT weight) {
            g_dw->CreateTextFormat(L"Microsoft YaHei UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                   DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", out.GetAddressOf());
            if (out) {
                out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            }
        };
        fmt(g_fTitle, 18, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        fmt(g_fBody, 14, DWRITE_FONT_WEIGHT_NORMAL);
        fmt(g_fSmall, 12, DWRITE_FONT_WEIGHT_NORMAL);
    }

    const UINT dpi = GetDpiForSystem();
    g_s = (dpi ? dpi : 96) / 96.0f;
    const int w = int(kW * g_s), h = int(kH * g_s);
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int x = work.left + ((work.right - work.left) - w) / 2;
    const int yy = work.top + ((work.bottom - work.top) - h) / 2;

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"WeChatA11yPatchWnd";
    RegisterClassW(&wc);

    g_wnd = CreateWindowExW(0, wc.lpszClassName, L"微信无障碍读取控件补丁", WS_POPUP,
                            x, yy, w, h, nullptr, nullptr, inst, nullptr);
    if (!g_wnd) {
        wcn::Log(L"a11y: 面板窗口创建失败 err=%lu", GetLastError());
        return false;
    }

    // Win11：圆角 + 深浅色标题栏 + 去掉 DWM 自带边框线（面板 ApplyDwm 同款）
    const DWORD corner = 2; // DWMWCP_ROUND
    DwmSetWindowAttribute(g_wnd, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &corner, sizeof(corner));
    const BOOL darkMode = g_dark ? TRUE : FALSE;
    DwmSetWindowAttribute(g_wnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &darkMode, sizeof(darkMode));
    const DWORD borderNone = 0xFFFFFFFE; // DWMWA_COLOR_NONE
    DwmSetWindowAttribute(g_wnd, 34, &borderNone, sizeof(borderNone));

    ShowWindow(g_wnd, SW_SHOW);
    SetForegroundWindow(g_wnd);
    UpdateWindow(g_wnd);
    CoreLoad(g_core, g_args); // 初始分析（1~2 秒，窗口先显示再冻结一次）
    ProbeWritable();
    InvalidateRect(g_wnd, nullptr, FALSE);
    UpdateWindow(g_wnd);
    return true;
}

} // namespace

// 主程序调用入口：打开（或前置）补丁面板。窗口生命周期交给主程序的消息循环。
bool ShowA11yPanel(HINSTANCE inst)
{
    return ShowPanel(inst);
}

// 提权子进程入口（B）：WeChatNotify.exe --a11y-elevated patch|restore [目标路径] --a11y-out=<文件>
// 管理员身份只跑这一件补丁操作、把 UTF-8 结果写进 outFile（首行 OK/FAIL）后立即退出，
// 不创建托盘、不进消息循环。outFile 为空时只返回是否成功（结果行丢弃）。
int A11yElevatedMain(const std::vector<std::wstring>& args, const std::wstring& outFile)
{
    std::wstring verb;
    std::vector<std::wstring> target;
    for (auto& a : args) {
        if (a == L"patch" || a == L"restore" || a == L"status")
            verb = a;
        else
            target.push_back(a);
    }
    Core c;
    CoreLoad(c, target);
    bool ok = false;
    std::vector<std::wstring> lines;
    if (verb == L"patch") {
        lines = CorePatch(c, ok);
    } else if (verb == L"restore") {
        lines = CoreRestore(c, ok);
    } else {
        if (!c.error.empty()) {
            lines.push_back(L"错误：" + c.error);
        } else if (!c.dll.empty()) {
            const SetterSite& st = c.found.begin()->second;
            lines.push_back(st.patched ? L"状态：已打补丁（无障碍读取控件常开）"
                                       : L"状态：未打补丁（微信按自己的配置关掉无障碍树）");
            ok = true;
        }
    }
    if (!outFile.empty()) {
        std::string utf8;
        auto addLine = [&](const std::wstring& l) {
            const int n = WideCharToMultiByte(CP_UTF8, 0, l.c_str(), -1, nullptr, 0, nullptr, nullptr);
            std::vector<char> b(static_cast<size_t>(n));
            WideCharToMultiByte(CP_UTF8, 0, l.c_str(), -1, b.data(), n, nullptr, nullptr);
            utf8 += b.data();
            utf8 += '\n';
        };
        addLine(ok ? L"OK" : L"FAIL");
        for (auto& l : lines) addLine(l);
        HANDLE h = CreateFileW(outFile.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD wrote = 0;
            WriteFile(h, utf8.data(), DWORD(utf8.size()), &wrote, nullptr);
            CloseHandle(h);
        }
    }
    return ok ? 0 : 1;
}
