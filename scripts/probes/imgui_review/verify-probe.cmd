@echo off
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 exit /b 1
for %%V in (old new) do (
    pushd "%~dp0%%V"
    cl /nologo /std:c++17 /EHsc /O2 /MD /Icore\src\imgui ..\probe.cpp imgui.obj imgui_draw.obj imgui_widgets.obj imgui_tables.obj /Fe:probe.exe
    if errorlevel 1 exit /b 1
    probe.exe "D:\src\SDRPlusPlus\root\res\fonts\Roboto-Medium.ttf"
    probe.exe -numeric
    popd
)
