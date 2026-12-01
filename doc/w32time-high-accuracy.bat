@echo off
rem ==========================================================================================
rem  Windows Time service (w32time) in "high accuracy" mode - for a meaningful EDI margin in
rem  EDIScope (margin = PC clock - frame timestamp: a PC clock off by 0.5 s shifts it by 0.5 s).
rem
rem  Settings from Microsoft's "Configuring systems for high accuracy" (Windows 10 / Server 2016
rem  or later): poll every 64 s, phase correction every second, faster frequency correction,
rem  Secure Time Seeding off, service started automatically.
rem
rem  Run it as administrator (right-click, "Run as administrator").
rem  A backup of the current settings (.reg) is written next to this script: to go back, double-
rem  click it, then "net stop w32time" and "net start w32time".
rem ==========================================================================================
setlocal

rem NTP servers (",0x8" = NTP client mode); Microsoft recommends three or more
set "NTP_SERVERS=0.ch.pool.ntp.org,0x8 1.ch.pool.ntp.org,0x8 2.ch.pool.ntp.org,0x8"
rem server used for the final offset check
set "CHECK_SERVER=0.ch.pool.ntp.org"

set "W32TIME=HKLM\SYSTEM\CurrentControlSet\Services\W32Time"

net session >nul 2>&1
if errorlevel 1 (
    echo ERROR: this script must be run as administrator: right-click it, "Run as administrator".
    goto :end
)

for /f "usebackq delims=" %%d in (`powershell -NoProfile -Command "(Get-CimInstance Win32_ComputerSystem).PartOfDomain"`) do set "IN_DOMAIN=%%d"
if /i "%IN_DOMAIN%"=="True" (
    echo WARNING: this PC is in an Active Directory domain: a group policy may override these
    echo          settings. Check the settings really applied with: w32tm /query /configuration
    echo.
)

echo [1/6] Backup of the current settings
for /f "usebackq delims=" %%t in (`powershell -NoProfile -Command "Get-Date -Format yyyyMMdd-HHmmss"`) do set "STAMP=%%t"
set "BACKUP=%~dp0w32time-backup-%STAMP%.reg"
reg export "%W32TIME%" "%BACKUP%" /y >nul
if errorlevel 1 goto :nobackup
echo       "%BACKUP%"

echo [2/6] Service started automatically, and running
sc config w32time start= auto >nul
if errorlevel 1 goto :failed
sc query w32time | find "RUNNING" >nul
if errorlevel 1 (
    net start w32time >nul
    if errorlevel 1 goto :failed
)

echo [3/6] NTP servers: %NTP_SERVERS%
w32tm /config /manualpeerlist:"%NTP_SERVERS%" /syncfromflags:manual /update >nul
if errorlevel 1 goto :failed

echo [4/6] High accuracy settings
call :dword "%W32TIME%\Config" MinPollInterval 6 "poll every 64 s at least"
if errorlevel 1 goto :failed
call :dword "%W32TIME%\Config" MaxPollInterval 6 "poll every 64 s at most"
if errorlevel 1 goto :failed
call :dword "%W32TIME%\Config" UpdateInterval 100 "phase correction every second (10 ms units)"
if errorlevel 1 goto :failed
call :dword "%W32TIME%\Config" FrequencyCorrectRate 2 "faster frequency correction"
if errorlevel 1 goto :failed
call :dword "%W32TIME%\Config" UtilizeSslTimeData 0 "Secure Time Seeding off (applied after a reboot)"
if errorlevel 1 goto :failed
call :dword "%W32TIME%\TimeProviders\NtpClient" SpecialPollInterval 64 "64 s for the manual servers"
if errorlevel 1 goto :failed

echo [5/6] Restart of the service and resynchronisation
net stop w32time >nul 2>&1
net start w32time >nul
if errorlevel 1 goto :failed
w32tm /config /update >nul
timeout /t 5 /nobreak >nul
w32tm /resync /force >nul
if errorlevel 1 echo       (no resynchronisation yet: the service will do it within 64 s)

echo [6/6] State
echo.
w32tm /query /status
echo.
echo Offset of this PC against %CHECK_SERVER%:
w32tm /stripchart /computer:%CHECK_SERVER% /dataonly /samples:5
echo.
echo Done. The offset can take a few minutes to come down to a few milliseconds: check again with
echo     w32tm /stripchart /computer:%CHECK_SERVER% /dataonly /samples:10
echo Reboot the PC once to apply UtilizeSslTimeData (Secure Time Seeding off).
goto :end

:failed
echo.
echo ERROR: the step above failed. To go back to the previous settings: double-click
echo     "%BACKUP%"
echo then run "net stop w32time" and "net start w32time".
goto :end

:nobackup
echo ERROR: cannot write the backup "%BACKUP%" - nothing was changed.
goto :end

rem  :dword <key> <value name> <data> <comment> - sets a REG_DWORD and prints it
:dword
reg add "%~1" /v %~2 /t REG_DWORD /d %~3 /f >nul
if errorlevel 1 exit /b 1
echo       %~2 = %~3   %~4
exit /b 0

:end
echo.
pause
endlocal
