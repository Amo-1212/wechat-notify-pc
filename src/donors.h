// 在线打赏榜：从公开仓库拉取 donors.json 与头像，内存/本地缓存，离线用内嵌默认榜。
#pragma once

#include <string>
#include <vector>
#include <windows.h>

namespace wcn::donors {

struct Seat {
    std::wstring name;      // 空 = 「虚以待位」
    std::wstring avatar;    // 头像文件名，空 = 内嵌头像 / 人形占位
    std::wstring avatarB64; // 可选：内嵌 PNG 的 base64，优先于单独下载
};

struct Snapshot {
    std::vector<Seat> seats; // 固定 9 项（名次 1..9）
    std::wstring revision;   // JSON version/updated，用于判断变化
};

// 当前内存快照（线程安全，始终 9 项；未拉取成功时为内嵌默认榜）
Snapshot Get();

// 已下载头像的本地路径（文件不存在返回空）
std::wstring AvatarPath(const std::wstring& file);

// 后台异步拉取（1 小时内不重复；force=true 强制）。完成后 PostMessage(notifyHwnd, WM_APP+77, 0, 0)。
void RequestRefresh(HWND notifyHwnd = nullptr, bool force = false);

} // namespace wcn::donors
