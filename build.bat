@echo off
setlocal
rem Builds build\version.dll (x64 version.dll proxy = the whole mod).
set VCVARS="C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
cd /d "%~dp0"
if not exist build mkdir build
call %VCVARS% >nul || exit /b 1
ml64 /nologo /c /Fobuild\proxy_asm.obj src\proxy.asm || exit /b 1
cl /nologo /std:c++17 /O2 /MT /EHsc /W3 /GS- /D_CRT_SECURE_NO_WARNINGS /DWIN32_LEAN_AND_MEAN /DNOMINMAX ^
   /Fobuild\ /Fdbuild\ src\main.cpp src\proxy.cpp src\gmrt.cpp src\ultrawide.cpp src\ui.cpp src\fps.cpp src\log.cpp build\proxy_asm.obj ^
   /LD /Febuild\version.dll /link /DEF:src\version.def kernel32.lib user32.lib || exit /b 1
exit /b 0
