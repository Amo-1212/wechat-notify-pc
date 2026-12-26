// 资源 ID：exe 图标、托盘图标、卡片头像共用同一个。
#pragma once

#define IDI_APPICON 101

// 打赏页二维码（RCDATA 内嵌 PNG，res/app.rc 引用 res/donate_qr.png）
#define IDR_DONATE_PNG 130

// 关于页「感谢支持」头像（RCDATA 内嵌 PNG，res/app.rc 引用 res/supporter_fish.png）
#define IDR_SUPPORTER_PNG 131

// 打赏榜皇冠 1~4 名（RCDATA 内嵌 PNG，res/app.rc 引用 res/crown_1..4.png）
#define IDR_CROWN1_PNG 132
#define IDR_CROWN2_PNG 133
#define IDR_CROWN3_PNG 134
#define IDR_CROWN4_PNG 135

// 版本号（与 res/app.rc 的 FILEVERSION 保持一致）：诊断报告读不到版本资源时兜底用。
#define WCN_VERSION_WSTR L"2.7.1"
