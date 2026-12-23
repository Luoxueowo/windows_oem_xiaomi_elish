# elish-rgpu：Adreno 650 DXVK D3D11 + Turnip + WDDM KMD

实现路径：

```text
D3D11 应用
  └─ elish_d3d11umd*.dll       DXVK WDDM D3D11 UMD
       └─ vulkan_freedreno*.dll   Mesa 26.2.7 / Turnip Vulkan ICD
            └─ elishrgpu.sys      WDDM KMD：MSM Escape / BO / Syncobj
                 └─ Elish GPU 硬件层：gpu_boot / GMU-HFI / CP / SMMU
```


当前为开发阶段移植包：默认 `DisplayEnable=0`，先只验证 GPU 渲染、命令提交、同步和恢复，不把它当成已完成的桌面显示驱动。

## 目录结构

```text
Sources/elish-rgpu/
├── build.ps1                     # MSVC ARM64：编译 elishrgpu.sys
├── build-mesa.ps1                # Windows 原生：可全量或按 Turnip/DXVK 组件构建
├── scripts/test_gpu_host.ps1     # 可选手动运行的 Windows clang 主机 ABI 测试
├── kmd/wddm/                     # WDDM / MSM Escape / BO / Syncobj ABI
├── kmd/tests/                    # MSM ABI 主机/设备测试源
├── umd-dxvk/                     # DXVK D3D11 UMD 移植层、Makefile、补丁器和许可证
├── turnip-overlay/               # Mesa Turnip WDDM 传输层补丁及测试源
├── mesa/umd-mesa-26.2.7/         # Freedreno/Turnip 所需 Elish overlay
├── gpu_boot.c                    # Elish 硬件启动路径
├── gmu_*.c                       # Elish GMU 固件/HFI/运行策略
├── gpu_cp.c / gpu_smmu.c         # Elish CP 和 SMMU
└── smc.asm                       # Elish SMC 辅助路径
```

## Elish 硬件参数基线

以下参数由 Elish 当前 KMD/Turnip ABI 与本项目原有硬件实现提供；

| 参数 | Elish 值 | 说明 |
|---|---:|---|
| GPU | Adreno 650 / SM8250 | GPU ID `650` |
| Chip ID | `0x06050002` | 沿用现有 Elish A650 标识 |
| GMEM 大小 | `0x00100000`（1 MiB） | 沿用 Elish Turnip 配置 |
| GMEM base | `0x00100000` | 保留已有 Elish WDDM/Turnip 值 |
| 当前频率上限 | `525000000 Hz` | 对应 Elish `gmu_hfi.c` OPP index 5|
| UBWC swizzle | `0x6` | 仅作为 ABI 查询参数；默认不启用 UBWC surface |
| Highest bank bit | `16` | 当前 Elish 配置值 |
| GPU VA | `0x40000000` + `0xC0000000` | Elish 现有 39-bit/映射布局中的可用区间 |
| 默认特性 | SYSMEM + NOUBWC | GMEM、UBWC 分别作为实验开关，不默认启用 |

## 功能模块实现实验项

已实现的主要部分：

- WDDM KMD v2 中的 MSM Escape、GEM/BO、共享 BO、Syncobj/timeline 同步和 `TOPAZGPU_ALLOC` 解析。
- Turnip WDDM winsys 对接新 Escape ABI，按 KMD 查询 GPU/GMEM/UBWC 信息，并维持独立的安全默认策略。
- DXVK D3D11 UMD，调用 Turnip Vulkan ICD；ARM64、x64、x86 三种架构均有独立 DLL 和 ICD 清单。
- KMD 硬件启动部分继续使用 Elish 原有代码。不启动额外 DCVS 工作线程、不新增 HFI/RPMh 投票；频率查询值固定为当前 Elish 525 MHz OPP。标准 GDI 共享面由 CPU Lock2 + staging copy 兜底，不启用 GDI/ESTD 的任意外部 GPU VA 导入。

## 驱动包结构与安装逻辑

`Platform\Drivers\16_elish-rgpu` 是 GPU KMD、A650 固件、DXVK D3D11 UMD、Turnip Vulkan ICD 与 manifest 的唯一最终输出目录。

完整包的目录布局：

```text
16_elish-rgpu\
├── elishrgpu.inf / elishrgpu.sys / elishrgpu.cat
├── a650_gmu.bin / a650_sqe.fw / a650_zap.elf
├── system32\
│   ├── elish_d3d11umd.dll             # ARM64 D3D11 UMD
│   ├── elish_d3d11umd_x64.dll         # x64-on-ARM64 D3D11 UMD
│   ├── vulkan_freedreno.dll           # ARM64 Turnip ICD
│   ├── vulkan_freedreno_x64.dll       # x64 Turnip ICD
│   ├── freedreno_icd.aarch64.json     # ARM64 ICD manifest
│   └── freedreno_icd.x64.json         # x64 ICD manifest
└── syswow64\
    ├── elish_d3d11umd_x86.dll         # x86 D3D11 UMD
    ├── vulkan_freedreno_x86.dll       # x86 Turnip ICD
    └── freedreno_icd.x86.json         # x86 ICD manifest
```

`System32` 放 64 位目标（本机 ARM64 和 x64 仿真），`SysWOW64` 只放 x86 32 位 DLL；这不是漏包。Windows 的 WOW64 文件系统重定向将 x86 进程访问 `System32` 的请求导向 `SysWOW64`。Vulkan ICD manifest 中 `library_path` 可以是相对路径，按 JSON manifest 所在目录解析，因此 `".\\vulkan_freedreno_x64.dll"` 表示与 JSON 同目录的 x64 ICD，不需要绝对路径。

`elishrgpu.inf` 仅把 `elishrgpu.sys` 交给 DriverStore，并将三份 Elish A650 固件放入 `%SystemRoot%\System32\drivers\elish-gpu`；六个用户态 DLL 和三份 ICD JSON 由 `Install\install-all.ps1` 在 INF 成功暂存后复制到 `System32` / `SysWOW64` 并注册。INF/CAT 本身不会把所有 DXVK/Turnip DLL 当作 KMD 文件装入 DriverStore。

`GPU_BUILD_INFO.txt` 是构建审计信息，不属于驱动包；它保存在 `Sources\elish-rgpu\out\build-info\GPU_BUILD_INFO.txt`。构建入口会把旧包内同名文件迁移到本地构建目录并删除，不参与 INF/CAT、驱动预检或安装。选择性首次构建时的 `GPU_PACKAGE_INCOMPLETE.txt` 只是临时拦截标记，完整 DXVK/Turnip payload 生成后会移除，也不能安装。

## 亮度与自动旋转的边界

- 原生 Windows WDDM `DXGK_BRIGHTNESS_INTERFACE`、`kmd\wddm\elishgpu.c`，其亮度曲线在 `kmd\wddm\elish_brightness.h`。KMD 只通过 `ElishBacklight` 调用独立 `05_elish-backlight` / `elishbl.sys` 的 IOCTL；不直接访问 KTZ8866 I2C/SPB。该 QueryInterface 仅在 `DisplayEnable=1`、KMD 实际接管显示时提供，因此默认 Render-Only 模式下 Windows 设置里的原生亮度滑块不保证出现。无论 GPU 显示接管是否开启，`Platform\Extensions\Scripts\elish-brightness.ps1` 仍可直接控制 `\.\ElishBacklight`。
- 自动旋转不是 GPU KMD 单独完成的。`09_elish-sensors` 通过 SLPI/FastRPC/QMI 将加速度计数据经 VHF 暴露为 Windows HID Sensor；KMD 只声明 VidPN 旋转能力。

## 构建（Windows）

GPU 用户态和 KMD 全部在 x64 Windows 11 工作机上构建。`build-mesa.ps1` 使用 Windows 原生 PowerShell、Python、Meson、Ninja、Windows 版 llvm-mingw；DXVK 上游 Makefile 通过 MSYS2 提供的原生 Windows `make.exe` / `sh.exe` 和基础 Unix 命令执行。

### Windows 构建依赖

| 工具 | 用途 | 安装/配置要求 |
|---|---|---|
| Visual Studio Build Tools | 编译 ARM64 KMD `elishrgpu.sys` | 安装 MSVC C++ ARM64 build tools、MSVC x64 host tools；当前 `build.ps1` 默认查找 VS 18 `BuildTools` 下的 `cl.exe`、`link.exe`、`armasm64.exe`，若安装在其他 VS 根目录需调整 `-VsMsvcRoot` 默认值。 |
| Windows 11 SDK + WDK | KMD 编译/链接、WDDM 公共头文件、INF 校验和签名 | 安装与当前项目匹配的 WDK；`Include\10.0.x\um`、`shared`、`km` 完整，并含 `d3dkmthk.h`、`d3dkmdt.h`、`d3dukmdt.h`。还需 `InfVerif.exe`、`Inf2Cat.exe`、`signtool.exe`。 |
| Python 3.11 或更新的 Python 3 | Meson、Mesa 代码生成器、DXVK patcher 和主机回归测试 | 安装 python.org x64 发行版；执行 `py -3 -m pip install --upgrade meson ninja mako pyyaml packaging ply`。建议勾选 Python 安装器的 PATH 选项；若未加入 PATH，构建脚本会尝试通过 `py.exe -3` 定位解释器，也可用 `-PythonExe` 指定完整路径。脚本会自动加入 Python 全局/用户 `Scripts` 目录。 |
| Git for Windows | 递归浅克隆 DXVK `umd` 分支、初始化 submodule 并记录 commit | 安装 `git.exe` 并加入 PATH；首次 DXVK 构建需访问 GitHub 主仓库和各 submodule。 |
| llvm-mingw（Windows x86_64 主机发行包） | 为 ARM64、x64、x86 目标交叉编译 Mesa/Turnip 与 DXVK | 解压到无特殊字符的目录，例如 `D:\Tools\llvm-mingw`；`bin` 中必须包含三套 `*-w64-mingw32-clang.exe`、`clang++.exe`、`windres.exe`，以及 `llvm-ar.exe`、`llvm-strip.exe`。不是 Linux 版 llvm-mingw。 |
| glslang Windows binary | Mesa/DXVK GLSL/SPIR-V shader 生成 | 安装 LunarG Vulkan SDK（或独立 Windows glslang binary），提供可执行 `-V` 与 `--target-env vulkan1.3` 参数的 Windows glslang 工具；默认沿用原项目路径 `D:\Tools\glslang\bin\glslang.exe`，也可指定 `%VULKAN_SDK%\Bin\glslangValidator.exe`。 |
| MSYS2（Windows 原生程序） | DXVK GNU Makefile 使用 make/sh/head/cp/mkdir/rm/cygpath；Turnip 的 Mesa Freedreno XML 白名单检查使用 awk/sed | 推荐安装到默认 `C:\msys64`。打开 MSYS2 MSYS 终端执行 `pacman -Syu`，按提示完成更新并关闭终端；重新打开后执行 `pacman -S --needed make bash coreutils sed gawk`（DXVK-only 实际只需要 make/bash/coreutils；Turnip 还需要 sed/gawk）。MSYS2 只提供 Windows 主机上的 `.exe` 工具；不启动 WSL/Ubuntu，也不需要 Linux 虚拟机。 |
| Windows `tar.exe` | 首次解压 Mesa `.tar.xz` 源码包 | 仅当 `mesa\mesa-26.2.7` 源码树缺失或显式重置时需要；调用 `%SystemRoot%\System32\tar.exe`，不会解析 PATH。已有源码树的日常构建不调用 tar。下载由 PowerShell `Invoke-WebRequest` 完成。 |

Python 模块安装示例（管理员 PowerShell 或当前用户 PowerShell 均可；可使用 pip 用户级安装）：

```powershell
pip install --upgrade meson ninja mako pyyaml packaging ply
```

建议把项目放在本地 NTFS 磁盘的常规路径（例如 `D:\WOA\windows_oem_xiaomi_elish`），不要把构建树放到 OneDrive/网络盘。工具路径可在调用时传参，不要求固定安装在示例目录。

### 一键构建

```powershell
# 在 Windows x64 工作机的管理员 PowerShell 中执行：默认同时重建 Turnip + DXVK
.\Install\build-all.ps1 -Only elish-rgpu -BuildMesa

# 只重建 DXVK D3D11 UMD（三架构），保留现有 Turnip DLL/ICD
.\Install\build-all.ps1 -Only elish-rgpu -BuildMesa -MesaComponents DXVK

# 只重建 Mesa Turnip Vulkan ICD（三架构），保留现有 DXVK DLL
.\Install\build-all.ps1 -Only elish-rgpu -BuildMesa -MesaComponents Turnip

# 只编译 ARM64 elish_d3d11umd.dll；不编译 KMD，不签名/生成 INF/CAT，不重建 Turnip/x64/x86
.\Install\build-all.ps1 -Only elish-rgpu -BuildMesa -MesaComponents DXVK -OnlyDxvkDll elish_d3d11umd.dll

# 只安装此 ARM64 UMD 到 %SystemRoot%\System32；不触碰 KMD、INF、CAT、Turnip 或其他架构 DLL
.\Install\install-all.ps1 -OnlyD3D11Umd

# 完成构建/签名后，在平板管理员 PowerShell 安装
.\Install\install-all.ps1
```

单独构建用户态组件（直接调用 GPU 构建脚本时使用 `-Components`）：

```powershell
# 默认 All：Turnip + DXVK 全量构建
.\Sources\elish-rgpu\build-mesa.ps1 -Components All

# 仅 DXVK D3D11 UMD（三架构）
.\Sources\elish-rgpu\build-mesa.ps1 -Components DXVK

# 仅 Turnip Vulkan ICD（三架构）
.\Sources\elish-rgpu\build-mesa.ps1 -Components Turnip
```

参数说明：

- `-LlvmBin`：Windows 版 llvm-mingw `bin` 目录；也可设置环境变量 `ELISH_LLVM_MINGW_BIN`。 `Install\build-all.ps1` 使用 Hashtable 命名参数转发，避免将 `-Components` 当作路径参数；构建日志会注明 llvm-mingw 路径来源。总入口也支持 `-LlvmBin 'D:\Tools\llvm-mingw\bin'` 显式覆盖。
- `-GlslangExe`：Windows `glslangValidator.exe` 路径；也可设置 `ELISH_GLSLANG_EXE`。
- `-Msys2Root`：MSYS2 安装根目录，默认 `C:\msys64`。
- `-WdkIncludeRoot`：Windows Kits Include 根目录，默认 `C:\Program Files (x86)\Windows Kits\10\Include`。
- `-PythonExe`：Python 可执行文件名/完整路径，默认 `python.exe`。
- `-Jobs`：并行编译任务数，默认逻辑处理器数量。
- `-Components All|Turnip|DXVK`：默认 `All`；`Turnip` 只构建三架构 Vulkan ICD，`DXVK` 只构建三架构 D3D11 UMD。未选组件的构建目录和包内 DLL/ICD 保留；若另一个组件尚未生成，当前组件仍可独立编译，但包会标记为不完整并延后 KMD 签名/CAT，补齐另一组件后才可安装。
- `-RunHostTests`：可选手动运行 MSM Escape/BO/Syncobj Windows 主机单元测试；默认不执行重复的审计/回归扫描。

`build-all.ps1 -BuildMesa` 默认重建 DXVK + Turnip 的全部六个用户态 DLL；使用 `-MesaComponents DXVK` 只重建三个 D3D11 UMD，使用 `-MesaComponents Turnip` 只重建三个 Vulkan ICD。也可传入 `-MesaComponents DXVK,Turnip` 显式同时构建两者（与默认 `All` 等价）。选择性重建只清理被选组件的包内 DLL/ICD，保留未选组件的 DLL/ICD 和构建缓存；若未选组件包内文件缺失，脚本先尝试从其现有构建缓存复用；缓存也不存在时仍会完成所选组件和 KMD 编译，并留下 `GPU_PACKAGE_INCOMPLETE.txt`；此时不签名 KMD SYS、不生成 CAT，且安装脚本会拒绝安装。之后补建缺少的组件，所有运行文件齐全时会自动删除标记并完成 SYS 签名/CAT 生成。DXVK-only 不进入 Mesa 源码/overlay/Meson/tar 流程；Turnip-only 不克隆或更新 DXVK。普通构建不会删除或重新解压 Mesa 源码。只有显式使用 `-ForceMesaSource` 才会重置 Mesa/Turnip 源代码和构建缓存。常规 `build-all.ps1 -Only elish-rgpu` 在九个用户态运行文件齐全时复用用户态，仅重建/签名 KMD；`GPU_BUILD_INFO.txt` 只保存在 `Sources\elish-rgpu\out\build-info`，不作为包完整性条件。

首次只想单独构建 DXVK、且 Turnip 缓存也不存在时，可分两次完成：

```powershell
# 先构建 DXVK；若无可复用的 Turnip 缓存，会输出不可安装的部分包
.\Install\build-all.ps1 -Only elish-rgpu -BuildMesa -MesaComponents DXVK

# 再构建 Turnip；自动完成整个包的 KMD 签名和 CAT
.\Install\build-all.ps1 -Only elish-rgpu -BuildMesa -MesaComponents Turnip
```

第一次的部分包只用于保存已编译结果，不要安装；第二次补齐全部九个 UMD/ICD 文件后才会得到可安装包。若未选组件的三架构缓存已经存在，则会自动从缓存恢复到驱动包，不需要再构建它。

### 六个 DLL 的构建与输出位置

| 架构 | DXVK D3D11 UMD | Turnip Vulkan ICD | 输出目录 |
|---|---|---|---|
| ARM64 | `elish_d3d11umd.dll` | `vulkan_freedreno.dll` | `system32` |
| x64 | `elish_d3d11umd_x64.dll` | `vulkan_freedreno_x64.dll` | `system32` |
| x86 | `elish_d3d11umd_x86.dll` | `vulkan_freedreno_x86.dll` | `syswow64` |

Turnip 组件首次缺少 Mesa 26.2.7 源码时，脚本只使用 **Windows 自带的 `%SystemRoot%\System32\tar.exe`** 解压官方源码；首次解压时若系统 tar 不存在则停止，不会回退调用 PATH 中可能被 MSYS2 覆盖的 GNU tar；已有源码树的日常构建不检查也不调用 tar。DXVK-only 构建完全不会解压或修改 Mesa 源码树。首次整理源码时会应用一次性补丁并写入 `mesa\mesa-26.2.7\.elish-source-patchset-v1` 标记：其中将 `check_xml_includes.py` 传给 AWK 的 Windows 反斜杠路径统一成正斜杠，修复 Freedreno XML include allowlist 在 Windows 上误报 20 个受允许头文件的问题；同一补丁集还包含 WDDM Meson 选项和 C11 mutex 适配。标记存在时不重新解压、不重复改写这些上游文件。日常修改只放在 `mesa\umd-mesa-26.2.7`，构建时由 overlay 清单覆盖到源码树；不要直接编辑 `mesa\mesa-26.2.7` 上游源码目录。

只有构建 Turnip 时才从 `mesa\umd-mesa-26.2.7` 覆盖 Elish overlay 并运行 Turnip patcher；overlay manifest 会只清理上次 overlay 管理、但本次已删除的文件，不触碰其余 Mesa 上游源码。DXVK 从 `anonymix007/dxvk` 的 `umd` 分支浅克隆，并递归初始化所有 Git submodule（包括 `subprojects/dxbc-spirv`、Vulkan headers、DirectX headers 与 `libdisplay-info`）。已有 clone 会先同步并更新递归 submodule，再验证 `dxbc_signature.h` 等补丁目标文件存在，随后按顺序应用 `apply_dxvk_a650_base.py` 和 `apply_dxvk_elish_a650.py`；如果子模块未初始化，会给出明确的 `git submodule update --init --recursive` 提示，而不再以无上下文的 `FileNotFoundError` 退出。`out\build-info\GPU_BUILD_INFO.txt` 记录实际 DXVK commit、各组件最后构建时间、Mesa 版本和构建工具路径；该文件仅是本机审计记录，不会进入驱动包。

DXVK 上游仍使用 GNU Makefile，因此构建脚本调用 `C:\msys64\usr\bin\make.exe`，并明确指定 MSYS2 `/usr/bin/sh.exe`；编译器、Meson、Ninja、Python、glslang 和最终 `.dll` 全部是 Windows 可执行文件/Windows PE 产物。**这里不调用 `wsl.exe`，也不执行 Linux 下的 `build_gpu_umds.sh`。**

## 已知问题与使用注意事项

0. **视频硬件解码（`17_elish-venus` + UMD 的 D3D11VA）**
   - Venus 内核驱动（`elish-venus.sys`）已 bring-up 成功，会创建 `\\.\QcomIris` 用户态接口；
     UMD 的 D3D11VA 解码器在探测到该接口后自动启用 H.264 / HEVC / VP9 硬解。
   - **Edge / Chromium 走 D3D11VA 需要关掉 MF 路径**：注册
     `HKCU\Software\Policies\Microsoft\Edge\DisabledFeatures = MediaFoundationClearPlayback`
     （Edge 122 的 H.264 默认走 `Media Foundation H264 解码器 (DXVA VDA)`，
     而 ARM64 Windows 没有注册 MF 硬件解码器 MFT，会直接回落 FFmpeg 软解，
     表现为「CPU 吃满、GPU 空闲、整机卡顿、刷新率掉到 24 fps」）。
     设置后实测 Edge 顶层进程 CPU 下降约 96%。
   - `elish-venus` 服务已设为开机自启（`Start = 0`）：Venus 是按需启动的 PnP 设备，
     若晚于 DWM / Edge 起来，UMD 的探测会失败（UMD 已改为每 2 秒重试，不会永久缓存失败）。
   - **4K 硬解目前不可用**：固件为 4K 要求 48 MiB scratch + 96 MiB scratch1 的**连续**物理内存
     （Venus 使用 SMMU stage-2 BYPASS，物理地址直通，必须连续），6 GB 机型分配不出来。
     需要给 Venus 配 SMMU stage-1 翻译才能解决。

1. **显示与息屏 / 锁屏（`05_elish-backlight` / UEFI `SimpleFB` / `16_elish-rgpu`）**
   - 默认显示管线使用 UEFI `SimpleFB`（`Microsoft Basic Display Driver`），缺少完整 MIPI DSI 唤醒重初始化能力。一旦系统自动进入息屏/现代待机（`GUID_CONSOLE_DISPLAY_STATE = 0`）或工作 PC 远程桌面（RDP）接管并断开，屏幕会无法唤醒（只能重启恢复）。
   - `16_elish-rgpu` 安装后默认采用 `DisplayEnable = 0`（Render-Only 仅渲染加速），通过 `elish-gpu.ps1 display-on` 开启 WDDM 桌面接管, 目前仍处于调试阶段（6G内存版本存在闪屏或黑屏现象）。
   - **建议配置**：关闭系统自动息屏与睡眠超时（`powercfg /change monitor-timeout-ac 0`、`monitor-timeout-dc 0`、`standby-timeout-ac 0`、`standby-timeout-dc 0`），设置-电源和电池-电源按钮控件中全部设置为`不执行任何操作`，日常统一通过**短按物理电源键**触发 `elishbl.sys` 内核态息屏 + `Win+L` 锁屏，再按秒亮解锁。

2. **每帧仍有一���整屏拷贝（零拷贝未完成）**
   - DWM 的 DXGI 交换链 back buffer 带 `D3D10_DDI_BIND_PRESENT` 但**不传 `pPrimaryDesc`**，
     所以 `IsPresentable` 恒为 FALSE，Present 走 `a650_gop_present_primary()` 的
     **CPU 逐像素拷贝 16.38 MB**（UMD 日志里 `ELISH-FB dbg: present bypasses direct path
     presentable=0`）。
   - 这限制了帧率上限（2 个 vsync/帧）。完整方案见 `docs/elish-zero-copy-plan.md`：
     让 DWM 的 back buffer 直接使用帧缓冲的 VkImage，Present 只翻转不拷贝。

## 许可证

DXVK UMD 的许可证为 AGPL-3.0-or-later，相关 `LICENSE` 与 `THIRD_PARTY_LICENSES.md` 随目录保留。上游 DXVK、Triton 与其他组件须遵循各自许可证。
