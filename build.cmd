@echo off
setlocal enabledelayedexpansion

set "ROOT=%~dp0"
if "%ROOT:~-1%"=="\" set "ROOT=%ROOT:~0,-1%"
set "MH=%ROOT%\external\minhook"
set "OUT=%ROOT%\build"
set "OBJ=%OUT%\obj"

where cl.exe >nul 2>&1
if errorlevel 1 (
    if defined VCVARS64 (
        if exist "%VCVARS64%" (
            call "%VCVARS64%" >nul
            if errorlevel 1 exit /b 1
        ) else (
            echo ERROR: VCVARS64 path not found: %VCVARS64%
            exit /b 1
        )
    ) else (
        set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
        if not exist "!VSWHERE!" (
            echo ERROR: Neither cl.exe nor vswhere.exe found. Run from x64 Native Tools Command Prompt or set VCVARS64.
            exit /b 1
        )
        set "VSINSTALL="
        for /f "usebackq tokens=*" %%i in (`"!VSWHERE!" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINSTALL=%%i"
        if not defined VSINSTALL (
            echo ERROR: Visual Studio C++ x64 Build Tools not found.
            exit /b 1
        )
        call "!VSINSTALL!\VC\Auxiliary\Build\vcvars64.bat" >nul
        if errorlevel 1 exit /b 1
    )
)

if not exist "%OUT%" mkdir "%OUT%"
if not exist "%OBJ%" mkdir "%OBJ%"

echo === Compiling MinHook ===
cl /nologo /O2 /MT /W2 /I"%MH%\include" /I"%MH%\src" /Fo"%OBJ%\\" /c ^
    "%MH%\src\buffer.c" ^
    "%MH%\src\hook.c" ^
    "%MH%\src\trampoline.c" ^
    "%MH%\src\hde\hde64.c"
if errorlevel 1 exit /b 1

set CFLAGS=/nologo /std:c++20 /O2 /MT /EHsc /utf-8 /W3 /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS /I"%ROOT%\src" /I"%MH%\include"

echo === Compiling SkyrimFastStart ===
cl %CFLAGS% /Fo"%OBJ%\\" /c ^
    "%ROOT%\src\fingerprint.cpp" ^
    "%ROOT%\src\mod_cache.cpp" ^
    "%ROOT%\src\dir_cache.cpp" ^
    "%ROOT%\src\shader_cache.cpp" ^
    "%ROOT%\src\main.cpp"
if errorlevel 1 exit /b 1

echo === Linking SkyrimFastStart.dll ===
link /nologo /DLL /OUT:"%OUT%\SkyrimFastStart.dll" ^
    "%OBJ%\buffer.obj" "%OBJ%\hook.obj" "%OBJ%\trampoline.obj" "%OBJ%\hde64.obj" ^
    "%OBJ%\fingerprint.obj" "%OBJ%\mod_cache.obj" "%OBJ%\dir_cache.obj" "%OBJ%\shader_cache.obj" "%OBJ%\main.obj" ^
    kernel32.lib user32.lib shell32.lib ole32.lib
if errorlevel 1 exit /b 1

echo === Checking DLL Exports ===
dumpbin /exports "%OUT%\SkyrimFastStart.dll" | findstr /I "Initialize SKSEPlugin"

echo === Building Unit Test ===
cl %CFLAGS% /Fo"%OBJ%\\" /c "%ROOT%\test\test_hooks.cpp"
if errorlevel 1 exit /b 1

link /nologo /OUT:"%OUT%\test_hooks.exe" ^
    "%OBJ%\buffer.obj" "%OBJ%\hook.obj" "%OBJ%\trampoline.obj" "%OBJ%\hde64.obj" ^
    "%OBJ%\fingerprint.obj" "%OBJ%\mod_cache.obj" "%OBJ%\dir_cache.obj" "%OBJ%\shader_cache.obj" "%OBJ%\test_hooks.obj" ^
    kernel32.lib user32.lib shell32.lib ole32.lib d3dcompiler.lib
if errorlevel 1 exit /b 1

echo === BUILD SUCCEEDED ===
exit /b 0
