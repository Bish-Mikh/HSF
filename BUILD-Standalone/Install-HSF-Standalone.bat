@echo off
setlocal EnableExtensions EnableDelayedExpansion
title STANDALONE 0.10
chcp 65001 >nul
set "ESC="
for /f "usebackq delims=" %%E in (`powershell.exe -NoLogo -NoProfile -NonInteractive -Command "[Console]::WriteLine([char]27)" 2^>nul`) do if not defined ESC set "ESC=%%E"
set "GREEN=%ESC%[92m"
set "WHITE=%ESC%[97m"
set "GRAY=%ESC%[90m"
set "RED=%ESC%[91m"
set "RESET=%ESC%[0m"
if not defined ESC (
    set "GREEN="
    set "WHITE="
    set "GRAY="
    set "RED="
    set "RESET="
)

set "RELEASE_VERSION=HSF-0.10-Standalone-BundledSub2-r1"
set "SCRIPT_DIR=%~dp0"
set "BIN_DIR=%SCRIPT_DIR%Standalone\Binaries"
set "MANIFEST_NAME=hsf_standalone_install.ini"

if not exist "%BIN_DIR%\version.dll" goto :missing_bins
if not exist "%BIN_DIR%\xinput1_4.dll" goto :missing_bins
if not exist "%BIN_DIR%\xinput1_3.dll" goto :missing_bins

call :detect_gpus

:main_menu
cls
call :print_header
if %GPU_COUNT% EQU 0 (
    echo  %GRAY%GPU not detected%RESET%
) else (
    if defined NVIDIA_NAME (
        echo  %GREEN%!NVIDIA_NAME!%RESET%
    ) else (
        for /l %%I in (1,1,%GPU_COUNT%) do echo  %GRAY%!GPU_%%I!%RESET%
    )
)
if "%HAS_NVIDIA%"=="1" (
    echo  %GRAY%Native DLSS Fractional Frame Generation%RESET%
) else (
    echo  %RED%NVIDIA RTX required%RESET%
)
echo.
echo  %WHITE%Select installation option%RESET%
echo.
echo  %GREEN%[1]%RESET% %WHITE%Install%RESET%
echo  %GREEN%[2]%RESET% %WHITE%Uninstall%RESET%
echo  %GREEN%[3]%RESET% %WHITE%Exit%RESET%
echo.
choice /c 123 /n /m "  %GREEN%Select [1-3]: %RESET%"
if errorlevel 3 exit /b 0
if errorlevel 2 goto :uninstall_flow
if errorlevel 1 goto :install_flow
goto :main_menu

:detect_gpus
set "HAS_NVIDIA=0"
set "GPU_COUNT=0"
set "NVIDIA_NAME="
for /f "usebackq delims=" %%G in (`powershell -NoProfile -InputFormat None -Command "Get-CimInstance Win32_VideoController | Select-Object -ExpandProperty Name" ^<nul 2^>nul`) do (
    set /a GPU_COUNT+=1
    set "GPU_!GPU_COUNT!=%%G"
    set "GPU_NAME=%%G"
    if /i not "!GPU_NAME:NVIDIA=!"=="!GPU_NAME!" if /i not "!GPU_NAME:RTX=!"=="!GPU_NAME!" (
        set "HAS_NVIDIA=1"
        if not defined NVIDIA_NAME set "NVIDIA_NAME=%%G"
    )
)
goto :eof

:print_header
echo.
echo  %GREEN%STANDALONE 0.10%RESET%
echo  %GRAY%----------------------------------------%RESET%
echo.
goto :eof

:wait_enter
echo.
set "_WAIT="
set /p "_WAIT=  %GRAY%Press Enter...%RESET% "
goto :eof

:prompt_target_dir
set "TARGET_DIR="
echo  %GRAY%Folder containing the game EXE. Enter = Back.%RESET%
echo.
set /p "TARGET_DIR=  %WHITE%Game folder: %RESET%"
if not defined TARGET_DIR exit /b 1
set "TARGET_DIR=%TARGET_DIR:"=%"
if not defined TARGET_DIR exit /b 1
if "%TARGET_DIR:~-1%"=="\" (
    if not "%TARGET_DIR:~-2%"==":\" set "TARGET_DIR=%TARGET_DIR:~0,-1%"
)
if not exist "%TARGET_DIR%\" (
    echo.
    echo  %RED%Folder not found.%RESET%
    call :wait_enter
    exit /b 1
)
exit /b 0

:install_flow
cls
call :print_header
echo  %WHITE%Install%RESET%
echo.
if not "%HAS_NVIDIA%"=="1" (
    echo  %RED%NVIDIA RTX not detected. AMD / Intel unavailable.%RESET%
    call :wait_enter
    goto :main_menu
)

call :prompt_target_dir
if errorlevel 1 goto :main_menu

if exist "%TARGET_DIR%\%MANIFEST_NAME%" (
    set "EXIST_LOADER="
    for /f "usebackq tokens=1,* delims==" %%A in ("%TARGET_DIR%\%MANIFEST_NAME%") do (
        if /i "%%A"=="LOADER" set "EXIST_LOADER=%%B"
    )
    echo.
    echo  %RED%Already installed: !EXIST_LOADER!%RESET%
    echo  %GRAY%Uninstall before switching.%RESET%
    call :wait_enter
    goto :main_menu
)

:choose_loader
cls
call :print_header
echo  %WHITE%Select installation type%RESET%
echo.
set "ST_VER=%GREEN%✓ Available%RESET%"
set "ST_XI4=%GREEN%✓ Available%RESET%"
set "ST_XI3=%GREEN%✓ Available%RESET%"
if exist "%TARGET_DIR%\version.dll" set "ST_VER=%RED%✗ Already exists%RESET%"
if exist "%TARGET_DIR%\xinput1_4.dll" set "ST_XI4=%RED%✗ Already exists%RESET%"
if exist "%TARGET_DIR%\xinput1_3.dll" set "ST_XI3=%RED%✗ Already exists%RESET%"
echo  %GREEN%[1]%RESET% %WHITE%version.dll   %RESET% %ST_VER%
echo  %GREEN%[2]%RESET% %WHITE%xinput1_4.dll %RESET% %ST_XI4%
echo  %GREEN%[3]%RESET% %WHITE%xinput1_3.dll %RESET% %ST_XI3%
echo.
echo  %GRAY%[0] Back%RESET%
echo.
choice /c 1230 /n /m "  %GREEN%Select [0-3]: %RESET%"
if errorlevel 4 goto :main_menu
set "CHOSEN_DLL="
if errorlevel 3 (
    set "CHOSEN_DLL=xinput1_3.dll"
) else if errorlevel 2 (
    set "CHOSEN_DLL=xinput1_4.dll"
) else if errorlevel 1 (
    set "CHOSEN_DLL=version.dll"
)
if not defined CHOSEN_DLL goto :choose_loader

set "USED_BACKUP=0"
if exist "%TARGET_DIR%\%CHOSEN_DLL%" (
    echo.
    echo  %RED%%CHOSEN_DLL% already exists.%RESET%
    if exist "%TARGET_DIR%\%CHOSEN_DLL%.hsf_backup" (
        echo.
        echo  %RED%Backup already exists. Choose another loader.%RESET%
        call :wait_enter
        goto :choose_loader
    )
    echo.
    echo  %GREEN%[1]%RESET% %WHITE%Back up and install%RESET%
    echo  %GREEN%[2]%RESET% %WHITE%Choose another%RESET%
    echo  %GRAY%[0] Cancel%RESET%
    echo.
    set "CONFLICT_CHOICE="
    set /p "CONFLICT_CHOICE=Choose action [0-2]: "
    if defined CONFLICT_CHOICE set "CONFLICT_CHOICE=!CONFLICT_CHOICE:"=!"
    if "!CONFLICT_CHOICE!"=="2" goto :choose_loader
    if not "!CONFLICT_CHOICE!"=="1" goto :main_menu

    move /y "%TARGET_DIR%\%CHOSEN_DLL%" "%TARGET_DIR%\%CHOSEN_DLL%.hsf_backup" >nul
    if errorlevel 1 (
        echo.
        echo  %RED%Backup failed. Installation stopped.%RESET%
        call :wait_enter
        goto :main_menu
    )
    set "USED_BACKUP=1"
)

copy /y "%BIN_DIR%\%CHOSEN_DLL%" "%TARGET_DIR%\%CHOSEN_DLL%" >nul
if errorlevel 1 (
    echo.
    echo  %RED%Installation failed.%RESET%
    if "!USED_BACKUP!"=="1" (
        if exist "%TARGET_DIR%\%CHOSEN_DLL%.hsf_backup" (
            move /y "%TARGET_DIR%\%CHOSEN_DLL%.hsf_backup" "%TARGET_DIR%\%CHOSEN_DLL%" >nul
            echo  %GREEN%Original restored.%RESET%
        )
    )
    call :wait_enter
    goto :main_menu
)

(
    echo VERSION=%RELEASE_VERSION%
    echo LOADER=%CHOSEN_DLL%
    echo BACKUP=!USED_BACKUP!
    echo INSTALLED_AT=!DATE! !TIME!
) > "%TARGET_DIR%\%MANIFEST_NAME%"
if errorlevel 1 (
    echo  %RED%Could not write installation record.%RESET%
    call :wait_enter
    goto :main_menu
)

echo.
echo  %GREEN%✓ Installed: %CHOSEN_DLL%%RESET%
if "!USED_BACKUP!"=="1" echo  %GRAY%Original backed up.%RESET%
call :wait_enter
goto :main_menu

:uninstall_flow
cls
call :print_header
echo  %WHITE%Uninstall%RESET%
echo.
call :prompt_target_dir
if errorlevel 1 goto :main_menu

if exist "%TARGET_DIR%\%MANIFEST_NAME%" (
    set "UN_LOADER="
    set "UN_BACKUP=0"
    for /f "usebackq tokens=1,* delims==" %%A in ("%TARGET_DIR%\%MANIFEST_NAME%") do (
        if /i "%%A"=="LOADER" set "UN_LOADER=%%B"
        if /i "%%A"=="BACKUP" set "UN_BACKUP=%%B"
    )
    set "KNOWN_LOADER=0"
    for %%D in (version.dll xinput1_4.dll xinput1_3.dll) do if /i "!UN_LOADER!"=="%%D" set "KNOWN_LOADER=1"
    if "!KNOWN_LOADER!"=="0" (
        echo  %RED%Invalid installation record. Nothing removed.%RESET%
        call :wait_enter
        goto :main_menu
    )
    if "!UN_BACKUP!"=="1" if not exist "%TARGET_DIR%\!UN_LOADER!.hsf_backup" (
        echo  %RED%Original backup missing. Nothing removed.%RESET%
        call :wait_enter
        goto :main_menu
    )
    if exist "%TARGET_DIR%\!UN_LOADER!" (
        fc /b "%BIN_DIR%\!UN_LOADER!" "%TARGET_DIR%\!UN_LOADER!" >nul 2>nul
        if errorlevel 1 (
            echo  %RED%Loader differs from this release. Nothing removed.%RESET%
            call :wait_enter
            goto :main_menu
        )
    )
    echo.
    echo  %GRAY%Installed: !UN_LOADER!%RESET%
    if exist "%TARGET_DIR%\!UN_LOADER!" (
        del /f /q "%TARGET_DIR%\!UN_LOADER!"
        if errorlevel 1 (
            echo  %RED%Unable to remove loader. Close the game.%RESET%
            call :wait_enter
            goto :main_menu
        )
        echo  %GREEN%✓ Removed: !UN_LOADER!%RESET%
    ) else (
        echo  %GRAY%Loader already absent.%RESET%
    )
    if "!UN_BACKUP!"=="1" (
        if exist "%TARGET_DIR%\!UN_LOADER!.hsf_backup" (
            move /y "%TARGET_DIR%\!UN_LOADER!.hsf_backup" "%TARGET_DIR%\!UN_LOADER!" >nul
            if errorlevel 1 (
                echo  %RED%Unable to restore original. Backup retained.%RESET%
                call :wait_enter
                goto :main_menu
            )
            echo  %GREEN%Original restored.%RESET%
        )
    )
    del /f /q "%TARGET_DIR%\%MANIFEST_NAME%" >nul
    goto :ask_remove_log
)

echo.
echo  %GRAY%No installation record found.%RESET%
echo  %GRAY%Checking exact release files...%RESET%
set "MATCHED_DLL="
set "MATCH_COUNT=0"
for %%D in (version.dll xinput1_4.dll xinput1_3.dll) do (
    if exist "%TARGET_DIR%\%%D" (
        fc /b "%BIN_DIR%\%%D" "%TARGET_DIR%\%%D" >nul 2>nul
        if not errorlevel 1 (
            set "MATCHED_DLL=%%D"
            set /a MATCH_COUNT+=1
        )
    )
)
if not "!MATCH_COUNT!"=="1" (
    echo  %RED%No unique matching installation. Nothing removed.%RESET%
    call :wait_enter
    goto :main_menu
)
if exist "%TARGET_DIR%\%MATCHED_DLL%.hsf_backup" (
    echo  %RED%Backup without installation record. Nothing removed.%RESET%
    call :wait_enter
    goto :main_menu
)
choice /c YN /n /m "  %WHITE%Remove %MATCHED_DLL%? [Y/N]: %RESET%"
if errorlevel 2 goto :main_menu
if not errorlevel 1 goto :main_menu
del /f /q "%TARGET_DIR%\%MATCHED_DLL%" >nul 2>nul
if errorlevel 1 (
    echo  %RED%Unable to remove loader.%RESET%
    call :wait_enter
    goto :main_menu
)
echo  %GREEN%✓ Removed: %MATCHED_DLL%%RESET%

:ask_remove_log
if exist "%TARGET_DIR%\NativeFractionalDLSSG.log" (
    echo.
    set "DEL_LOG="
    set /p "DEL_LOG=Remove NativeFractionalDLSSG.log as well? [y/N]: "
    if /i "%DEL_LOG%"=="y" (
        del /f /q "%TARGET_DIR%\NativeFractionalDLSSG.log" >nul
        echo  %GRAY%Log removed.%RESET%
    )
)
echo.
echo  %GREEN%✓ Uninstalled%RESET%
call :wait_enter
goto :main_menu



:missing_bins
cls
call :print_header
echo.
echo  %RED%Release files not found.%RESET%
echo  %GRAY%Extract the complete release ZIP first.%RESET%
echo  %GRAY%Expected folder:%RESET%
echo  %WHITE%"%BIN_DIR%"%RESET%
call :wait_enter
exit /b 1
