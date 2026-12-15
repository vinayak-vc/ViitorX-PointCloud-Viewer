@echo off
setlocal enabledelayedexpansion
rem Dynamic build (fast iteration). Always builds into "build\" at the project
rem root, regardless of the directory this script is invoked from.
rem
rem vcpkg location, in order: VCPKG_ROOT (if already set), Z:\, C:\vcpkg.
cd /d "%~dp0"

rem ---- vcpkg -----------------------------------------------------------------
if not defined VCPKG_ROOT (
    if exist "Z:\scripts\buildsystems\vcpkg.cmake" (
        set "VCPKG_ROOT=Z:\"
    ) else if exist "C:\vcpkg\scripts\buildsystems\vcpkg.cmake" (
        set "VCPKG_ROOT=C:\vcpkg"
    ) else (
        echo [build.bat] ERROR: VCPKG_ROOT is not set and neither Z:\ nor C:\vcpkg holds vcpkg.
        echo Set VCPKG_ROOT to your vcpkg checkout, e.g.:
        echo   set VCPKG_ROOT=C:\path\to\vcpkg
        exit /b 1
    )
)
if not exist "%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake" (
    echo [build.bat] ERROR: %VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake not found.
    exit /b 1
)
echo [build.bat] Using vcpkg at %VCPKG_ROOT%

rem ---- CMake -----------------------------------------------------------------
set "PF_CMAKE=cmake"
where cmake >nul 2>nul
if errorlevel 1 (
    set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
    if exist "!VSWHERE!" (
        for /f "usebackq delims=" %%I in (`call "!VSWHERE!" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
            set "PF_CMAKE=%%I\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
        )
    )
    if not exist "!PF_CMAKE!" (
        echo [build.bat] ERROR: cmake is not on PATH and Visual Studio's bundled CMake was not found.
        exit /b 1
    )
)

rem ---- vcpkg manifest ----------------------------------------------------------
rem Newer vcpkg made libjpeg-turbo's TurboJPEG API an opt-in "turbojpeg" feature,
rem which CMakeLists.txt needs. Older vcpkg (e.g. the team's Z:\ checkout) has no
rem such feature and rejects it, so vcpkg.json stays as is; when the port has the
rem feature, build from a generated copy of the manifest that requests it.
set "PF_MANIFEST_ARG="
powershell -NoProfile -ExecutionPolicy Bypass -Command "try { $p = Get-Content -Raw -LiteralPath '%VCPKG_ROOT%\ports\libjpeg-turbo\vcpkg.json' | ConvertFrom-Json; if ($p.features.turbojpeg) { exit 0 } } catch { }; exit 1" >nul 2>nul
if not errorlevel 1 (
    set "PF_MANIFEST_DIR=%~dp0build\vcpkg-manifest"
    powershell -NoProfile -ExecutionPolicy Bypass -Command "$ErrorActionPreference='Stop'; $m = Get-Content -Raw -LiteralPath '%~dp0vcpkg.json' | ConvertFrom-Json; $m.dependencies = @($m.dependencies | ForEach-Object { if ($_ -eq 'libjpeg-turbo') { [pscustomobject]@{ name = 'libjpeg-turbo'; features = @('turbojpeg') } } else { $_ } }); New-Item -ItemType Directory -Force -Path '!PF_MANIFEST_DIR!' | Out-Null; [IO.File]::WriteAllText('!PF_MANIFEST_DIR!\vcpkg.json', ($m | ConvertTo-Json -Depth 10))"
    if errorlevel 1 (
        echo [build.bat] ERROR: could not write the vcpkg manifest with libjpeg-turbo[turbojpeg].
        exit /b 1
    )
    set "PF_MANIFEST_ARG=-DVCPKG_MANIFEST_DIR=!PF_MANIFEST_DIR!"
    echo [build.bat] vcpkg's libjpeg-turbo has an opt-in turbojpeg feature - using build\vcpkg-manifest\vcpkg.json
)

echo [build.bat] Configuring build\ ...
"%PF_CMAKE%" -B build -S . -DCMAKE_TOOLCHAIN_FILE="%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake" %PF_MANIFEST_ARG%
if errorlevel 1 (
    echo [build.bat] CMake configure failed.
    exit /b 1
)

echo [build.bat] Building Release ...
"%PF_CMAKE%" --build build --config Release
if errorlevel 1 (
    echo [build.bat] Build failed.
    exit /b 1
)

echo [build.bat] Done. Binaries in build\Release\
echo   build\Release\pfconvert.exe
for %%F in ("build\Release\ViitorXPCViewer*.exe") do echo   build\Release\%%~nxF
endlocal
