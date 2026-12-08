# elish-audio — Xiaomi Pad 5 Pro Audio (8-Speaker + Built-in Mic)

## 1. 概述
小米平板 5 Pro 配备了 8 颗 Cirrus Logic `CS35L41` 数字功放（上下左右四组各双声道，共 8 颗）以及 `WCD9380` SoundWire 音频编解码器（内置双麦克风）。本驱动在 Windows 11 ARM64 上独立完成 Qualcomm ADSP 子系统拉起、GLINK/APR 音频通道建立、MI2S2 播放接口与 8 颗 CS35L41 功放初始化，以及 LPASS `TXMACRO` / `SWR2` / `WCD9380` 录音链路配置，向上暴露标准 Windows WaveRT 播放与录音端点。

## 2. 硬件拓扑
- **ACPI 节点**：`ACPI\ELIS0005`
- **DSP 子系统**：Qualcomm ADSP（PAS ID `0x1`，内存加载基址 `0x8BB00000`，大小 `0x2500000`）
- **通信总线**：SMEM (`0x80900000`) + IPCC (`0x00408000`) + GLINK (`apr_audio_svc`)
- **播放链路**：`QUATERNARY_MI2S` / `MI2S2` (`48 kHz / 16-bit / 2-ch` I2S) -> 8× Cirrus Logic `CS35L41`（QUP I2C 总线 `0x40`~`0x43`，对应 `brh`/`blh`/`brl`/`bll`/`trh`/`tlh`/`tll`/`trl`）
- **录音链路**：`WCD9380`（`ADC4`/`ADC1`，SoundWire `SWR2` TX `0x03230000`，`DP1`/`DP2` 两段式 Bank Switch）-> `TXMACRO` (`0x03220000`，`DEC0`/`DEC1` `SWR_MIC`) -> ADSP `TX_CODEC_DMA_TX_3` (`0xB037`，`48 kHz / 16-bit`)
- **固件依赖**（`C:\Windows\System32\drivers\elish-audio\`）：
  - `adsp.mdt`、`adsp.b00`~`adsp.b18`、`adspr.jsn`、`adspua.jsn`
  - `cs35l41-dsp1-spk-prot.wmfw` 及 8 颗功放对应的 `.bin` 校准文件

## 3. 实现原理
1. **ADSP 启动与冷启动快速自愈**：通过 ARM64 `SMC #0` 调用 `PAS_INIT_IMAGE (0x201)`、`PAS_MEM_SETUP (0x202)`、`PAS_AUTH_AND_RESET (0x205)` 完成签名校验与复位释放。若启动前检测到 SMP2P 残留 `DSP_READY` 状态会先执行 `PAS_SHUTDOWN` 清场，并支持最多 2 次冷启动自动重试，避免首次开机或冷重启后 `AFE I2S cfg TIMEOUT`。
2. **GLINK / APR 建链与 SMMU 旁路**：在 SMEM 共享内存分区建立 `apr_audio_svc` 通道，配置 LPASS SMMU SID (`0x1801`) 旁路并向 ADSP 申请 `LPASS` 时钟与电源投票。
3. **8× CS35L41 快速初始化**：读取每颗功放的 OTP map，加载保护固件与调音参数，配置 `ASPRX1 -> DAC` 直通播放通路（`Analog=20 DRE=1`）。
4. **WCD9380 + SWR2 + TXMACRO 录音初始化**：复位 `GPIO 32` 唤醒 `WCD9380`，配置 `LDO`/`BIAS`/`MICBIAS`、`TXFE` 偏置（`0x3140/0x3141`）与 `HPF_INIT` 脉冲，执行 SoundWire Bank 1 -> Prepare -> Bank 0 切换并打开 `TX_CODEC_DMA_TX_3 (0xB037)` 采集通道。
5. **WaveRT 接口**：注册 PortCls WaveRT + Topology 迷你端口驱动，同时提供播放与麦克风录音端点。

## 4. 日志路径与调试方法
- **内核日志**：通过 `DebugView`（开启 *Capture Kernel*）直接输出（关键字：`adsp:`、`cs35l41:`、`sound:`、`mic-probe:`、`mic:`、`wavert:`）。默认构建（`ELISH_DEBUG_LOG 0`）仅在初始化阶段输出关键状态日志，不输出运行时逐帧采样日志。
- **验证命令**：
  ```powershell
  Get-PnpDevice -Class MEDIA | Format-Table FriendlyName, Status, InstanceId
  ```

## 5. 注意事项
- **清理旧版计划任务**：若此前运行过旧版安装脚本创建了 `ElishAudioFix` 计划任务，建议手动删除以避免开机重复重启声卡：
  ```powershell
  Unregister-ScheduledTask -TaskName "ElishAudioFix" -Confirm:$false
  ```

## 6. 在源码目录编译并签名
```powershell
cd C:\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-audio; msbuild elish-audio.vcxproj /p:Configuration=Release /p:Platform=ARM64 /p:EnableInf2cat=true; Copy-Item ARM64\Release\elish-audio.sys ARM64\Release\elish-audio\ -Force; signtool sign /fd SHA256 /n "WDKTestCert Administrator" ARM64\Release\elish-audio\elish-audio.cat
```

## 7. 平板端远程安装示例
```powershell
pnputil /add-driver "\\tsclient\C\Users\Administrator\Desktop\windows_oem_xiaomi_elish\Sources\elish-audio\ARM64\Release\elish-audio\elish-audio.inf" /install
```
