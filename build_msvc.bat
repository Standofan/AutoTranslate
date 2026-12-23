@echo off
setlocal

rem Если cl.exe уже в PATH (Developer Command Prompt), используем его.
where cl >nul 2>nul
if not errorlevel 1 goto :build

rem Иначе ищем Visual Studio через vswhere и вызываем vcvars64.bat.
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo [AutoTranslate] cl.exe not found. Run this script from an x64 Native Tools Command Prompt for VS.
    exit /b 1
)

set "VSINSTALL="
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINSTALL=%%i"
if not defined VSINSTALL (
    echo [AutoTranslate] MSVC build tools not found.
    exit /b 1
)

call "%VSINSTALL%\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 exit /b 1

:build
rem /MT — статическая линковка CRT: exe не зависит от vcruntime140.dll / msvcp140.dll.
rem /GL + /LTCG — оптимизация на этапе компоновки.
rem /SUBSYSTEM:WINDOWS — опция компоновщика, передаётся после /link.
cl /O2 /MT /GL /std:c++17 /DUNICODE /D_UNICODE main.cpp winhttp.lib user32.lib shell32.lib /link /LTCG /SUBSYSTEM:WINDOWS /OPT:REF /OPT:ICF
if errorlevel 1 exit /b 1
echo Built: main.exe (static CRT, standalone)
endlocal
