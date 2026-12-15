@echo off
setlocal enabledelayedexpansion
rem Single-file static release build. Statically links every dependency
rem (static CRT + static GLEW/SDL2/LASzip/E57Format/zstd) and embeds shaders +
rem icon, so the result is one self-contained exe with zero third-party DLLs.
rem See docs/decisions.md ("Single-File Static Release") for why the overlay
rem triplet in triplets\x64-windows-static.cmake exists (vcpkg/CMake-generator
rem MSVC toolset mismatch otherwise causes LNK2019 on __std_* STL symbols).
rem Builds into "build-static\" at the project root, regardless of the
rem directory this script is invoked from.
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
        echo [build-static.bat] ERROR: VCPKG_ROOT is not set and neither Z:\ nor C:\vcpkg holds vcpkg.
        echo Set VCPKG_ROOT to your vcpkg checkout, e.g.:
        echo   set VCPKG_ROOT=C:\path\to\vcpkg
        exit /b 1
    )
)
if not exist "%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake" (
    echo [build-static.bat] ERROR: %VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake not found.
    exit /b 1
)
echo [build-static.bat] Using vcpkg at %VCPKG_ROOT%

rem ---- MSVC toolset pin --------------------------------------------------------
rem The overlay triplet compiles every static port with the MSVC version in
rem VCPKG_PLATFORM_TOOLSET_VERSION. The exe must be compiled AND linked with the
rem same version, or the newer STL objects in the ports do not resolve. A VS
rem generator "-T version=" is not enough: when a VS install's v143 default is
rem pinned to an older toolset and the newer one has no version props file,
rem MSBuild silently falls back to the old one. So find the exact toolset folder
rem and force it with the MSBuild property VCToolsVersion.
set "PF_MSVC_PREFIX="
for /f "tokens=3 delims=() " %%V in ('findstr /B /C:"set(VCPKG_PLATFORM_TOOLSET_VERSION" "%~dp0triplets\x64-windows-static.cmake"') do set "PF_MSVC_PREFIX=%%V"
if not defined PF_MSVC_PREFIX (
    echo [build-static.bat] ERROR: VCPKG_PLATFORM_TOOLSET_VERSION not found in triplets\x64-windows-static.cmake.
    exit /b 1
)
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo [build-static.bat] ERROR: vswhere.exe not found - is Visual Studio 2022 installed?
    exit /b 1
)
set "PF_VS_INSTANCE="
set "PF_VCTOOLS="
for /f "usebackq delims=" %%I in (`call "%VSWHERE%" -all -products * -version [17.0^,18.0^) -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
    if not defined PF_VCTOOLS (
        for /d %%D in ("%%I\VC\Tools\MSVC\%PF_MSVC_PREFIX%.*") do (
            set "PF_VS_INSTANCE=%%I"
            set "PF_VCTOOLS=%%~nxD"
        )
    )
)
if not defined PF_VCTOOLS (
    echo [build-static.bat] ERROR: no Visual Studio 2022 instance has MSVC %PF_MSVC_PREFIX%.x installed.
    echo Install it with the Visual Studio Installer: Individual components, MSVC v143 - VS 2022 C++
    echo x64/x86 build tools v%PF_MSVC_PREFIX%. Or re-pin triplets\x64-windows-static.cmake - see docs\decisions.md.
    exit /b 1
)
echo [build-static.bat] MSVC %PF_VCTOOLS% from %PF_VS_INSTANCE%

rem ---- CMake -----------------------------------------------------------------
set "PF_CMAKE=cmake"
where cmake >nul 2>nul
if errorlevel 1 (
    set "PF_CMAKE=%PF_VS_INSTANCE%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
    if not exist "!PF_CMAKE!" (
        echo [build-static.bat] ERROR: cmake is not on PATH and Visual Studio's bundled CMake was not found.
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
    set "PF_MANIFEST_DIR=%~dp0build-static\vcpkg-manifest"
    powershell -NoProfile -ExecutionPolicy Bypass -Command "$ErrorActionPreference='Stop'; $m = Get-Content -Raw -LiteralPath '%~dp0vcpkg.json' | ConvertFrom-Json; $m.dependencies = @($m.dependencies | ForEach-Object { if ($_ -eq 'libjpeg-turbo') { [pscustomobject]@{ name = 'libjpeg-turbo'; features = @('turbojpeg') } } else { $_ } }); New-Item -ItemType Directory -Force -Path '!PF_MANIFEST_DIR!' | Out-Null; [IO.File]::WriteAllText('!PF_MANIFEST_DIR!\vcpkg.json', ($m | ConvertTo-Json -Depth 10))"
    if errorlevel 1 (
        echo [build-static.bat] ERROR: could not write the vcpkg manifest with libjpeg-turbo[turbojpeg].
        exit /b 1
    )
    set "PF_MANIFEST_ARG=-DVCPKG_MANIFEST_DIR=!PF_MANIFEST_DIR!"
    echo [build-static.bat] vcpkg's libjpeg-turbo has an opt-in turbojpeg feature - using build-static\vcpkg-manifest\vcpkg.json
)

rem ---- configure + build -------------------------------------------------------
echo [build-static.bat] Configuring build-static\ (this recompiles static deps the first time - slow) ...
"%PF_CMAKE%" -B build-static -S . -G "Visual Studio 17 2022" -A x64 ^
       -DCMAKE_GENERATOR_INSTANCE="%PF_VS_INSTANCE%" ^
       -DCMAKE_VS_GLOBALS=VCToolsVersion=%PF_VCTOOLS% ^
       -DCMAKE_TOOLCHAIN_FILE="%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake" ^
       -DVCPKG_TARGET_TRIPLET=x64-windows-static -DVCPKG_OVERLAY_TRIPLETS="%~dp0triplets" ^
       %PF_MANIFEST_ARG%
if errorlevel 1 (
    echo [build-static.bat] CMake configure failed.
    echo If build-static\ was configured earlier with another generator or Visual Studio
    echo instance, delete the build-static folder and run this script again.
    exit /b 1
)

echo [build-static.bat] Building Release ...
"%PF_CMAKE%" --build build-static --config Release -- /p:VCToolsVersion=%PF_VCTOOLS%
if errorlevel 1 (
    echo [build-static.bat] Build failed.
    echo If you see LNK2019 on __std_* symbols, the pinned MSVC toolset in
    echo triplets\x64-windows-static.cmake no longer matches the toolset the static
    echo ports were built with - see docs\decisions.md for how to re-pin it.
    exit /b 1
)

echo [build-static.bat] Done. Single-file exe:
for %%F in ("build-static\Release\ViitorXPCViewer*.exe") do echo   build-static\Release\%%~nxF
endlocal
