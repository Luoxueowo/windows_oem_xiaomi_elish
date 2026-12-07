# Platform\Extensions\Scripts — 实用控制与测试脚本

| 脚本文件 | 用途 | 运行示例（平板端） |
|---|---|---|
| `elish-brightness.ps1` | KTZ8866 屏幕亮度控制与系统托盘滑块 | `powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-brightness.ps1" -Tray` |
| `elish-otg.ps1` | 控制 USB-C 5V OTG 开关与查看状态 | `powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-otg.ps1" on` |
| `elish-gps.ps1` | 控制 GNSS 默认关闭/热启开关及串口 NMEA 测试 | `powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-gps.ps1" on` |
| `elish-torch.ps1` | 控制后置闪光灯/手电筒开关与亮度 | `powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-torch.ps1" on` |
| `elish-batt.ps1` | 切换 PM8150B 充电功率档位并查看实时电压/电流/功率/温度（`off`/`15w`/`18w`/`status`） | `powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-batt.ps1" status` |
