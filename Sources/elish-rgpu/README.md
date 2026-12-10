# 17_elish-rgpu — Adreno 650 WDDM 2.0 渲染与显示驱动

基于 WDDM 2.0 内核驱动（`elishrgpu.sys`）与 Mesa Turnip/Zink/d3d10umd 用户态栈，改造为**不影响 `01_elish-pep/qcpep.sys`** 的完全解耦架构。

## 项目架构与性能优化

1. **完全解耦高通 PEP**：
   - 将原 `pep/src` 中的 `gmu_boot`、`gmu_fw`、`gmu_hfi`、`gpu_smmu`、`gpu_cp` 以及 CX/时钟/Zap 鉴权直接整合进 `elishrgpu.sys`（`gpu_bringup.c`），保留 `01_elish-pep/qcpep.sys`，确保音频、传感器、Wi-Fi、蓝牙与 USB Host 全部正常工作。
2. **消除 2 分钟 + 16.5 秒启动延迟**：
   - 移除原 PEP 2 分钟延迟线程和 `GmuRunMonitor` 中累计 16.5 秒的调试轮询等待，由 `elishrgpu.sys` 在后台线程一次完成初始化（< 100 ms）并直接交接 Ring/Scratch/Root 指针，无需轮询 `TTBR0`。
3. **Windows 11 24H2 (Build 26100+) 稳定性修复**：
   - 移除 `elishgpu.c` 中硬编码读取 `dxgkrnl` 22621 内部 FDO 扩展偏移（`DeviceHandle + 0x40` -> `+0xA84`/`+0xF50`）的危险代码，避免在 26100+ 上蓝屏。
   - 默认关闭后台定时写盘日志（`\SystemRoot\elish-gpu-kmd.log`），改为 `DbgPrintEx` 输出（可通过注册表 `DebugLog = 1` 按需开启）。
   - `gpu_smmu.c` 启动阶段即配置 `TCR2.PASIZE = 1`（36-bit PA），避免 8 GB/12 GB 内存机型 32-bit 截断。
4. **运行期性能优化**：
   - `EgHwRun` 缓存 `LastRoot[1..3]`，同一进程连续提交不再重复执行 `TLBIALL + TLBSYNC`。
   - 将每次提交的 CPU 忙等自旋从 12 ms（`480 * 25 us`）缩短为 500 us 微自旋后让出时间片，减少大渲染帧时的 CPU 核心空耗。

## 当前进度与已知问题

- **内核态（KMD）已打通**：`elishrgpu.sys` 可稳定完成 CX/GX 上电、GMU 启动、SMMU 页表切换、`a650_zap` 鉴权及 WDDM 2.0 Render-Only (`DisplayEnable = 0`) 渲染提交。
- **用户态（UMD）与显示管线待解决项**：
  1. `DisplayEnable = 1` 时，由于 UEFI GOP `Microsoft Basic Display Driver` 与 `elishrgpu` 共享 `0x9C000000` 帧缓冲且 Windows 默认扩展双屏，会导致屏幕闪烁；
  2. 切换为单屏（仅 `elishrgpu`）后，`dwm.exe` 在 `dcomp -> d2d1 -> d3d11 -> elishumd_arm64.dll` 路径发生 `0xc00000fd` 栈溢出（崩溃点 `elishumd_arm64.dll+0xb787c` 为 `__chkstk` 的 `ldr xzr, [x17]`；反汇编显示 `d3d10umd::Shader_tgsi_translate_ex` 占 94 KB、Zink `zstate` 分配占 106.8 KB、Turnip `used_attachments` 占 84.8 KB 栈帧），需要自建 Mesa/d3d10umd 编译环境将大栈结构体改为堆分配后继续推进。

## 默认安全模式

- 安装后默认开启 **Render-Only（仅渲染加速，`DisplayEnable = 0`）**，屏幕输出继续由 Microsoft Basic Display Adapter 负责，避免切管线异常导致黑屏。
- 可通过 `Platform\Extensions\Scripts\elish-gpu.ps1 display-on` 开启 DWM 桌面显示加速并重启生效；遇到异常时可执行 `display-off` 立即回退。

## 依赖二进制文件目录清单

因 GitHub 仓库不托管预编译大体积二进制，`Platform\Drivers\17_elish-rgpu\` 下需自行放置如下文件（详见 `Platform\Drivers\17_elish-rgpu\README.md`）：

| 子目录 | 目标部署路径 | 包含文件 | 用途 |
|---|---|---|---|
| `fw/` | `C:\Windows\System32\drivers\` | `a650_gmu.bin`, `a650_sqe.fw`, `a650_zap.elf` | Adreno 650 GMU/SQE/Zap 固件 |
| `umd/` | `C:\Windows\System32\` | `elishumd.dll`, `elishumd_arm64.dll`, `elishumd_x64.dll` | D3D10/11 UMD 门控与 Mesa Turnip/Zink 实现 |
| `vk/` | `C:\elish\vk\` (+ `vulkan-1.dll` -> `System32`) | `elish_icd.json`, `libz-1.dll`, `vulkan-1.dll`, `vulkan_freedreno.dll`, `vulkaninfo.exe` | ARM64 Vulkan Turnip ICD |
| `vk64/` | `C:\elish\vk64\` | `elish_icd_x64.json`, `libz-1.dll`, `vulkan-1.dll`, `vulkan_freedreno.dll` | x64/ARM64EC Vulkan Turnip ICD |
