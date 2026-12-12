@echo off
setlocal

set "ROOT=%~dp0.."
set "SRC=%ROOT%\src\bifrost.cpp"
set "DEF=%ROOT%\src\bifrost.def"
set "BUILDDIR=%ROOT%\build"
set "OBJ=%BUILDDIR%\bifrost.o"
set "OUT=%BUILDDIR%\Bifrost64.dll"

if not exist "%BUILDDIR%" mkdir "%BUILDDIR%"

where cl >nul 2>&1
if %errorlevel%==0 (
    echo [MSVC] Building %OUT% ...
    cl /nologo /LD /MT /O2 /W4 /EHsc- /GR- /DUNICODE /D_UNICODE /I"%ROOT%\include" "%SRC%" /link /DEF:"%DEF%" /OUT:"%OUT%" ole32.lib user32.lib advapi32.lib kernel32.lib
    if errorlevel 1 exit /b 1
    echo [OK] Built %OUT%
    exit /b 0
)

set "GCC=C:\mingw64\bin\gcc.exe"
set "GPP=C:\mingw64\bin\g++.exe"
if not exist "%GPP%" (
    for /f "delims=" %%i in ('where g++ 2^>nul') do set "GPP=%%i"
    for /f "delims=" %%i in ('where gcc 2^>nul') do set "GCC=%%i"
)

if exist "%GPP%" (
    echo [MinGW-w64] Building %OUT% ...
    "%GPP%" -c -O2 -fno-exceptions -fno-rtti -Wall -Wextra -DUNICODE -D_UNICODE -I"%ROOT%\include" "%SRC%" -o "%OBJ%"
    if errorlevel 1 exit /b 1
    "%GCC%" -shared -s -static-libgcc "%OBJ%" "%DEF%" -o "%OUT%" -lole32 -luuid -luser32 -ladvapi32 -lkernel32 -Wl,--enable-stdcall-fixup
    if errorlevel 1 exit /b 1
    del /q "%OBJ%" 2>nul
    echo [OK] Built %OUT%
    exit /b 0
)

echo [ERROR] Neither MSVC (cl.exe) nor x64 MinGW-w64 (g++.exe) found in PATH.
exit /b 1
