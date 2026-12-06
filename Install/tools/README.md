# Install\tools — 装机辅助工具说明

- `startnet.cmd`：Windows PE 启动入口脚本（复制到 PE `boot.wim` 的 `Windows\System32\startnet.cmd`），检测到 `X:\windows_oem_xiaomi_elish` 时自动调用 `auto_elish.cmd`。
- `auto_elish.cmd`：Windows PE 无人值守注入脚本（复制到 PE `boot.wim` 的 `Windows\System32\auto_elish.cmd`），自动完成：
  1. 在 PE 中加载 `Platform\Kona` 驱动以识别平板存储；
  2. 通过 `elish_ca.reg` 向离线系统的 `SOFTWARE` 配置单元注入测试签名 CA 证书，并注册 `RunOnce` 首次登录自动任务；
  3. 离线注入 `Platform\Kona` + `01_elish-pep` + `13_elish-usb-inbox` + `14_elish-null`（避开 OOBE 阶段外设/过滤驱动引起的早期蓝屏）；
  4. 复制固件到 `Windows\System32\drivers\`、复制 `unattend.xml` 到 `Windows\Panther\unattend.xml`，并将完整 `windows_oem_xiaomi_elish` 项目复制到系统盘根目录；
  5. 修复 ESP 分区 UEFI BCD 并开启 `testsigning`、`nointegritychecks`、`bootlog` 与 `bootstatuspolicy ignoreallfailures`，随后自动重启进入系统初始化。
- `elish_ca.reg`：由 `Install\build-all.ps1` 自动生成的离线注册表文件，供 `auto_elish.cmd` 在无 PowerShell 的 WinPE 中直接导入测试 CA 证书。
- `unattend.xml`：Windows 11 ARM64 无人值守应答文件，用于在 OOBE 阶段自动跳过强制联网检查（`BypassNRO`）并启用本地 `Administrator` 自动进入桌面。
