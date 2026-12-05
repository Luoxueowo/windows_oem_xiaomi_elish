# Platform\Drivers — 驱动输出与安装目录（按依赖优先级 01–13 排序）

本目录用于存放编译并签名完成后的所有小米平板 5 Pro 原生驱动包，以及已内置专属调频固件的 `03_WLAN_QCA6390` 预编译无线网卡驱动（每个驱动一个独立子目录，严格按 `{0~}_` 安装优先级排序）。

## 自动生成方式

请在编译机（已安装 WDK ARM64 与测试证书 `"WDKTestCert Administrator"`）上直接运行：

```powershell
cd C:\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Install
.\build-all.ps1
```

运行成功后，本目录下会自动按安装优先顺序生成/保留以下 13 个驱动目录及测试证书（`03_WLAN_QCA6390` 为预编译专属固件包，`build-all.ps1` 会自动保留不会被覆盖或删除）：

### 签名证书：`ElishTestDriverCert.cer`
- **说明**：`build-all.ps1` 会自动从编译机导出当前驱动签名所使用的 CA / 测试签名证书，保存为 `Platform\Drivers\ElishTestDriverCert.cer`。
- **用途**：在目标平板上安装驱动前将该证书导入到「**受信任的根证书颁发机构 (`LocalMachine\Root`)**」与「**受信任的发布者 (`LocalMachine\TrustedPublisher`)**」，可彻底消除安装第三方测试签名驱动时的**红色安全警告弹窗**。
- **导入方法**：
  - **自动导入**：直接运行 `Install\install-all.ps1` 时，脚本第 0 步会自动检测并静默导入 `ElishTestDriverCert.cer`；
  - **手动导入**（在平板管理员 PowerShell 执行）：
    ```powershell
    certutil -addstore -f Root "ElishTestDriverCert.cer"
    certutil -addstore -f TrustedPublisher "ElishTestDriverCert.cer"
    ```

### 驱动目录清单（01–13 安装优先顺序）
1. `01_elish-pep\` — SM8250 专属 PoFx PEP（EPSS 全核调频 `PepMode=0x1F` + TSENS 温控限频，`StartType=0`）
2. `02_elish-pwr\` — QCA6390 电源/蓝牙 HCI + PCIe0 SMMU + 电池子设备总线
3. `03_WLAN_QCA6390\` — QCA6390 PCIe Wi-Fi 驱动（**已内置小米平板 5 Pro 专属调频固件 `bdwlan.elf` 等**，依赖 `01_elish-pep` 与 `02_elish-pwr`）
4. `04_elish-batt\` — PM8150B 电池电量计
5. `05_elish-backlight\` — KTZ8866 屏幕背光（支持 `\\.\ElishBacklight` 动态调光）
6. `06_elish-touch\` — NT36523 250Hz 触控屏
7. `07_elish-keyboard\` — 官方磁吸键盘下层过滤驱动
8. `08_elish-audio\` — ADSP + 8× CS35L41 音频驱动
9. `09_elish-sensors\` — SLPI + FastRPC + QMI + VHF HID 传感器中枢
10. `10_elish-gps\` — 北斗/GPS 虚拟串口 (`ROOT\ELISH_GPS`)
11. `11_elish-otg\` — USB-C 5V OTG 手动控制内核服务
12. `12_elish-torch\` — 后置闪光灯/手电筒驱动 (`ROOT\ELISH_TORCH`，PM8150L SPMI)
13. `13_elish-usb-inbox\` — USB Hub/存储/HID/RNDIS/NCM 收件箱驱动绑定（含 `elishusb\`、`elishhid\`、`elishnet\` 三个独立 `.inf`/`.cat` 子目录）
14. `14_elish-null\` — 占位空驱动（消除设备管理器未用节点感叹号）
