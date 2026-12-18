@echo off
setlocal
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 exit /b 1
if not exist "%~dp0..\build\tests" mkdir "%~dp0..\build\tests"
pushd "%~dp0..\build\tests"
set "ngx=%~dp0..\extern\Streamline\external\ngx-sdk"
cl /nologo /EHsc /MD /O2 /std:c++20 /I"%ngx%\include" /FI"%~dp0nr_test_support.h" "%~dp0frame_warp_gpu.cpp" "%~dp0..\src\FrameWarp.cpp" /link "%ngx%\lib\Windows_x86_64\nvsdk_ngx_d.lib" dxgi.lib d3d12.lib d3dcompiler.lib runtimeobject.lib oleaut32.lib advapi32.lib user32.lib /OUT:frame-warp-gpu.exe
set "testResult=%errorlevel%"
popd
exit /b %testResult%
