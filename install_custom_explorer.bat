@echo off
setlocal enabledelayedexpansion

rem ==========================================================================
rem  Custom explorer.exe installer for Wine / Winlator   (v2)
rem
rem  Run this INSIDE Wine's cmd.exe (Winlator: "Run command" / terminal).
rem
rem    install_custom_explorer.bat            install the custom explorer
rem    install_custom_explorer.bat restore    put the original files back
rem
rem  Put explorer_i386.exe and explorer_x86_64.exe in the SAME folder as this
rem  .bat file (they come from the GitHub Actions artifact "explorer-exe").
rem
rem  What it patches (every location that exists on this system):
rem    C:\windows\explorer.exe
rem    C:\windows\system32\explorer.exe
rem    C:\windows\syswow64\explorer.exe
rem    Z:\opt\wine\lib\...\i386-windows\explorer.exe      (found by searching)
rem    Z:\opt\wine\lib\...\x86_64-windows\explorer.exe    (found by searching)
rem
rem  Corrections to the paths you typed originally:
rem    c:\windows\sytem32                to c:\windows\system32   (typo)
rem    z:\opt\wine\lib\x86_x64-windows   to ...\x86_64-windows    (typo)
rem    Winlator's Wine normally keeps its builtin files in
rem      Z:\opt\wine\lib\wine\i386-windows   and   ...\wine\x86_64-windows
rem    (note the extra "wine" folder), so instead of guessing, this script
rem    searches Z:\opt\wine\lib, lib64 and a few other Wine library roots and
rem    patches whatever it really finds, 32-bit and 64-bit separately.
rem
rem  Added because they are needed for explorer.exe to load properly:
rem    * C:\windows\explorer.exe itself (the canonical top-level copy).
rem    * Prefix detection: in a 64-bit prefix system32 is 64-bit and syswow64
rem      is 32-bit; in a plain 32-bit prefix (no syswow64) system32 and
rem      C:\windows get the 32-bit build instead.
rem
rem  Safety:
rem    * Each original is backed up ONCE as explorer.exe.orig.
rem    * The new file is first copied next to the target as explorer.exe.new and
rem      then renamed over it, so the running explorer is never half-written.
rem    * The script does NOT kill explorer (that would close this very window).
rem      Restart the Winlator container afterwards to load the new explorer.
rem ==========================================================================

set "MODE=install"
if /i "%~1"=="restore" set "MODE=restore"

set "SRC_DIR=%~dp0"
set "SRC_32=%SRC_DIR%explorer_i386.exe"
set "SRC_64=%SRC_DIR%explorer_x86_64.exe"

set "WINDIR_=%SystemRoot%"
if not defined WINDIR_ set "WINDIR_=C:\windows"

set /a N_OK=0
set /a N_FAIL=0
set /a N_SKIP=0

echo.
echo === explorer.exe %MODE% ===

if /i "%MODE%"=="restore" goto :start_work

if not exist "%SRC_32%" goto :missing_32
if not exist "%SRC_64%" goto :missing_64
goto :start_work

:missing_32
echo [ERROR] Missing explorer_i386.exe next to this .bat file.
echo         Expected: %SRC_32%
goto :fail
:missing_64
echo [ERROR] Missing explorer_x86_64.exe next to this .bat file.
echo         Expected: %SRC_64%
goto :fail

:start_work
rem ---- which build belongs in system32 / C:\windows? ----
if exist "%WINDIR_%\syswow64\" (set "SYS_ARCH=64") else (set "SYS_ARCH=32")
echo Prefix type: %SYS_ARCH%-bit system32.

echo.
echo --- Windows folders ---
call :do "%WINDIR_%\explorer.exe"            %SYS_ARCH%
call :do "%WINDIR_%\system32\explorer.exe"   %SYS_ARCH%
if "%SYS_ARCH%"=="64" call :do "%WINDIR_%\syswow64\explorer.exe" 32

echo.
echo --- removing the old Files app (only if an older setup installed it) ---
call :fm "%WINDIR_%\winshellfm.exe"            %SYS_ARCH%
call :fm "%WINDIR_%\system32\winshellfm.exe"   %SYS_ARCH%
if "%SYS_ARCH%"=="64" call :fm "%WINDIR_%\syswow64\winshellfm.exe" 32

echo.
echo --- Wine library folders (builtin copies) ---
set /a N_FOUND=0
for %%R in ("Z:\opt\wine\lib" "Z:\opt\wine\lib64" "Z:\usr\lib\wine" "Z:\usr\lib64\wine" "Z:\usr\lib32\wine") do call :scan "%%~R"
if !N_FOUND! EQU 0 echo [WARN] No explorer.exe found under Z:\opt\wine\lib or the other Wine library roots.
if !N_FOUND! EQU 0 echo        If your Wine lives somewhere else, add its lib folder to the for-list above.

echo.
echo ==========================================================
echo  Done.  OK: !N_OK!   skipped: !N_SKIP!   failed: !N_FAIL!
echo ==========================================================
if !N_FAIL! GTR 0 echo Some files could not be written. Close Winlator's running desktop and try again.
if /i "%MODE%"=="install" echo Restart the Winlator container now so the new explorer.exe is loaded.
if /i "%MODE%"=="install" echo To undo everything later, run:  %~nx0 restore
goto :eof

:fail
echo.
echo Nothing was changed. Fix the error above and run this again.
goto :eof


rem ---- scan one Wine library root recursively for explorer.exe ----
:scan
if not exist "%~1\" goto :eof
echo Searching %~1
for /f "delims=" %%F in ('dir /b /s "%~1\explorer.exe" 2^>nul') do call :classify "%%F"
goto :eof

:classify
set "P=%~1"
echo !P!| findstr /i /c:"x86_64-windows" >nul
if not errorlevel 1 goto :classify_64
echo !P!| findstr /i /c:"i386-windows" >nul
if not errorlevel 1 goto :classify_32
echo [SKIP] other architecture, no matching build supplied: !P!
set /a N_SKIP+=1
goto :eof
:classify_64
set /a N_FOUND+=1
call :do "!P!" 64
goto :eof
:classify_32
set /a N_FOUND+=1
call :do "!P!" 32
goto :eof


rem ---- :fm "<winshellfm.exe>" -- the Files app was removed: delete a copy an older install left behind ----
:fm
set "T=%~1"
if not exist "%T%" goto :eof
del /f /q "%T%" >nul 2>&1
if not exist "%T%" echo [OK]   removed the old Files app %T%
goto :eof


rem ---- :do "<target>" <32|64>  -- install or restore one target ----
:do
set "T=%~1"
set "A=%~2"
if "%A%"=="64" (set "S=%SRC_64%") else (set "S=%SRC_32%")

if not exist "%~dp1" goto :do_nodir
if /i "%MODE%"=="restore" goto :do_restore

rem back up the original once
if exist "%T%" if not exist "%T%.orig" copy /y "%T%" "%T%.orig" >nul 2>&1

rem stage next to the target, then rename over it
copy /y "%S%" "%T%.new" >nul 2>&1
if errorlevel 1 goto :do_fail
move /y "%T%.new" "%T%" >nul 2>&1
if not errorlevel 1 goto :do_ok
rem rename refused: fall back to a direct overwrite
copy /y "%S%" "%T%" >nul 2>&1
if errorlevel 1 goto :do_fail
if exist "%T%.new" del /f /q "%T%.new" >nul 2>&1
goto :do_ok

:do_restore
if not exist "%T%.orig" goto :do_noorig
copy /y "%T%.orig" "%T%.new" >nul 2>&1
if errorlevel 1 goto :do_fail
move /y "%T%.new" "%T%" >nul 2>&1
if not errorlevel 1 goto :do_ok
copy /y "%T%.orig" "%T%" >nul 2>&1
if errorlevel 1 goto :do_fail
if exist "%T%.new" del /f /q "%T%.new" >nul 2>&1
goto :do_ok

:do_ok
set "SZ="
for %%Z in ("%T%") do set "SZ=%%~zZ"
echo [OK]   %T%  [!SZ! bytes]
set /a N_OK+=1
goto :eof

:do_fail
echo [FAIL] could not write %T%
if exist "%T%.new" del /f /q "%T%.new" >nul 2>&1
set /a N_FAIL+=1
goto :eof

:do_nodir
echo [SKIP] folder does not exist: %~dp1
set /a N_SKIP+=1
goto :eof

:do_noorig
echo [SKIP] no backup to restore for %T%
set /a N_SKIP+=1
goto :eof
