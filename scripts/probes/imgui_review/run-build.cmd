@echo off
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 exit /b 1
set "cmakebin=C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin"
set "PATH=%cmakebin%;C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;%PATH%"
cd /d "%~dp0source"
cmake --preset msvc-x64-relwithdebinfo -B "%~dp0win-build" -DOPT_BUILD_DEPS=OFF -DOPT_BUILD_TESTS=ON -DCOPY_MSVC_REDISTRIBUTABLES=OFF "-DCMAKE_PREFIX_PATH=D:/src/SDRPlusPlus/deps/build-default-RelWithDebInfo/destdir/usr/local"
if errorlevel 1 exit /b 1
cmake --build "%~dp0win-build" --parallel 8
if errorlevel 1 exit /b 1
ctest --test-dir "%~dp0win-build" --output-on-failure --parallel 4
exit /b %errorlevel%
