# elish-null — Xiaomi Pad 5 Pro Unused Platform Device (Null)

## 1. 概述
纯 INF 空驱动（无 `.sys` 二进制文件），用于接管小米平板 5 Pro ACPI 表中未使用的 SM8250 参考硬件节点（共 45 个硬件 ID），使设备管理器保持整洁无未知设备感叹号。

## 2. 硬件拓扑
| 硬件 ID | 所属类别 / 说明 |
|---|---|
| `ACPI\QCOM2507`、`ACPI\QCOM2508`、`ACPI\QCOM250E`、`ACPI\VEN_QCOM&DEV_2509&SUBSYS_MTP08250&REV_0002` | 高通 QUP/总线与平台占位设备 |
| `ACPI\QCOM2513`、`ACPI\QCOM2514`、`ACPI\QCOM2518` (`\D`, `\E`, `\14`)、`ACPI\QCOM251B` | PMIC / SPMI / ADC / GPIO 子系统占位节点 |
| `ACPI\QCOM2531`、`ACPI\QCOM2535` (`\1B`) | 高通子系统/外设控制器占位 |
| `ACPI\QCOM254C`、`ACPI\QCOM254E`、`ACPI\QCOM2550` | 相机 / ISP 相关 ACPI 占位（Windows 无 SM8250 CAMSS 驱动） |
| `ACPI\QCOM255A`、`ACPI\QCOM255C` (`\0`, `\1`)、`ACPI\QCOM255D` (`\0`, `\1`)、`ACPI\QCOM255E` (`\64`)、`ACPI\QCOM255F` (`\1`, `\2&...`) | 多媒体 / 视频编解码 / 相机子设备 |
| `ACPI\QCOM2561`、`ACPI\QCOM2562` (`\0`, `\1`, `\2`)、`ACPI\QCOM2563`、`ACPI\QCOM2565` (`\0`, `\1`)、`ACPI\QCOM2567`、`ACPI\QCOM2569` (`\0`, `\1`)、`ACPI\QCOM256D` | 安全 / 生物识别 / 子系统占位节点 |
| `ACPI\QCOM2572`、`ACPI\QCOM2576`、`ACPI\QCOM2577`、`ACPI\QCOM257F` | 连接 / 杂项平台子节点 |
| `ACPI\QCOM2581`、`ACPI\QCOM2583`、`ACPI\VEN_QCOM&DEV_258C&SUBSYS_MTP08250&REV_0002` | 电源 / 充电 / 平台杂项占位 |
| `ACPI\QCOM259B` (`\0`, `\1`)、`ACPI\QCOM259D` | 外设 / 传感器辅助节点 |
| `ACPI\QCOM25A1`、`ACPI\QCOM25A7`、`ACPI\QCOM25A8`、`ACPI\QCOM25AA`、`ACPI\QCOM25AE` | 高通杂项总线/子系统占位 |
| `ACPI\QCOM25CF`、`ACPI\QCOM25D2`、`ACPI\QCOMFFFF` (`\8`, `\12`) | 高通虚拟/未定义占位节点 |
| `ACPI\FSA04480` | FSA4480 Type-C 模拟音频切换芯片（当前平板音频走数字 CS35L41） |
| `ACPI\NTTS3652` | 旧版 NT36523 触控 ACPI 占位（实际触控已由 `elish-touch` SPI 驱动接管） |
| `ACPI\SSDE` | 高通诊断 / 子系统枚举节点 |

## 3. 实现原理
通过 INF `AddService = , 0x00000002` 注册空服务驱动，告知 Windows PnP 管理器这些占位设备无需加载内核模块即可就绪。

## 4. 日志路径与调试方法
- 安装后可在设备管理器查看是否还有未知设备，或执行：
  ```powershell
  Get-PnpDevice -Status Error | Format-Table FriendlyName, InstanceId, Problem
  ```

## 5. 已知问题与注意事项
- 如后续新增某类未适配硬件的独立驱动，只需将该硬件 ID 从 `elish-null.inf` 中移除并安装新驱动即可。

## 6. 在源码目录编译并签名
```powershell
cd C:\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-null; msbuild elish-null.vcxproj /p:Configuration=Release /p:Platform=ARM64 /p:EnableInf2cat=true; signtool sign /fd SHA256 /n "WDKTestCert Administrator" ARM64\Release\elish-null\elish-null.cat
```

## 7. 平板端远程安装示例
```powershell
pnputil /add-driver "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-null\ARM64\Release\elish-null\elish-null.inf" /install
```

## 后续如果有真实驱动了如何处理？

因为本包只是把未使用的设备绑定到空驱动，**不会破坏硬件本身**，后续任意设备有了新驱动都可以按以下任一方式替换：

1. **直接安装新驱动（最简单）**：
   新驱动的 INF 拥有真实服务与更高权重时，直接运行 `pnputil /add-driver <新驱动.inf> /install` 或在设备管理器右键该设备 →「更新驱动程序」→「浏览我的电脑以查找驱动程序」即可直接覆盖接管。
2. **仅卸载指定设备的 Null 绑定**：
   在设备管理器右键对应设备 →「卸载设备」（或运行 `pnputil /remove-device <InstanceId>`），然后安装新驱动。
3. **从 `elish-null.inf` 中移除该硬件 ID**：
   用记事本打开 `elish-null.inf`，删掉对应的 `ACPI\QCOMxxxx` 行，重新生成 `.cat` 并签名，再卸载旧的 `oem*.inf`（`pnputil /delete-driver oemXX.inf /uninstall /force`）后重装即可。

- 已补充屏蔽 `ACPI\QCOM257D` 与 `ACPI\QCOM2582`（`Qualcomm(R) USB Type-C Device`），隐藏设备管理器黄色感叹号并防止失效的 `qcpmictcc8250` 干扰 `PM8150B` Type-C DRP 检测。
