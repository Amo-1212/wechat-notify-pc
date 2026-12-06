@echo off
call "C:/Program Files/Microsoft Visual Studio/2022/Community/VC/Auxiliary/Build/vcvars64.bat" >nul 2>&1
cl /nologo /std:c++20 /EHsc /utf-8 /O1 panel.cpp /Fe:panel_new.exe /link user32.lib shell32.lib
