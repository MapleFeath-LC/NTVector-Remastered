@echo off
setlocal enabledelayedexpansion

REM Release|x64 builds with PlatformToolset v145 (MSVC 14.52+) for ISO C++23.
REM v145 ships only with Visual Studio 18 / 2026, so a VS2022 MSBuild cannot
REM resolve it (MSB8020). Prefer VS18; fall back to VS2022 only so that the
REM error message names the missing toolset instead of silently downgrading.

set "MSBUILD="
if exist "C:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\MSBuild.exe" set "MSBUILD=C:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\MSBuild.exe"
if not defined MSBUILD if exist "C:\Program Files\Microsoft Visual Studio\18\Enterprise\MSBuild\Current\Bin\MSBuild.exe" set "MSBUILD=C:\Program Files\Microsoft Visual Studio\18\Enterprise\MSBuild\Current\Bin\MSBuild.exe"
if not defined MSBUILD if exist "C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe" set "MSBUILD=C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe"
if defined MSBUILD goto :run

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto :no_msbuild

for /f "usebackq delims=" %%I in (`"%VSWHERE%" -latest -requires Microsoft.Component.MSBuild -find MSBuild\**\Bin\MSBuild.exe`) do (
    if not defined MSBUILD set "MSBUILD=%%I"
)
if not defined MSBUILD goto :no_msbuild

:run
"%MSBUILD%" "%~dp0application.sln" /p:Configuration=Release /p:Platform=x64 /t:Build /m /verbosity:minimal
exit /b %ERRORLEVEL%

:no_msbuild
echo ERROR: MSBuild.exe not found.
echo Install Visual Studio 2026 (with the C++ workload) or Visual Studio 2022 Community.
exit /b 1
