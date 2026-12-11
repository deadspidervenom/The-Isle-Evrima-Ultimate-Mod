@echo off
setlocal EnableDelayedExpansion

:: ============================================================
::  UpdateOffsets.bat  -  Auto-update offsets.ini from UE4SS
::  Place this file next to offsets.ini inside TheIsleETUM\
:: ============================================================

set "SCRIPT_DIR=%~dp0"
set "OFFSETS=%SCRIPT_DIR%offsets.ini"
set "LOG=%SCRIPT_DIR%..\ue4ss\UE4SS.log"
set "DUMP=%SCRIPT_DIR%..\ue4ss\UE4SS_ObjectDump.txt"

:: Fallback names (case variations)
if not exist "%LOG%" set "LOG=%SCRIPT_DIR%..\ue4ss\ue4ss.log"
if not exist "%DUMP%" set "DUMP=%SCRIPT_DIR%..\ue4ss\UE4SS_ObjectDump.txt"
if not exist "%DUMP%" set "DUMP=%SCRIPT_DIR%..\ue4ss\ue4ss_objectdump.txt"
if not exist "%DUMP%" set "DUMP=%SCRIPT_DIR%..\ue4ss\ObjectDump.txt"

echo.
echo ============================================================
echo   IsleETUM Offset Updater
echo ============================================================
echo.

if not exist "%OFFSETS%" (
    echo [ERROR] offsets.ini not found next to this bat:
    echo         %OFFSETS%
    pause
    exit /b 1
)
if not exist "%LOG%" (
    echo [ERROR] UE4SS.log not found. Expected:
    echo         %SCRIPT_DIR%..\ue4ss\UE4SS.log
    pause
    exit /b 1
)
if not exist "%DUMP%" (
    echo [ERROR] ObjectDump not found. Expected:
    echo         %SCRIPT_DIR%..\ue4ss\UE4SS_ObjectDump.txt
    pause
    exit /b 1
)

echo [OK] offsets.ini : %OFFSETS%
echo [OK] UE4SS.log   : %LOG%
echo [OK] ObjectDump  : %DUMP%
echo.

:: Backup
for /f "tokens=1-3 delims=/ " %%a in ("%date%") do set "DT=%%c%%a%%b"
for /f "tokens=1-3 delims=:. " %%a in ("%time%") do set "TM=%%a%%b%%c"
set "TM=%TM: =0%"
set "BACKUP=%SCRIPT_DIR%offsets.ini.bak_%DT%_%TM%"
copy /Y "%OFFSETS%" "%BACKUP%" >nul
if errorlevel 1 (
    echo [ERROR] Failed to create backup
    pause
    exit /b 1
)
echo [OK] Backup created: %BACKUP%
echo.

:: Run the PowerShell updater
powershell -NoProfile -ExecutionPolicy Bypass -File "%SCRIPT_DIR%UpdateOffsets.ps1" -OffsetsPath "%OFFSETS%" -LogPath "%LOG%" -DumpPath "%DUMP%"
set "PSERR=%ERRORLEVEL%"

echo.
if %PSERR% neq 0 (
    echo [ERROR] PowerShell updater failed with code %PSERR%
    echo         Your original file is still safe in the backup.
) else (
    echo [DONE] offsets.ini has been updated.
)
echo.
pause
endlocal
