@echo off
setlocal
set "root=HKLM\SOFTWARE"
set "target=%SystemDrive%"
set "offline=0"
set "result=1"
reg.exe query HKLM\SYSTEM\CurrentControlSet\Control\MiniNT >nul 2>&1
if not errorlevel 1 (
    set "offline=1"
    set "target=%~1"
)
if "%offline%"=="0" (
    if not "%~1"=="" goto usage
    if /i not "%PROCESSOR_ARCHITECTURE%"=="ARM64" goto usage
    "%SystemRoot%\System32\fltmc.exe" >nul 2>&1
    if errorlevel 1 (
        echo Open this tool as Administrator.
        exit /b 1
    )
) else (
    if not "%target:~1,1%"==":" goto usage
    if not "%target:~2%"=="" goto usage
    if /i "%target%"=="%SystemDrive%" goto usage
    if not exist "%target%\Windows\System32\config\SOFTWARE" goto usage
)
echo Configure a 30-second initial logon wait on %target%.
echo A backup of the original settings will be saved in Windows\Temp.
set "answer="
set /p "answer=Apply this login recovery setting? [Y/N] "
if /i not "%answer%"=="Y" exit /b 1
if "%offline%"=="1" (
    reg.exe query HKLM\WindowsiOSOffline >nul 2>&1
    if not errorlevel 1 (
        echo The recovery registry hive name is already in use.
        exit /b 1
    )
    reg.exe load HKLM\WindowsiOSOffline "%target%\Windows\System32\config\SOFTWARE"
    if errorlevel 1 exit /b 1
    set "root=HKLM\WindowsiOSOffline"
)

reg.exe query "%root%\Microsoft\Windows NT\CurrentVersion" /v CurrentBuildNumber >nul 2>&1
if errorlevel 1 goto finished
set "explorer=Microsoft\Windows\CurrentVersion\Explorer"
set "policy=Microsoft\Windows\CurrentVersion\Policies\System"
reg.exe query "%root%\%explorer%" >nul 2>&1
if errorlevel 1 goto finished
reg.exe query "%root%\%policy%" >nul 2>&1
if errorlevel 1 goto finished
set "backup=%target%\Windows\Temp\WindowsiOS-Login-%RANDOM%-%RANDOM%"
if exist "%backup%" goto finished
mkdir "%backup%"
if errorlevel 1 goto finished
set "undo=%backup%\Undo-Login-Timeouts.cmd"
> "%undo%" echo @echo off
>> "%undo%" echo setlocal
>> "%undo%" echo set "restoreRoot=HKLM\SOFTWARE"
>> "%undo%" echo if not "%%~1"=="" set "restoreRoot=%%~1"
call :save "%explorer%" AppReadinessPreShellTimeoutMs
if errorlevel 1 goto finished
call :save "%policy%" FirstLogonTimeout
if errorlevel 1 goto finished
call :save "%policy%" DelayedDesktopSwitchTimeout
if errorlevel 1 goto finished

call :limit "%explorer%" AppReadinessPreShellTimeoutMs 30000
if errorlevel 1 goto rollback
call :limit "%policy%" FirstLogonTimeout 30
if errorlevel 1 goto rollback
call :limit "%policy%" DelayedDesktopSwitchTimeout 30
if errorlevel 1 goto rollback
echo Login settings applied. Original settings: "%undo%"
echo Restart Windows to use them.
set "result=0"
goto finished

:rollback
echo Registry update failed. Restoring the previous values.
call "%undo%" "%root%"
goto finished

:read
set "oldType="
set "oldData="
for /f "tokens=1,2,3" %%A in ('reg.exe query "%root%\%~1" /v "%~2" 2^>nul') do (
    if /i "%%A"=="%~2" (
        set "oldType=%%B"
        set "oldData=%%C"
    )
)
if defined oldType if /i not "%oldType%"=="REG_DWORD" exit /b 1
exit /b 0

:save
call :read "%~1" "%~2"
if errorlevel 1 exit /b 1
if defined oldType (
    >> "%undo%" echo reg.exe add "%%restoreRoot%%\%~1" /v "%~2" /t REG_DWORD /d %oldData% /f
) else (
    >> "%undo%" echo reg.exe delete "%%restoreRoot%%\%~1" /v "%~2" /f ^>nul 2^>^&1
)
exit /b %errorlevel%

:limit
call :read "%~1" "%~2"
if errorlevel 1 exit /b 1
if not defined oldData goto setLimit
set /a oldNumber=%oldData% >nul 2>&1
if errorlevel 1 exit /b 1
if %oldNumber% GEQ 0 if %oldNumber% LEQ %~3 exit /b 0
:setLimit
reg.exe add "%root%\%~1" /v "%~2" /t REG_DWORD /d %~3 /f
exit /b %errorlevel%

:finished
if "%offline%"=="1" (
    reg.exe unload HKLM\WindowsiOSOffline
    if errorlevel 1 set "result=1"
)
if not "%result%"=="0" echo Login repair did not complete.
pause
exit /b %result%

:usage
echo In a running Windows ARM64 guest, run this file as Administrator.
echo From Windows Recovery Environment, run Fix-Login.cmd D:
echo Replace D: with the Windows installation drive, found with diskpart list volume.
exit /b 1
