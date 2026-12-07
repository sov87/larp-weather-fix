@echo off
setlocal
cd /d "%~dp0"

if not exist "include\reshade\reshade.hpp" (
    echo Missing ReShade SDK headers. Run: python fetch_deps.py
    exit /b 1
)
if not exist "include\imgui\imgui.h" (
    echo Missing Dear ImGui headers. Run: python fetch_deps.py
    exit /b 1
)
if not exist "third_party\minhook\include\MinHook.h" (
    echo Missing MinHook v1.3.3 sources. Run: python fetch_deps.py
    exit /b 1
)

where cl.exe >nul 2>&1
if errorlevel 1 (
    if exist "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" (
        call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
    ) else if exist "C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" (
        call "C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
    ) else if exist "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat" (
        call "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat" >nul
    ) else (
        echo Could not find Visual Studio 2022 vcvars64.bat. Run from an x64 Native Tools Command Prompt.
        exit /b 1
    )
)

set MH=third_party\minhook
cl.exe /nologo /c /O2 /MT /W3 /I"%MH%\include" ^
    "%MH%\src\buffer.c" ^
    "%MH%\src\hook.c" ^
    "%MH%\src\trampoline.c" ^
    "%MH%\src\hde\hde64.c"
if errorlevel 1 exit /b 1

cl.exe /nologo /LD /O2 /EHa /std:c++20 /W4 /MT ^
    /I"include\imgui" ^
    /I"include\reshade" ^
    /I"%MH%\include" ^
    weather_fix_addon.cpp ^
    buffer.obj hook.obj trampoline.obj hde64.obj ^
    /Fe:larp-weather-fix.addon64 ^
    /link psapi.lib user32.lib
set RC=%errorlevel%

del /q buffer.obj hook.obj trampoline.obj hde64.obj weather_fix_addon.obj larp-weather-fix.exp larp-weather-fix.lib 2>nul
exit /b %RC%
