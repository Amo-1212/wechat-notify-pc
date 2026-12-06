#pragma once

#include <string>

namespace wcn {

// %LOCALAPPDATA%\WeChatNotify（首次调用时创建）
std::wstring AppDataDir();
void SetLogEnabled(bool on);
void Log(const wchar_t* fmt, ...);

} // namespace wcn
