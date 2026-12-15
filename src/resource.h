// 资源 ID：exe 图标、托盘图标、卡片头像共用同一个。
#pragma once

#define IDI_APPICON 101

// 打赏页二维码（RCDATA 内嵌 PNG，res/app.rc 引用 res/donate_qr.png）
#define IDR_DONATE_PNG 130

// 版本号（与 res/app.rc 的 FILEVERSION 保持一致）：诊断报告读不到版本资源时兜底用。
#define WCN_VERSION_WSTR L"2.5.1"
