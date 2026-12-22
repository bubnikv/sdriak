@echo off
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 exit /b 1
pushd "%~dp0new"
cl /nologo /std:c++17 /EHsc /O2 /MD /FIinitializer_list /Icore\src\imgui ..\deactivate-probe.cpp imgui.obj imgui_draw.obj imgui_widgets.obj imgui_tables.obj /Fe:deactivate-probe.exe
if errorlevel 1 exit /b 1
deactivate-probe.exe
exit /b %errorlevel%
