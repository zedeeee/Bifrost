@echo off
setlocal

set "ROOT=%~dp0.."
set "SRC=%ROOT%\src\bifrost.cpp"
set "RC=%ROOT%\src\bifrost.rc"
set "DEF=%ROOT%\src\bifrost.def"
set "BUILDDIR=%ROOT%\build"
set "OBJ=%BUILDDIR%\bifrost.o"
set "RES=%BUILDDIR%\bifrost.res"
set "OUT=%BUILDDIR%\Bifrost64.dll"

if not exist "%BUILDDIR%" mkdir "%BUILDDIR%"

where cl >nul 2>&1
if %errorlevel%==0 (
    echo [MSVC] Building %OUT% ...
    rc /nologo /fo "%RES%" "%RC%"
    if errorlevel 1 exit /b 1
    cl /nologo /LD /MT /O2 /W4 /EHsc- /GR- /guard:cf /sdl /D_CRT_SECURE_NO_WARNINGS /DUNICODE /D_UNICODE /I"%ROOT%\include" "%SRC%" "%RES%" /link /DEF:"%DEF%" /OUT:"%OUT%" /DYNAMICBASE /NXCOMPAT /HIGHENTROPYVA ole32.lib user32.lib advapi32.lib kernel32.lib bcrypt.lib
    if errorlevel 1 exit /b 1
    del /q "%RES%" 2>nul
    echo [OK] Built %OUT%
    exit /b 0
)

set "GCC="
set "GPP="
set "WINDRES="
for /f "delims=" %%i in ('where g++ 2^>nul') do if not defined GPP set "GPP=%%i"
for /f "delims=" %%i in ('where gcc 2^>nul') do if not defined GCC set "GCC=%%i"
for /f "delims=" %%i in ('where windres 2^>nul') do if not defined WINDRES set "WINDRES=%%i"
if not defined GPP set "GPP=C:\mingw64\bin\g++.exe"
if not defined GCC set "GCC=C:\mingw64\bin\gcc.exe"
if not defined WINDRES set "WINDRES=C:\mingw64\bin\windres.exe"

rem Modern MinGW-w64 CRTs (>= 2022) ship stack-protector support without libssp.a.
set "SSP_LINK="
for %%i in ("%GPP%") do if exist "%%~dpi..\lib\libssp.a" set "SSP_LINK=-Wl,-Bstatic -lssp -Wl,-Bdynamic"

if exist "%GPP%" (
    echo [MinGW-w64] Building %OUT% ...
    "%WINDRES%" "%RC%" -O coff -o "%RES%"
    if errorlevel 1 exit /b 1
    "%GPP%" -c -O2 -fno-exceptions -fno-rtti -fstack-protector-strong -Wall -Wextra -DUNICODE -D_UNICODE -I"%ROOT%\include" "%SRC%" -o "%OBJ%"
    if errorlevel 1 exit /b 1
    "%GCC%" -shared -s -static-libgcc "%OBJ%" "%RES%" "%DEF%" -o "%OUT%" %SSP_LINK% -lole32 -luuid -luser32 -ladvapi32 -lkernel32 -lbcrypt -Wl,--dynamicbase,--nxcompat,--high-entropy-va
    if errorlevel 1 exit /b 1
    del /q "%OBJ%" "%RES%" 2>nul
    echo [OK] Built %OUT%
    exit /b 0
)

echo [ERROR] Neither MSVC (cl.exe) nor x64 MinGW-w64 (g++.exe) found in PATH.
exit /b 1
