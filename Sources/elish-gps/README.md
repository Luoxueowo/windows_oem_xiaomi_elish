# elish-gps — Xiaomi Pad 5 Pro Airoha AG3335 GNSS (COM)

## 1. 概述
本驱动直接驱动小米平板 5 Pro 板载的 **Airoha AG3335** 多星系 GNSS 定位芯片，在内核态完成电源、时钟、UART 握手与星历初始化，并向上暴露一个标准的 Windows 虚拟串口（`COMx`），任何支持 NMEA-0183 的地图/导航/串口软件都可直接读取 1 Hz 实时定位数据。

## 2. 硬件拓扑
- **设备节点**：`ROOT\ELISH_GPS`（Ports 设备类，自动分配 `COM3`/`COM4` 等端口号）
- **UART 控制器**：Qualcomm QUP0 SE5 GENI UART（物理基址 `0x00994000`，大小 `0x4000`，**921600 8N1**，无硬件流控）
- **GCC 时钟**：`GCC_QUPV3_WRAP0_S5_CLK`（投票寄存器 `0x00152008` bit 15），RCG `0x00117600`（设为 `29.4912 MHz`，`div=2` 精确分频出 921600 波特率）
- **TLMM 引脚**：
  - UART 引脚：`TLMM_NORTH (0x0F900000)` GPIO 12–15 (`func=1`, `qup5`, 2mA, no-pull)
  - `gps-ldo`：`TLMM_SOUTH (0x0F500000)` GPIO 46（高电平开启 LDO）
  - `GPS_EN`：`TLMM_WEST (0x0F100000)` GPIO 158（高电平使能芯片）
- **PMIC 时钟**：PM8150（SPMI SID `0`）GPIO3（`0xC200`），通过 `PMIC_ARB_OP_EXT_WRITEL (0)` 配置为 `func1` 数字输出时钟

## 3. 实现原理
1. **上电与 1 秒握手窗口**：AG3335 从片内 SPI Flash 自动启动（BROM 115200 -> Bootloader 切换 921600 -> `gnss_demo` 固件）。驱动上电后在 900 ms 窗口内每 60 ms 发送一次 `$PAIR002*38`，收到 `$PAIR001,002,0*39` 应答后进入初始化。
2. **运行时星座与语句配置**：依次发送 `$PAIR021*39`（查询版本）、`$PAIR066,1,1,1,1,0,0*3A`（开启 GPS+GLONASS+Galileo+BDS 四星系）、`$PAIR062,0..6,1`（开启 GGA/GLL/GSA/GSV/RMC/VTG/ZDA）、`$PAIR086,0*28`（关闭二进制调试流）与 `$PAIR003*39`（冷启动搜星）。
3. **默认关闭与按需热启开关**：驱动默认处于省电关闭状态（不给 GNSS 上电也不轮询串口），轮询读取 `HKLM\SYSTEM\CurrentControlSet\Services\elish-gps\Parameters\Enabled`（缺省为 `0`）。当脚本将 `Enabled` 设为 `1` 后 1 秒内自动上电初始化；设回 `0` 后立即断电释放串口映射，无需重启或禁用设备。
4. **NMEA 过滤与虚拟串口**：开启后后台线程轮询 GENI RX FIFO，丢弃 `$DACFOC_info` / `$TCFOC` / `$dopa` 等调试行，仅将 XOR 校验通过的 `$G*` 标准 NMEA 语句写入 `COMx` 环形缓冲区并实现完整的 Windows `IOCTL_SERIAL_*` 接口。

## 4. 日志路径与调试方法
- **内核日志**：`DebugView` 过滤 `*elish-gps*`，可看到 `pm8150 gpio3 after`、`FW version: $PAIR021,...`、`ACK $PAIR002 ok` 及每 35 条一次的 NMEA 摘要。
- **电源开关脚本**（默认关闭，开启后再测串口）：
  ```powershell
  powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-gps.ps1" on   # 开启（off 关闭 / status 查看）
  ```
- **串口测试脚本**：
  ```powershell
  powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-gps.ps1" test -Seconds 15
  ```

## 5. 已知问题与注意事项
- **不要刷写 GNSS Flash**：芯片内部 SPI Flash 固件完好且开机自启，任何情况下都不要尝试重刷 Flash。
- **室内无定位属正常**：室内屏蔽环境下仍会正常输出 1 Hz NMEA（`$GPGGA` 质量为 0），拿到窗边或室外通常 1–2 分钟内完成冷启动定位。

## 6. 在源码目录编译并签名
```powershell
cd C:\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-gps; msbuild elish-gps.vcxproj /p:Configuration=Release /p:Platform=ARM64 /p:EnableInf2cat=true; Copy-Item ARM64\Release\elish-gps.sys ARM64\Release\elish-gps\ -Force; signtool sign /fd SHA256 /n "WDKTestCert Administrator" ARM64\Release\elish-gps\elish-gps.cat
```

## 7. 平板端远程安装示例
```powershell
pnputil /add-driver "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-gps\ARM64\Release\elish-gps\elish-gps.inf" /install
```
