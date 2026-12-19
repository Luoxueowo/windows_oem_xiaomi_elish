# Platform\Drivers — 驱动输出与安装目录（按依赖优先级 01–17 排序）

本目录用于存放编译并签名完成后的所有小米平板 5 Pro 原生驱动包，以及已内置专属调频固件的 `03_WLAN_QCA6390` 预编译无线网卡驱动（每个驱动一个独立子目录，严格按 `{0~}_` 安装优先级排序）。

## 自动生成方式

请在装有 ARM64 WDK/SDK、VS/LLVM-MinGW、Python/Meson/Ninja、Git、glslang 和 MSYS2 原生 Windows 工具的 x86_64 Windows 11 编译机并已安装 `WDKTestCert Administrator` 测试证书的 x86_64 Windows 11 编译机上运行：

```powershell
cd D:\windows_oem_xiaomi_elish\Install
.\build-all.ps1
```

运行成功后，本目录会生成或保留 16 个驱动包目录及测试证书。`03_WLAN_QCA6390` 为预编译包；`16_elish-rgpu` 使用专用构建脚本。`-BuildMesa` 默认在 Windows 原生环境重建全部六个 DXVK/Turnip 用户态 DLL；可用 `-MesaComponents DXVK` 或 `-MesaComponents Turnip` 单独重建对应三架构组件，并保留另一组件的 DLL/ICD 与构建缓存。Mesa Turnip 仍复用已打补丁的 `mesa\mesa-26.2.7` 源码树，不会删除或重新解压；日常只需修改 `Sources\elish-rgpu\mesa\umd-mesa-26.2.7` overlay。若完整用户态 payload 已存在且不添加 `-BuildMesa`，则复用现有产物。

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

### 驱动目录清单（01–16 安装优先顺序）
1. `01_elish-pep\` — 高通 SM8250 平台电源管理 (`QcPep8250`)
2. `02_elish-pwr\` — QCA6390 电源/蓝牙 HCI + PCIe0 SMMU + 电池子设备总线
3. `03_WLAN_QCA6390\` — QCA6390 PCIe Wi-Fi 驱动（**已内置小米平板 5 Pro 专属调频固件 `bdwlan.elf` 等**，依赖 `01_elish-pep` 与 `02_elish-pwr`）
4. `04_elish-batt\` — PM8150B 电池电量计与 SMB5 快充
5. `05_elish-backlight\` — KTZ8866 屏幕背光与电源键短按息屏/亮屏/`Win+L` 锁屏联动（支持 `\\.\ElishBacklight` 动态调光）
6. `06_elish-touch\` — NT36523 250Hz 触控屏
7. `07_elish-keyboard\` — 官方磁吸键盘下层过滤驱动
8. `08_elish-audio\` — ADSP + 8× CS35L41 + WCD9380 扬声器与麦克风音频驱动
9. `09_elish-sensors\` — SLPI + FastRPC + QMI + VHF HID 传感器中枢
10. `10_elish-gps\` — 北斗/GPS 虚拟串口 (`ROOT\ELISH_GPS`)
11. `11_elish-otg\` — USB-C 自动热插拔检测与 5V OTG 反向供电内核服务（支持手动调试）
12. `12_elish-torch\` — 后置闪光灯/手电筒驱动 (`ROOT\ELISH_TORCH`，PM8150L SPMI)
13. `13_elish-usb-inbox\` — USB Hub/存储/HID/RNDIS/NCM 收件箱驱动绑定（含 `elishusb\`、`elishhid\`、`elishnet\` 三个独立 `.inf`/`.cat` 子目录）
14. `14_elish-null\` — 占位空驱动（消除设备管理器未用节点感叹号）
15. `15_elish-rtc\` — PM8150 硬件 RTC 开机自动校时与偏移学习服务 (`elish-rtc.sys`)
16. `16_elish-rgpu\` — Adreno 650 WDDM KMD + DXVK D3D11 UMD + Turnip Vulkan ICD + Elish 固件（默认 Render-Only；构建方式见 `Sources\elish-rgpu\README.md`）

---

## 已知问题与使用注意事项

1. **显示与息屏 / 锁屏（`05_elish-backlight` / UEFI `SimpleFB` / `16_elish-rgpu`）**
   - 默认显示管线使用 UEFI `SimpleFB`（`Microsoft Basic Display Driver`），缺少完整 MIPI DSI 唤醒重初始化能力。一旦系统自动进入息屏/现代待机（`GUID_CONSOLE_DISPLAY_STATE = 0`）或工作 PC 远程桌面（RDP）接管并断开，屏幕会无法唤醒（只能重启恢复）。
   - `16_elish-rgpu` 安装后默认采用 `DisplayEnable = 0`（Render-Only 仅渲染加速），通过 `elish-gpu.ps1 display-on` 开启 WDDM 桌面接管, 目前仍处于调试阶段（6G内存版本存在闪屏或黑屏现象）。
   - **建议配置**：关闭系统自动息屏与睡眠超时（`powercfg /change monitor-timeout-ac 0`、`monitor-timeout-dc 0`、`standby-timeout-ac 0`、`standby-timeout-dc 0`），设置-电源和电池-电源按钮控件中全部设置为`不执行任何操作`，日常统一通过**短按物理电源键**触发 `elishbl.sys` 内核态息屏 + `Win+L` 锁屏，再按秒亮解锁。
2. **音频与内置麦克风（`08_elish-audio`）**
   - 依赖 `C:\Windows\System32\drivers\` 下完整的 `adsp.*` 固件（`adsp.mdt` / `adsp.b00..bXX`）。
   - 开机阶段 ADSP 与 `qcpep`/`qcsmmu` 初始化存在时序依赖，驱动已改为后台异步初始化（不阻塞开机/设备管理器转圈）并内置最多 4 轮完整冷启动重试，且每次播放/录音前自动复检 SMMU Bypass；若个别开机仍遇 `Code 10` 无声，可在设备管理器禁用再启用一次声卡恢复。
3. **传感器（`09_elish-sensors`）**
   - 依赖 `slpi.*` 固件；提供加速度计、陀螺仪、磁力计与环境光传感器（自动旋转与自动亮度需实现GPU后自动实现）。
4. **蓝牙与 Wi-Fi（`02_elish-pwr` + `03_WLAN_QCA6390`）**
   - 需确保 `C:\Windows\System32\drivers\` 下存在 `htbtfw20.tlv`、`htnv20.bin` 与 `bdwlan.elf`。
   - **固定 Wi-Fi MAC**：因本机无 Qualcomm DPP `WLAN.PROVISION` 分区，原厂 `qcwlan6800sc81.sys` 在回退分支会硬编码生成 `02:03:7F:<随机3字节>`。本仓库已将 `qcwlan6800sc81.sys` 中的随机读取指令替换为固定常量（永久固定为 `02-03-7F-01-15-00`），并由 `Install\build-all.ps1` 自动重签 `.sys` 与 `.cat`；同时建议在系统 WLAN 设置中关闭「随机硬件地址」。
5. **USB-C / OTG 自动供电（`11_elish-otg` + `13_elish-usb-inbox`）**
   - `elish-otg` 已改为开机自启并默认开启**全自动热插拔检测**：内核态每 250 ms 检测 PM8150B `TYPEC_MISC_STATUS` 与 `USBIN`，接入普通 OTG 外设时自动开启 5V 升压，拔出或接入外部充电器时立即关闭 5V（防倒灌互锁）。如需手动接管测试，可使用 `Platform\Extensions\Scripts\elish-otg.ps1`（`status`/`auto`/`manual`/`on`/`off`）。
6. **北斗 / GPS（`10_elish-gps`）与后置手电筒（`12_elish-torch`）**
   - GPS 默认处于关闭省电状态，需通过 `elish-gps.ps1` 按需开启串口输出；手电筒通过 `elish-torch.ps1` 控制开关与亮度。
7. **测试签名与硬件 RTC 时间校验（`ElishTestDriverCert.cer` + `15_elish-rtc`）**
   - 全部自研驱动使用测试证书签名，需开启 Windows 测试模式（`bcdedit /set testsigning on`）并导入 `ElishTestDriverCert.cer`。
   - `15_elish-rtc` 已在内核态实现读取 `PM8150` 硬件 RTC 并在开机时自动校准 UTC 时间。首次全新装机、尚未学习 `RtcOffset` 前若系统时间早于证书生效日期，请先联网同步时间一次，驱动会自动记住偏移量并在后续断网重启时自动校时。
8. **Android A/B 槽位重启回退（`boot_a` / `fastboot`）**
   - 高通 ABL 会在每次引导 `successful_boot = 0` 的槽位时扣减 `tries_remaining`（约 7 次后回退到另一槽位或进入 `fastboot`）。在 Windows 成功进入桌面后，以管理员身份运行 `Platform\Extensions\Scripts\elish-ab-slot.ps1 -MarkSuccessful` 即可将当前活动槽位永久标记为 `successful_boot = 1`（重新刷写 `boot` 镜像后需再执行一次）。
