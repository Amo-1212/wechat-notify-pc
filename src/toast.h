// Win11 原生通知（Toast）后端。
// 未打包 exe 必须先在 HKCU 注册 AUMID，否则 Show() 静默失败。
#pragma once

#include <string>

namespace wcn {

// 注册 AUMID（DisplayName / IconUri）。iconSource 传 exe 路径即可，系统会取它的图标。
bool ToastInit(const std::wstring& exePath);

// 注册 wechatnotify: 协议，让点击通知能回到本程序。
bool ToastRegisterProtocol(const std::wstring& exePath);

// 发一条通知：标题 = 会话名，正文 = 摘要。seconds 只用来在 short(5s)/long(25s) 之间选。
// avatarPath 非空且文件存在时，标题左侧显示头像（appLogoOverride，圆形裁剪）。
// appName 非空时按它动态注册 AUMID，系统通知顶部的应用名显示它（跟随来源通知名）。
bool ToastShow(const std::wstring& chat, const std::wstring& summary, int seconds,
               const std::wstring& avatarPath = {}, const std::wstring& appName = {});

// 清空本程序发过的通知（退出时调用）。
void ToastClear();

} // namespace wcn
