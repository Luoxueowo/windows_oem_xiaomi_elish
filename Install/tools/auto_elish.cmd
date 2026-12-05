@echo off
echo [1/5] Loading Xiaomi Pad 5 Pro drivers...
for /r X:\windows_oem_xiaomi_elish\Platform\Kona %%i in (*.inf) do (
    echo Loading %%i
    drvload "%%i"
)
ping 127.0.0.1 -n 5 >nul
echo [2/5] Searching Windows partition...
set WINDRIVE=
for %%d in (C D E F G H I J K L M N O P Q R T U V W Y Z) do (
    if exist "%%d:\Windows\System32\dism.exe" set WINDRIVE=%%d:
)
if "%WINDRIVE%"=="" (
    echo ERROR: Windows partition not found!
    diskpart /s X:\Windows\System32\listvol.txt
    pause
    exit /b 1
)
echo Found Windows on %WINDRIVE%
echo [3/5] Injecting drivers into %WINDRIVE%...
%WINDRIVE%\Windows\System32\dism.exe /Image:%WINDRIVE%\ /Add-Driver /Driver:X:\windows_oem_xiaomi_elish\Platform\Kona /Recurse /ForceUnsigned > %WINDRIVE%\elish_install.log 2>&1
%WINDRIVE%\Windows\System32\dism.exe /Image:%WINDRIVE%\ /Add-Driver /Driver:X:\windows_oem_xiaomi_elish\Platform\Drivers /Recurse /ForceUnsigned >> %WINDRIVE%\elish_install.log 2>&1
echo [4/5] Copying firmware files to Windows\System32\drivers...
set FW_SRC=X:\windows_oem_xiaomi_elish\Platform\Extensions\Firmware\System32_drivers
set FW_DST=%WINDRIVE%\Windows\System32\drivers
if exist "%FW_SRC%\" (
    if not exist "%FW_DST%\" mkdir "%FW_DST%"
    xcopy "%FW_SRC%\*" "%FW_DST%\" /E /I /Y /H /R /K >> %WINDRIVE%\elish_install.log 2>&1
    echo Firmware copy exit code: %ERRORLEVEL%
) else (
    echo WARNING: Firmware source not found: %FW_SRC%
)
echo [5/5] Fixing UEFI BCD on ESP...
mountvol S: /S
bcdboot %WINDRIVE%\Windows /s S: /f UEFI >> %WINDRIVE%\elish_install.log 2>&1
bcdedit /store S:\EFI\Microsoft\Boot\BCD /set {default} testsigning on >> %WINDRIVE%\elish_install.log 2>&1
bcdedit /store S:\EFI\Microsoft\Boot\BCD /set {default} nointegritychecks on >> %WINDRIVE%\elish_install.log 2>&1
echo DONE! Rebooting in 5 seconds...
ping 127.0.0.1 -n 6 >nul
wpeutil reboot
