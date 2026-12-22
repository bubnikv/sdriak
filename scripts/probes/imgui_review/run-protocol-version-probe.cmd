@echo off
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 exit /b 1
cd /d "%~dp0"
cl /nologo /std:c++17 /EHsc /O2 /MD /I"..\..\core\src" /I"..\..\core\src\imgui" protocol-version-probe.cpp /Fe:protocol-version-probe.exe
if errorlevel 1 exit /b 1
protocol-version-probe.exe
exit /b %errorlevel%
