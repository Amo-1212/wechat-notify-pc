// 自绘托盘右键菜单。
#pragma once

#include <windows.h>

#include <vector>

namespace wcn {

// 一项菜单。separator = true 时只画一条分隔线，其余字段忽略。
struct TrayMenuItem {
    const wchar_t* text = L"";
    UINT id = 0;
    bool checked = false;
    bool separator = false;
};

// 在屏幕坐标 pt 处弹出菜单：靠近屏幕右/下边缘时自动反向展开。
// 内部跑自己的模态消息循环，同步返回选中项的 id；Esc 或点别处取消返回 0。
UINT ShowTrayMenu(HWND owner, const std::vector<TrayMenuItem>& items, POINT pt);

} // namespace wcn
