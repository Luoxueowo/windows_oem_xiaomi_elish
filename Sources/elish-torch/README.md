# elish-torch — Xiaomi Pad 5 Pro PM8150L 后置闪光灯/手电筒驱动

## 1. 概述
本驱动为 KMDF PnP 内核驱动（配合 `Platform\Extensions\Scripts\elish-torch.ps1` 使用），用于控制小米平板 5 Pro (`elish`) 后置闪光灯 LED 进入持续照明（手电筒）模式，支持开关切换、0–255 级亮度调节与硬件寄存器状态回读，并在系统休眠、关机或驱动卸载时自动熄灭 LED。

## 2. 硬件拓扑
- **设备节点**：`ROOT\ELISH_TORCH`（System 设备类，`{4d36e97d-e325-11ce-bfc1-08002be10318}`，无需在 `Mu-Silicium` ACPI `.aml` 中新增条目）
- **设备对象**：`\Device\ElishTorch` / `\DosDevices\ElishTorch`（`\\.\ElishTorch`）
- **SPMI 总线**：PMIC Arbiter v5（Core `0x0C440000`、Channels `0x0C600000`、Observer `0x0E600000`）
- **目标外设**：Qualcomm PM8150L (`SID 5`) 多通道闪光灯模块 `0xD300`（`PPID = 0x05D3`，`qcom,pm8150l-flash-led`，`MVFLASH_3CH`）
- **LED 通道**：设备树 `led-sources = <1>`，对应 0 基硬件通道 `chan_id = 0`（`BIT(0)`）
- **核心寄存器**：
  - `FLASH_TYPE (0xD304)` = `0x18`、`FLASH_SUBTYPE (0xD305)` = `0x04`
  - `FLASH_STATUS1 (0xD308)`（过温/欠压状态）
  - `FLASH_CHAN_TIMER (0xD340)`（通道 0 安全定时器，手电筒模式清零关闭）
  - `FLASH_ITARGET (0xD343)`（通道 0 目标电流编码）
  - `FLASH_MODULE_EN (0xD346)` bit 7（模块总使能）
  - `FLASH_IRESOLUTION (0xD347)` bits `[1:0]`（步进分辨率：`0x03` = 5 mA/步进）
  - `FLASH_CHAN_STROBE (0xD349)`（触发源：`0x01` = 软件触发、电平有效、高电平使能）
  - `FLASH_CHAN_EN (0xD34C)` bit 0（通道 0 输出使能）

## 3. 实现原理
严格参照 Linux 主线 `drivers/leds/flash/leds-qcom-flash.c` 的 `TORCH_MODE` 时序：
1. **点亮前先安全复位**：先关闭 `FLASH_CHAN_EN` (`0xD34C`) 与 `FLASH_MODULE_EN` (`0xD346`)，再重新配置电流参数。
2. **电流与步进映射**：将用户输入亮度 `1..255` 线性映射至 `5..200 mA`（默认亮度 `128` 约 `100 mA`，安全上限 `200 mA` 与 Linux `TORCH_CURRENT_DEFAULT_UA` 一致），清零 `FLASH_CHAN_TIMER (0xD340)` 关闭闪光超时定时器，写入 `FLASH_ITARGET (0xD343)` 并配置 `FLASH_IRESOLUTION (0xD347)` 为 `0x03`（5 mA/步进）。
3. **软件 Strobe 点亮与自动熄灭**：置位 `FLASH_MODULE_EN (0xD346)` bit 7，写 `FLASH_CHAN_STROBE (0xD349) = 0x01`，最后置位 `FLASH_CHAN_EN (0xD34C)` bit 0；在 `EvtDeviceD0Exit` 与 `EvtDeviceReleaseHardware` 中强制熄灭 LED，防止休眠或卸载后常亮。

## 4. 日志路径与调试方法
- **状态查询与开关命令**（平板端管理员 PowerShell）：
  ```powershell
  powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-torch.ps1" status
  powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-torch.ps1" on
  powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-torch.ps1" off
  powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-torch.ps1" set 200
  powershell -ExecutionPolicy Bypass -File "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Platform\Extensions\Scripts\elish-torch.ps1" toggle
  ```
- **状态输出说明**：`status` 会同时打印 `APID_OK`、`TYPE` (`0x18`)、`SUBTYPE` (`0x04`)、`MOD_EN`、`CHAN_EN`、`ITARG`、`IRES` 与 `STS1` 原始寄存器值，便于确认 SPMI 通信是否正常。

## 5. 已知问题与注意事项
- **持续电流上限为 200 mA**：为防止后置单颗闪光灯珠长期高电流发热损伤，手电筒模式最高限制在 200 mA（非拍照瞬时 1.5 A 闪光模式）。
- **无需修改 ACPI `.aml`**：本驱动直接映射 SPMI Arbiter v5 物理 MMIO 空间，不依赖 `Mu-Silicium` 的 `DSDT.aml` 新增设备节点。

## 6. 在源码目录编译并签名
```powershell
cd C:\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-torch; msbuild elish-torch.vcxproj /p:Configuration=Release /p:Platform=ARM64 /p:EnableInf2cat=true; Copy-Item ARM64\Release\elish-torch.sys ARM64\Release\elish-torch\ -Force; signtool sign /fd SHA256 /n "WDKTestCert Administrator" ARM64\Release\elish-torch\elish-torch.sys; signtool sign /fd SHA256 /n "WDKTestCert Administrator" ARM64\Release\elish-torch\elish-torch.cat
```

## 7. 平板端远程安装示例
若设备管理器尚未创建 `ROOT\ELISH_TORCH` 节点，请优先运行 `Install\install-all.ps1`；若节点已存在，可直接执行：
```powershell
pnputil /add-driver "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-torch\ARM64\Release\elish-torch\elish-torch.inf" /install
```
