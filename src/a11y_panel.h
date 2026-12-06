#pragma once

#include <windows.h>

// 微信无障碍读取补丁面板（原来独立的 WeChatA11yPatch.exe，已并入主程序）。
// 打开或前置面板；窗口不自己跑消息循环，由主程序主循环驱动。
bool ShowA11yPanel(HINSTANCE inst);

// 提权子进程入口：面板撞 err=5 时用 UAC 拉起 WeChatNotify.exe --a11y-elevated 调到这里。
// args 为去掉 --a11y-elevated 和 --a11y-out 后的剩余参数（patch|restore + 目标路径）。
// 只跑补丁操作、结果写 outFile（UTF-8，首行 OK/FAIL）后立即退出。主程序在单实例/托盘之前调用。
int A11yElevatedMain(const std::vector<std::wstring>& args, const std::wstring& outFile);
