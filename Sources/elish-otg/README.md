# elish-otg — Xiaomi Pad 5 Pro USB-C 自动 5V OTG 供电控制驱动

## 1. 概述
本驱动为 WDM 内核服务驱动（`start= auto`，配合 `Platform\Extensions\Scripts\elish-otg.ps1` 使用），参考 `MunchOtgDxe` 实现对小米平板 5 Pro (`elish`) Type-C 接口的 **全自动热插拔检测与 5V OTG 反向供电控制**（同时保留手动开关调试接口）。

> 注：`Xiaomi Pad 5 Pro` 为纯 USB 2.0 硬件设计（无外置 `FSA4480` / `PS5169` 等 Type-C Mux 或 Redriver），Type-C CC 状态检测与 5V VBUS 升压完全由 `PM8150B (SID 2)` 直接控制。

## 2. 硬件拓扑
- **设备对象**：`\Device\ElishOtg` / `\DosDevices\ElishOtg`
- **SPMI 总线**：PMIC Arbiter v5（Core `0x0C440000`、Channels `0x0C600000`、Observer `0x0E600000`）
- **目标寄存器**：`PM8150B (SID 2)`
  - `DCDC_CMD_OTG (0x1140)` bit 0：5V OTG 升压开关
  - `DCDC_OTG_CFG (0x1153)` bit 1：软件控制模式（清 0）
  - `TYPEC_MISC_STATUS (0x150B) / TYPEC_SRC_STATUS (0x1508)`：`BIT0 (CC_ATTACHED)`、`BIT4 (DEBOUNCE_DONE)`、`BIT5 (VBUS_ERROR)`、`BIT6 (VBUS_STATUS)`、`BIT7 (DFP_MODE)`
  - `USBIN_INT_RT_STS (0x1310)` bit 4：外部充电器输入检测
  - `TYPEC_MODE_CFG (0x1544)` bit 0..2：保持 DRP 双角色检测开启（清除 `EN_SNK_ONLY` / `TYPEC_DISABLE_CMD`），确保重复拔插外设均可重新触发 CC 检测

## 3. 实现原理（自动模式 + 防倒灌互锁）
1. **自动热插拔轮询（默认开启）**：内核工作线程每 500ms 读取 `PM8150B` `0x150B` 与 `0x1310`：
   - 检测到 `USBIN (0x1310 bit4)` 或 `TYPEC_VBUS_STATUS/ERROR (0x150B bit6/5)`：立即确保关闭 5V OTG，防止倒灌；
   - 检测到 `CC_ATTACHED | DEBOUNCE_DONE | DFP_MODE (0x91)` 且无外部 VBUS：自动清 `0x1153 bit1` 并置位 `0x1140 bit0` 开启 5V 升压；
   - 外设拔出时自动关闭 `0x1140 bit0` 省电。
2. **配合 UEFI**：在 `Mu-Silicium` 中配套提供 `ElishOtgDxe`，开机前已插外设时在 `ReadyToBoot` 阶段提前供电，进入 Windows 后由 `elish-otg.sys` 接管热插拔。

## 4. 状态查询与手动调试（平板端）
```powershell
powershell -ExecutionPolicy Bypass -File "C:\...\Platform\Extensions\Scripts\elish-otg.ps1" status
powershell -ExecutionPolicy Bypass -File "C:\...\Platform\Extensions\Scripts\elish-otg.ps1" auto
powershell -ExecutionPolicy Bypass -File "C:\...\Platform\Extensions\Scripts\elish-otg.ps1" on
powershell -ExecutionPolicy Bypass -File "C:\...\Platform\Extensions\Scripts\elish-otg.ps1" off

## 5. 在源码目录编译并签名
```powershell
cd C:\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-otg; msbuild elish-otg.vcxproj /p:Configuration=Release /p:Platform=ARM64 /p:EnableInf2cat=false; signtool sign /fd SHA256 /n "WDKTestCert Administrator" ARM64\Release\elish-otg.sys
```

## 6. 平板端远程安装示例
```powershell
Copy-Item "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-otg\ARM64\Release\elish-otg.sys" C:\Windows\System32\drivers\elish-otg.sys -Force; sc.exe create elish-otg type= kernel start= demand binPath= "\SystemRoot\System32\drivers\elish-otg.sys"; sc.exe start elish-otg
```
   
