@echo off
title Xiaomi Pad 5 Pro (elish) Win11 Auto-Provisioning
echo ============================================================
echo   Xiaomi Pad 5 Pro (elish) Windows 11 PE Auto Installer
echo ============================================================

if not exist "X:\windows_oem_xiaomi_elish\Platform\Kona" (
    echo [WARN] X:\windows_oem_xiaomi_elish not found, skipping auto provisioning.
    exit /b 0
)

echo.
echo [1/6] Loading Kona platform drivers into WinPE...
for /r X:\windows_oem_xiaomi_elish\Platform\Kona %%i in (*.inf) do (
    echo   Loading %%~nxi
    drvload "%%i" >nul 2>&1
)
ping 127.0.0.1 -n 4 >nul

echo.
echo [2/6] Searching Windows installation partition...
set WINDRIVE=
for %%d in (C D E F G H I J K L M N O P Q R T U V W Y Z) do if not defined WINDRIVE if exist "%%d:\Windows\System32\dism.exe" set WINDRIVE=%%d:
if "%WINDRIVE%"=="" (
    echo [ERROR] Windows partition not found!
    if exist X:\Windows\System32\listvol.txt diskpart /s X:\Windows\System32\listvol.txt
    pause
    exit /b 1
)
echo   [OK] Found Windows on %WINDRIVE%

echo.
echo [3/6] Injecting Test CA Certificate and First-Logon RunOnce...
set LOG=%WINDRIVE%\elish_install.log
echo === Elish WinPE Auto Provisioning Log === > "%LOG%"
reg load HKLM\OFFSW "%WINDRIVE%\Windows\System32\config\SOFTWARE" >> "%LOG%" 2>&1
if not errorlevel 1 goto offsw_ok
echo [ERROR] Failed to load %WINDRIVE%\Windows\System32\config\SOFTWARE
pause
exit /b 1
:offsw_ok
set CA_REG=X:\windows_oem_xiaomi_elish\Install\tools\elish_ca.reg
if exist "%CA_REG%" goto import_ca
echo   [WARN] elish_ca.reg not found: %CA_REG%
echo [WARN] elish_ca.reg not found >> "%LOG%"
goto reg_runonce
:import_ca
reg import "%CA_REG%" >> "%LOG%" 2>&1
echo   [OK] CA certificate imported from elish_ca.reg
:reg_runonce
reg add "HKLM\OFFSW\Microsoft\Windows\CurrentVersion\RunOnce" /v "ElishAutoInstallDrivers" /t REG_SZ /d "cmd /c if exist %%SystemDrive%%\windows_oem_xiaomi_elish\Install\install-all.ps1 powershell.exe -NoProfile -ExecutionPolicy Bypass -File %%SystemDrive%%\windows_oem_xiaomi_elish\Install\install-all.ps1 -AutoRebootSeconds 30 -SkipKona -LiveInstall" /f >> "%LOG%" 2>&1
reg unload HKLM\OFFSW >> "%LOG%" 2>&1
echo   [OK] First-logon driver installation task registered.

echo.
echo [4/6] Injecting Kona + USB/Null boot-safe drivers into %WINDRIVE%...
"%WINDRIVE%\Windows\System32\dism.exe" /Image:%WINDRIVE%\ /Add-Driver /Driver:X:\windows_oem_xiaomi_elish\Platform\Kona /Recurse /ForceUnsigned >> "%LOG%" 2>&1
if errorlevel 1 goto kona_warn
echo   [OK] Kona drivers injected.
goto inject_usb
:kona_warn
echo   [WARN] Some Kona drivers returned non-zero status, see %LOG%.
:inject_usb
if exist "X:\windows_oem_xiaomi_elish\Platform\Drivers\01_elish-pep\" "%WINDRIVE%\Windows\System32\dism.exe" /Image:%WINDRIVE%\ /Add-Driver /Driver:X:\windows_oem_xiaomi_elish\Platform\Drivers\01_elish-pep /Recurse /ForceUnsigned >> "%LOG%" 2>&1
"%WINDRIVE%\Windows\System32\dism.exe" /Image:%WINDRIVE%\ /Add-Driver /Driver:X:\windows_oem_xiaomi_elish\Platform\Drivers\13_elish-usb-inbox /Recurse /ForceUnsigned >> "%LOG%" 2>&1
"%WINDRIVE%\Windows\System32\dism.exe" /Image:%WINDRIVE%\ /Add-Driver /Driver:X:\windows_oem_xiaomi_elish\Platform\Drivers\14_elish-null /Recurse /ForceUnsigned >> "%LOG%" 2>&1
echo   [OK] USB inbox and Null stub drivers injected.

echo.
echo [5/6] Copying firmware, unattend.xml, project, and patching Specialize.xml...
set FW_SRC=X:\windows_oem_xiaomi_elish\Platform\Extensions\Firmware\System32_drivers
set FW_DST=%WINDRIVE%\Windows\System32\drivers
if not exist "%FW_SRC%\" goto no_fw
if not exist "%FW_DST%\" mkdir "%FW_DST%"
xcopy "%FW_SRC%\*" "%FW_DST%\" /E /I /Y /H /R /K >> "%LOG%" 2>&1
echo   [OK] Firmware copied, exit=%ERRORLEVEL%.
goto copy_unattend
:no_fw
echo   [WARN] Firmware source not found: %FW_SRC%

:copy_unattend
set UNATTEND_SRC=X:\windows_oem_xiaomi_elish\Install\tools\unattend.xml
if not exist "%UNATTEND_SRC%" goto copy_repo
if not exist "%WINDRIVE%\Windows\Panther\" mkdir "%WINDRIVE%\Windows\Panther"
copy /Y "%UNATTEND_SRC%" "%WINDRIVE%\Windows\Panther\unattend.xml" >> "%LOG%" 2>&1
echo   [OK] unattend.xml copied to %WINDRIVE%\Windows\Panther\

:copy_repo
echo   Copying windows_oem_xiaomi_elish to %WINDRIVE%\windows_oem_xiaomi_elish...
xcopy "X:\windows_oem_xiaomi_elish" "%WINDRIVE%\windows_oem_xiaomi_elish\" /E /I /Y /H /R /K >> "%LOG%" 2>&1
echo   [OK] Project copied to %WINDRIVE%\windows_oem_xiaomi_elish.

set SPEC_XML=%WINDRIVE%\Windows\System32\Sysprep\ActionFiles\Specialize.xml
if not exist "%SPEC_XML%" goto skip_spec
takeown /F "%SPEC_XML%" /A >> "%LOG%" 2>&1
icacls "%SPEC_XML%" /grant Administrators:F >> "%LOG%" 2>&1
if exist "%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" goto use_ps_spec
if exist "%SystemRoot%\System32\cscript.exe" goto use_vbs_spec
echo   [WARN] Neither PowerShell nor cscript.exe is present in this WinPE; Specialize.xml was not patched.
goto skip_spec

:use_ps_spec
powershell.exe -NoProfile -ExecutionPolicy Bypass -Command "$p='%SPEC_XML%'; [xml]$d=Get-Content $p -Raw -Encoding UTF8; $d.SelectNodes(\"//*[contains(@ComponentName,'SpBcd') or contains(@name,'SpBcd')]\") | ForEach-Object { $null=$_.ParentNode.RemoveChild($_) }; $d.Save($p)" >> "%LOG%" 2>&1
goto done_spec

:use_vbs_spec
> "%TEMP%\rm_spbcd.vbs" echo Set x = CreateObject("Microsoft.XMLDOM")
>> "%TEMP%\rm_spbcd.vbs" echo x.async = False
>> "%TEMP%\rm_spbcd.vbs" echo x.setProperty "SelectionLanguage", "XPath"
>> "%TEMP%\rm_spbcd.vbs" echo x.load "%SPEC_XML%"
>> "%TEMP%\rm_spbcd.vbs" echo Set nodes = x.selectNodes("//*[contains(@ComponentName,'SpBcd') or contains(@name,'SpBcd')]")
>> "%TEMP%\rm_spbcd.vbs" echo For Each n In nodes
>> "%TEMP%\rm_spbcd.vbs" echo     n.parentNode.removeChild n
>> "%TEMP%\rm_spbcd.vbs" echo Next
>> "%TEMP%\rm_spbcd.vbs" echo x.save "%SPEC_XML%"
cscript.exe //nologo "%TEMP%\rm_spbcd.vbs" >> "%LOG%" 2>&1
del /f /q "%TEMP%\rm_spbcd.vbs" 2>nul

:done_spec
echo   [OK] Specialize.xml patched, SpBcd removed.
:skip_spec

echo.
echo [6/6] Fixing UEFI BCD on ESP...
mountvol S: /S >> "%LOG%" 2>&1
if not exist "S:\EFI" echo   [WARN] mountvol S: /S did not mount S:\EFI, trying bcdboot anyway...
bcdboot %WINDRIVE%\Windows /s S: /f UEFI >> "%LOG%" 2>&1
if errorlevel 1 goto bcdboot_warn
echo   [OK] bcdboot completed.
goto cfg_bcd
:bcdboot_warn
echo   [WARN] bcdboot returned non-zero status, see %LOG%.

:cfg_bcd
if not exist "S:\EFI\Microsoft\Boot\BCD" goto bcd_missing
reg load HKLM\OFFBCD S:\EFI\Microsoft\Boot\BCD >> "%LOG%" 2>&1
reg add "HKLM\OFFBCD\Description" /v System /t REG_DWORD /d 1 /f >> "%LOG%" 2>&1
reg unload HKLM\OFFBCD >> "%LOG%" 2>&1
bcdedit /store S:\EFI\Microsoft\Boot\BCD /set {bootmgr} displayorder {default} >> "%LOG%" 2>&1
bcdedit /store S:\EFI\Microsoft\Boot\BCD /set {bootmgr} displaybootmenu no >> "%LOG%" 2>&1
bcdedit /store S:\EFI\Microsoft\Boot\BCD /timeout 0 >> "%LOG%" 2>&1
bcdedit /store S:\EFI\Microsoft\Boot\BCD /set {default} testsigning on >> "%LOG%" 2>&1
bcdedit /store S:\EFI\Microsoft\Boot\BCD /set {default} nointegritychecks on >> "%LOG%" 2>&1
bcdedit /store S:\EFI\Microsoft\Boot\BCD /set {default} bootlog yes >> "%LOG%" 2>&1
bcdedit /store S:\EFI\Microsoft\Boot\BCD /set {default} bootstatuspolicy ignoreallfailures >> "%LOG%" 2>&1
bcdedit /store S:\EFI\Microsoft\Boot\BCD /set {default} recoveryenabled no >> "%LOG%" 2>&1
echo   [OK] BCD configured: timeout=0, testsigning=on, nointegritychecks=on.
goto done_all

:bcd_missing
echo   [ERROR] S:\EFI\Microsoft\Boot\BCD not found! Check %LOG%.
pause
exit /b 1

:done_all
echo.
echo ============================================================
echo   All done! Log saved to %LOG%
echo   Rebooting in 5 seconds, press Ctrl+C to cancel...
echo ============================================================
ping 127.0.0.1 -n 6 >nul
wpeutil reboot
