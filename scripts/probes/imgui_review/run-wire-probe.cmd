@echo off
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 exit /b 1
cd /d "%~dp0"
cl /nologo /std:c++17 /EHsc /O2 /MD /Isource\core\src /Isource\core\src\imgui wire-probe.cpp win-build-no-pdb\core\sdriak_core.lib /Fe:wire-probe.exe
if errorlevel 1 exit /b 1
set "PATH=%~dp0win-build-no-pdb\RelWithDebInfo;D:\src\SDRPlusPlus\deps\build-default-RelWithDebInfo\destdir\usr\local\bin;%PATH%"
wire-probe.exe
exit /b %errorlevel%
