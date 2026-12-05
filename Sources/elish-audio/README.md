# elish-audio — Xiaomi Pad 5 Pro 8-Speaker Audio

## 1. 概述
小米平板 5 Pro 配备了 8 颗 Cirrus Logic CS35L41 数字功放（上下左右四组各双声道，共 8 颗）。本驱动在 Windows 11 ARM64 上独立完成 Qualcomm ADSP 子系统拉起、GLINK/APR 音频通道建立、MI2S2 数字音频接口配置以及 8 颗 CS35L41 功放初始化，并向上暴露标准 Windows WaveRT 音频播放端点。

## 2. 硬件拓扑
- **ACPI 节点**：`ACPI\ELIS0005`
- **DSP 子系统**：Qualcomm ADSP（PAS ID `0x1`，内存加载基址 `0x8BB00000`，大小 `0x2500000`）
- **通信总线**：SMEM (`0x80900000`) + IPCC (`0x00408000`) + GLINK (`apr_audio_svc`)
- **音频接口**：`QUATERNARY_MI2S` / `MI2S2` (`48 kHz / 16-bit / 2-ch` I2S)
- **功放阵列**：8× Cirrus Logic `CS35L41` 挂载在 QUP I2C 总线上（I2C 地址 `0x40`~`0x43` 分布于两条 I2C 总线，分别对应 `brh`/`blh`/`brl`/`bll`/`trh`/`tlh`/`tll`/`trl`）
- **固件依赖**（`C:\Windows\System32\drivers\elish-audio\`）：
  - `adsp.mdt`、`adsp.b00`~`adsp.b18`、`adspr.jsn`、`adspua.jsn`
  - `cs35l41-dsp1-spk-prot.wmfw` 及 8 颗功放对应的 `.bin` 校准文件

## 3. 实现原理
1. **ADSP 启动**：通过 ARM64 `SMC #0` 调用 `PAS_INIT_IMAGE (0x201)`、`PAS_MEM_SETUP (0x202)`、`PAS_AUTH_AND_RESET (0x205)` 完成签名校验与复位释放，并通过 RPMh/QMP 等待 ADSP 进入 `DSP_READY` 状态。
2. **GLINK / APR 建链**：在 SMEM 共享内存分区中与 ADSP 建立 `apr_audio_svc` 通道，开启 `LPASS` 电源投票与 `MI2S2` MCLK/SCLK。
3. **8× CS35L41 初始化**：读取每颗功放的 OTP map，加载保护固件与调音参数，配置 `ASPRX1 -> DAC` 直通播放通路。
4. **WaveRT 接口**：注册 PortCls WaveRT + Topology 迷你端口驱动，通过 DMA 环形缓冲区向 ADSP AFE 周期性提交 PCM 音频帧。

## 4. 日志路径与调试方法
- **内核日志**：通过 `DebugView`（开启 *Capture Kernel*）直接输出（无前缀限制，关键字：`adsp:`、`cs35l41:`、`sound:`、`wavert:`）。
- **验证命令**：
  ```powershell
  Get-PnpDevice -Class MEDIA | Format-Table FriendlyName, Status, InstanceId
  ```

## 5. 已知问题与注意事项
- **冷启动无声问题**：部分冷启动场景下，ADSP 或 CS35L41 在首次开机时可能尚未完全就绪；通过执行 `Platform\Extensions\Scripts\install-audio-fix-task.ps1` 注册 `SYSTEM` 权限的 `ElishAudioFix` 登录后后台静默重启设备节点任务（`pnputil /restart-device ACPI\ELIS0005\0`）即可自动恢复，且无命令行弹窗。
- **麦克风未启用**：当前仅包含 8 扬声器外放；内置 `VA_MACRO` DMIC 麦克风因 `AFE START` 返回 `ADSP_ENOTREADY` 暂未包含。

## 6. 在源码目录编译并签名
```powershell
cd C:\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-audio; msbuild elish-audio.vcxproj /p:Configuration=Release /p:Platform=ARM64 /p:EnableInf2cat=true; Copy-Item ARM64\Release\elish-audio.sys ARM64\Release\elish-audio\ -Force; signtool sign /fd SHA256 /n "WDKTestCert Administrator" ARM64\Release\elish-audio\elish-audio.cat
```

## 7. 平板端远程安装示例
```powershell
pnputil /add-driver "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-audio\ARM64\Release\elish-audio\elish-audio.inf" /install
```
