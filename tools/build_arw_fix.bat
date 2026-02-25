@echo off
REM Build arw_fix.exe with MSVC (standalone, no LibRaw)
set "VCVARS="
if exist "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
if exist "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat"
if exist "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat"
if exist "C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if "%VCVARS%"=="" (
  echo vcvars64.bat not found. Run this from "x64 Native Tools Command Prompt for VS".
  echo Or install Visual Studio 2022 with C++ workload.
  goto :try_direct
)

call "%VCVARS%" >nul 2>&1
:try_direct

cd /d "%~dp0.."
if not exist bin mkdir bin

cl.exe /nologo /EHsc /O2 /W0 /Fe"bin\arw_fix.exe" tools\arw_fix.cpp
if %ERRORLEVEL% neq 0 (
  echo Build failed.
  exit /b 1
)
echo Built: bin\arw_fix.exe
exit /b 0
