# Install\tools — 装机辅助工具说明

- `startnet.cmd`：Windows PE 驱动、固件自动注入脚本。
- `auto_elish.cmd`：Windows PE 驱动、固件自动注入脚本。
- `unattend.xml`：Windows 11 ARM64 无人值守应答文件，用于在 OOBE 阶段自动跳过强制联网检查（BypassNRO）并直接启用本地 `Administrator` 账户进入桌面，避免首次开机因无网卡驱动卡在联网界面。

使用方式：将 `unattend.xml` 复制到刚部署好镜像的平板 Windows 分区 **`C:\Windows\Panther\unattend.xml`**。
