# elish-touch — Xiaomi Pad 5 Pro Touchscreen (NT36523)

## 1. 概述
本驱动为小米平板 5 Pro 的 **Novatek NT36523** 触控芯片提供原生 Windows 11 ARM64 多点触控支持（支持 250Hz 报告率）。

## 2. 硬件拓扑
- **ACPI 节点**：`ACPI\QCOM250F`
- **SPI 控制器**：QUP0 SE4 GENI SPI（物理基址 `0x00990000`）
- **屏体固件**（`C:\Windows\System32\drivers\`）：`novatek_nt36523_fw01.bin`（CSOT）、`novatek_nt36523_fw02.bin`（BOE）

## 3. 实现原理
通过独立轮询模式操作 QUP0 SE4 GENI SPI 控制器读取 NT36523 触控坐标帧，将多指触控点解析并转换为标准 Windows HID Digitizer 多点触控报告提交给系统输入子系统。首次加载并成功下发固件后，驱动会将固件常驻缓存在非分页内存（`fwCache`）中，后续看门狗触发硬件复位恢复时直接从内存重刷固件（`download from RAM cache`），避免重复读盘。

## 4. 日志路径与调试方法
- **诊断日志文件**：驱动支持输出诊断信息至 `C:\Windows\Temp\nt36523_diag.txt`（仅在调试触发时生成），日常内核日志可通过 `DebugView` 过滤触控关键字查看。

## 5. 已知问题与注意事项
- 请确保 `novatek_nt36523_fw01.bin` 与 `novatek_nt36523_fw02.bin` 已复制至 `C:\Windows\System32\drivers\`（`Install\install-all.ps1` 会自动复制）。

## 6. 在源码目录编译并签名
```powershell
cd C:\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-touch; msbuild elish-touch.vcxproj /p:Configuration=Release /p:Platform=ARM64 /p:EnableInf2cat=true; Copy-Item ARM64\Release\elish-touch.sys ARM64\Release\elish-touch\ -Force; signtool sign /fd SHA256 /n "WDKTestCert Administrator" ARM64\Release\elish-touch\elish-touch.cat
```

## 7. 平板端远程安装示例
```powershell
pnputil /add-driver "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-touch\ARM64\Release\elish-touch\elish-touch.inf" /install
```
