cmake_minimum_required(VERSION 3.25)
project(WeChatNotify LANGUAGES CXX)

# 静态链接 CRT：分发给别人时对方机器可能没装 VC++ 运行库，
# /MD 会直接报「找不到 VCRUNTIME140_1.dll」，看起来像「程序打不开」。
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")


set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(WeChatNotify WIN32
    src/main.cpp
    src/stats.cpp
    src/card.cpp
    src/gpu_render.cpp
    src/uia_reader.cpp
    src/wechat_parse.cpp
    src/log.cpp
    src/settings.cpp
    src/toast.cpp
    src/traymenu.cpp
    src/a11y_panel.cpp
    src/update.cpp
    src/donors.cpp
    res/app.rc
)

set_source_files_properties(res/app.rc PROPERTIES VS_TOOL_OVERRIDE "ResourceCompile")

target_compile_definitions(WeChatNotify PRIVATE
    UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00
)

target_compile_options(WeChatNotify PRIVATE /utf-8 /EHsc /W4)

# WGC / z-order 合成：C++/WinRT 投影头（Windows SDK 自带 cppwinrt）
file(GLOB _wcn_winrt_inc "C:/Program Files (x86)/Windows Kits/10/Include/*/cppwinrt")
if(_wcn_winrt_inc)
    list(SORT _wcn_winrt_inc)
    list(GET _wcn_winrt_inc -1 _wcn_winrt_inc)
    target_include_directories(WeChatNotify PRIVATE "${_wcn_winrt_inc}")
endif()

target_link_libraries(WeChatNotify PRIVATE
    d2d1 dwrite windowscodecs uiautomationcore ole32 oleaut32
    user32 gdi32 shell32 shlwapi dwmapi comctl32 advapi32 version comdlg32
    windowsapp runtimeobject winhttp crypt32
    d3d11 dxgi dcomp
)

# 独立小工具：只设置 SPI_SETSCREENREADER 标志，让微信 4.x 加载完整 UIA 树。
# 静态链接 CRT，不依赖运行库；产物复制到 dist\a11y\。
add_executable(WeChatA11y WIN32
    a11y/a11y_main.cpp
)

target_compile_definitions(WeChatA11y PRIVATE
    UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00
)

target_compile_options(WeChatA11y PRIVATE /utf-8 /EHsc /W4)

target_link_libraries(WeChatA11y PRIVATE user32 gdi32 shell32 advapi32)

# 独立补丁工具：直接补 Weixin.dll 的 accessibility_enable_scheme。
# 与主程序内置面板功能相同，但补丁撞权限墙（err=5，微信装在 Program Files 等
# 受保护目录）时会自动弹 UAC 提权重跑；产物复制到 dist 根目录。
add_executable(WeChatA11yPatch WIN32
    a11y/a11y_patch.cpp
    a11y/a11y_patch.rc
)

set_source_files_properties(a11y/a11y_patch.rc PROPERTIES VS_TOOL_OVERRIDE "ResourceCompile")

target_compile_definitions(WeChatA11yPatch PRIVATE
    UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00
)

target_compile_options(WeChatA11yPatch PRIVATE /utf-8 /EHsc /W4)

# manifest 由 a11y_patch.rc 内嵌（资源 1），链接器不能再生成一份，否则 CVT1100 资源重复
target_link_options(WeChatA11yPatch PRIVATE /MANIFEST:NO)

target_link_libraries(WeChatA11yPatch PRIVATE
    d2d1 dwrite dwmapi user32 gdi32 shell32 advapi32 comdlg32
)
