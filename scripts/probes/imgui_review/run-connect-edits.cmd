@echo off
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 exit /b 1
set "cmakebin=C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin"
set "PATH=%cmakebin%;C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;D:\src\SDRPlusPlus\deps\build-default-RelWithDebInfo\destdir\usr\local\bin;%PATH%"
cmake --build "%~dp0win-build-no-pdb" --parallel 8 --target spyserver_source rfspace_source rtl_tcp_source mirisdr_source sdriak_server_source sdriak_server_session_tests
exit /b %errorlevel%
