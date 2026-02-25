@echo off
setlocal EnableExtensions EnableDelayedExpansion

set "SCRIPT_DIR=%~dp0"
set "ARW_FIX_EXE=%SCRIPT_DIR%arw_fix.exe"
set "TARGET=%~1"
set "TARGET_ATTR="

if "%~1"=="" goto :usage

if not exist "%ARW_FIX_EXE%" (
  echo [ERROR] arw_fix.exe not found: "%ARW_FIX_EXE%"
  exit /b 1
)

if not exist "%TARGET%" (
  echo [ERROR] Target not found: "%TARGET%"
  exit /b 1
)

set /a TOTAL=0
set /a OK=0
set /a FAIL=0
set /a SKIP=0

for %%I in ("%TARGET%") do set "TARGET_ATTR=%%~aI"
if /I "!TARGET_ATTR:~0,1!"=="d" (
  echo [INFO] Recursive auto-restore under directory: "%TARGET%"
  for /r "%TARGET%" %%F in (*.ARW) do call :process_one "%%~fF"
) else (
  call :process_one "%~f1"
)

echo.
echo [SUMMARY] total=!TOTAL! ok=!OK! fail=!FAIL! skip=!SKIP!
set "RET=0"
if not "!FAIL!"=="0" set "RET=2"
call :footer
exit /b !RET!

:process_one
set "FILE=%~1"
set "NAME=%~nx1"
set "BASENAME=%~n1"

if /I "%~x1"==".ARW" if /I "!BASENAME:~0,16!"=="arw_fix_template" (
  echo [SKIP] template-like "%FILE%"
  set /a SKIP+=1
  goto :eof
)

echo %NAME% | findstr /R /I "_restored\.ARW$" >nul
if not errorlevel 1 (
  echo [SKIP] already restored "%FILE%"
  set /a SKIP+=1
  goto :eof
)

set /a TOTAL+=1
echo [RUN ] "%FILE%"
"%ARW_FIX_EXE%" --restore "%FILE%"
if errorlevel 1 (
  echo [FAIL] "%FILE%"
  set /a FAIL+=1
) else (
  set /a OK+=1
)
goto :eof

:usage
echo Usage: %~nx0 ^<file.ARW ^| directory^>
echo.
echo Auto mode: arw_fix.exe reads camera Model from each bad file and picks a
echo matching template file (for example arw_fix_template_a12.ARW or
echo arw_fix_template_a7m5.ARW) from current dir or exe dir.
exit /b 1

:footer
@echo 处理完成
@echo 该工具基于开源库LibRaw开发，用于修复被exiftool损坏的ARW文件
@echo 工具源码地址: https://github.com/OscarKing888/LibRaw.git
@echo tools\arw_fix.cpp 文件中包含了修复逻辑
@echo 目前已经支持A7M5和A1M2的ARW文件修复
@echo ARW格式修复工具作者： 徙步追鸟(osk.ch)
pause >nul
goto :eof
