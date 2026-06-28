@echo off
setlocal EnableDelayedExpansion

set "SLN=%~dp0windbgInprocMcp.sln"
set "VCVARS="
set "MSBUILD="

REM Prefer vswhere (VS 2017+ installer) — works with Community, Professional, Enterprise, Build Tools
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" (
    for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2^>nul`) do (
        set "VSINSTALL=%%i"
    )
    if defined VSINSTALL (
        if exist "!VSINSTALL!\VC\Auxiliary\Build\vcvars64.bat" (
            set "VCVARS=!VSINSTALL!\VC\Auxiliary\Build\vcvars64.bat"
        )
        if exist "!VSINSTALL!\MSBuild\Current\Bin\MSBuild.exe" (
            set "MSBUILD=!VSINSTALL!\MSBuild\Current\Bin\MSBuild.exe"
        ) else if exist "!VSINSTALL!\MSBuild\15.0\Bin\MSBuild.exe" (
            set "MSBUILD=!VSINSTALL!\MSBuild\15.0\Bin\MSBuild.exe"
        )
    )
)

REM Fallback: common VS 2017 / 2019 / 2022 install layouts (x86 program files tree)
if not defined VCVARS (
    for %%E in (2022 2019 2017) do (
        for %%D in (Enterprise Professional Community BuildTools) do (
            if not defined VCVARS if exist "C:\Program Files (x86)\Microsoft Visual Studio\%%E\%%D\VC\Auxiliary\Build\vcvars64.bat" (
                set "VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\%%E\%%D\VC\Auxiliary\Build\vcvars64.bat"
                if exist "C:\Program Files (x86)\Microsoft Visual Studio\%%E\%%D\MSBuild\Current\Bin\MSBuild.exe" (
                    set "MSBUILD=C:\Program Files (x86)\Microsoft Visual Studio\%%E\%%D\MSBuild\Current\Bin\MSBuild.exe"
                ) else if exist "C:\Program Files (x86)\Microsoft Visual Studio\%%E\%%D\MSBuild\15.0\Bin\MSBuild.exe" (
                    set "MSBUILD=C:\Program Files (x86)\Microsoft Visual Studio\%%E\%%D\MSBuild\15.0\Bin\MSBuild.exe"
                )
            )
        )
    )
)

if not defined VCVARS (
    echo ERROR: Could not find vcvars64.bat.
    echo Install Visual Studio 2017 or later with the "Desktop development with C++" workload.
    exit /b 1
)

echo Using: %VCVARS%
call "%VCVARS%"
if errorlevel 1 exit /b 1

if defined MSBUILD (
    "%MSBUILD%" "%SLN%" /p:Configuration=Release /p:Platform=x64 /m /v:minimal %*
) else (
    msbuild "%SLN%" /p:Configuration=Release /p:Platform=x64 /m /v:minimal %*
)
if errorlevel 1 exit /b 1

echo.
echo Build OK: %~dp0build\x64\Release\windbgInprocMcp.dll
