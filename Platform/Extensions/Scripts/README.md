# Platform\Extensions\Scripts — 实用控制与测试脚本

| 脚本文件 | 用途 | 运行示例（平板端） |
|---|---|---|
| `elish-brightness.ps1` | KTZ8866 屏幕亮度控制与系统托盘滑块 | `powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-brightness.ps1" -Tray` |
| `elish-otg.ps1` | 控制 USB-C 5V OTG 开关与查看状态 | `powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-otg.ps1" on` |
| `elish-gps-test.ps1` | 读取 GPS 虚拟串口实时 NMEA 数据 | `powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-gps-test.ps1" -Seconds 15` |
| `install-audio-fix-task.ps1` | 注册任意用户登录后静默后台重启声卡任务 | `powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\install-audio-fix-task.ps1"` |
| `elish-torch.ps1` | 控制后置闪光灯/手电筒开关与亮度 | `powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-torch.ps1" on` |
