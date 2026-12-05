# 注册任意用户登录后无窗口后台静默修复音频的计划任务
Get-ScheduledTask | Where-Object { $_.TaskName -like "*Audio*" -or ($_.Actions.Arguments -like "*UMI0005*") -or ($_.Actions.Arguments -like "*ELIS0005*") } |
    Unregister-ScheduledTask -Confirm:$false -ErrorAction SilentlyContinue

$action    = New-ScheduledTaskAction -Execute "pnputil.exe" -Argument "/restart-device ACPI\ELIS0005\0"
$trigger   = New-ScheduledTaskTrigger -AtLogOn
$principal = New-ScheduledTaskPrincipal -UserId "NT AUTHORITY\SYSTEM" -LogonType ServiceAccount -RunLevel Highest
$settings  = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -Hidden

Register-ScheduledTask -TaskName "ElishAudioFix" -Action $action -Trigger $trigger -Principal $principal -Settings $settings -Force
Write-Host "ElishAudioFix task registered (SYSTEM / AtLogOn / Hidden)."
