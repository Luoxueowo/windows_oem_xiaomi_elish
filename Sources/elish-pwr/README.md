# elish-pwr — Xiaomi Pad 5 Pro Wireless & Bluetooth (QCA6390)

## 1. 概述
本驱动负责小米平板 5 Pro 上 **Qualcomm QCA6390** 无线二合一芯片的射频电源管理、PCIe0 APPS SMMU 流映射（确保 `qcwlan` Wi-Fi 正常工作）以及蓝牙 HCI over QUP0 SE6 UART 传输总线（向下对接 Windows 原生 `BthMini` 蓝牙协议栈）。

## 2. 硬件拓扑
- **ACPI 节点**：`ACPI\ELIS6390`（控制电源与 PCIe SMMU）与子设备 `ELISH\QCA6390_UART`
- **电源使能引脚**：`TLMM_NORTH (0x0F900000)` GPIO 20 (`WLAN_EN`)、GPIO 21 (`BT_EN`)
- **蓝牙串口**：QUP0 SE6 GENI UART（物理基址 `0x00998000`，GSIV `0x27F`），引脚 `TLMM_NORTH` GPIO 16–19 (`qup6`)
- **GCC 时钟**：`GCC_QUPV3_WRAP0_S6_CLK`（`0x00152008` bit 16），RCG `0x00117730`（115200 初始下载，可切 3 Mbps）
- **APPS SMMU**：`0x15000000`，为 PCIe0 Stream ID `0x1C00` / `0x1C01` 分配旁路 Context Bank
- **蓝牙固件依赖**（`C:\Windows\System32\drivers\`）：`htbtfw20.tlv`、`htnv20.bin`

## 3. 实现原理
1. **SMMU 映射**：为 QCA6390 PCIe0 分配并启用 SMMU Context Bank，防止 `qcwlan` DMA 触发系统卡死。
2. **QCA6390 蓝牙加载**：配置 GPIO 20/21 与 UART6 时钟，发送 `HCI_Reset` 与 `EDL_PATCH_VER_REQ`，从 `System32\drivers\` 读取 `htbtfw20.tlv` 与 `htnv20.bin` 分段下发并修补 NVM 参数。
3. **BthMini 总线**：枚举 `MS_BTHX_BTHMINI` 子设备，通过中断驱动的环形缓冲区处理 `IOCTL_BTHX_*` H4 HCI 帧收发。

## 4. 日志路径与调试方法
- **内核日志**：`DebugView` 过滤 `*elishpwr*`，可查看 `smmu:`、`bt: controller ready`、`bt: firmware download took ... ms`。
- **MAC 地址固定**：若 Wi-Fi 连接出现随机 MAC 异常，可执行：
  ```powershell
  Set-NetAdapterAdvancedProperty -Name "WLAN" -RegistryKeyword "NetworkAddress" -RegistryValue "021122334455"
  ```

## 5. 已知问题与注意事项
- 需确保 `C:\Windows\System32\drivers\` 下存在 `htbtfw20.tlv`、`htnv20.bin`（蓝牙）与 `bdwlan.elf`（Wi-Fi），否则蓝牙或 Wi-Fi 无法初始化。

## 6. 在源码目录编译并签名
```powershell
cd C:\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-pwr; msbuild elishpwr.vcxproj /p:Configuration=Release /p:Platform=ARM64 /p:EnableInf2cat=true; Copy-Item ARM64\Release\elishpwr.sys ARM64\Release\elishpwr\ -Force; signtool sign /fd SHA256 /n "WDKTestCert Administrator" ARM64\Release\elishpwr\elishpwr.cat
```

## 7. 平板端远程安装示例
```powershell
pnputil /add-driver "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-pwr\ARM64\Release\elishpwr\elishpwr.inf" /install
```
