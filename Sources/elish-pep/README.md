# elish-pep：Elish 专用构建配置与保守化修改

本目录从 QualcommPEP / SM8250 代码树整理出 `elish-pep` 命名的 ARM64 WDK 工程。

## 上游源码说明

本驱动直接采用开源 **QualcommPEP** 项目的 SM8250 (`QcPep8250`) 移植版：

- **上游仓库**：<https://github.com/nishant713/woa-pipa-v2/tree/main/pep/QualcommPEP>
- **绑定设备**：`ACPI\QCOM2519`（`\_SB.PEP0`，依赖 `DSDT.aml` 中 `make_elish_k.py --qpep-crs` 注入的 RSC DRV2 `0x18220000` 与 AOP MSGRAM `0x0C300000`）
- **服务名称**：`qcpep_8480`（`StartType = 0` Boot-Start，`LoadOrderGroup = Base`）

## 本次变更

- 驱动项目改为 `qcpep8250/elish-pep.vcxproj`，输出 `elish-pep.sys`。
- INF 改为 `qcpep8250.inf`，仅匹配 Elish DSDT 中的 `ACPI\QCOM2519` / `\_SB.PEP0`。
- 保留 Qualcomm SM8250 PEP 核心及平台后端代码；不复制上游预编译 SYS。
- `CpuPerformanceEnable=0`、`CpuIdleEnable=0`：暂不启用缺乏 Elish SCMI/CPUCP 证据的 CPU 性能/空闲控制路径。
- `EnableBugcheck=0`：不主动触发 PEP bugcheck。
- 新增 `ELISH_PEP_ENABLE_GPU_FSTATE` 门控。默认情况下，包含 `GPU0` 的 power-action 路径遇到 `POWER_FOOTSWITCH` 或 `POWER_CLOCK` 时直接跳过，不让 PEP F-state 抢先关闭 GPU 电源域/时钟。

## 编译

在安装 ARM64 WDK/SDK 的 Windows x64 工作机或 Windows ARM64 环境中：

```powershell
cd Sources\elish-pep\qcpep8250
msbuild elish-pep.vcxproj /m /p:Configuration=Release /p:Platform=ARM64 /p:EnableInf2cat=false
```

一键构建、嵌入签名及 INF CAT 签名：

```powershell
cd Install
.\build-all.ps1 -Only elish-pep
```

MSBuild 工程的中间输出位置（仅为未打包/未签名的构建产物）：

```text
Sources\elish-pep\ARM64\Release\elish-pep.sys
```

`build-all.ps1` 会从该目录取出 SYS，复制 INF 到最终目录，先签名 SYS，再调用 `Inf2Cat /os:Server10_arm64` 生成 CAT 并签名 CAT；成功打包后会清理 `Sources\elish-pep` 下的 ARM64 中间目录。最终输出位置：

```text
Platform\Drivers\01_elish-pep\qcpep.sys
Platform\Drivers\01_elish-pep\qcpep8250.inf
Platform\Drivers\01_elish-pep\qcpep.cat
```

工程调用 MSBuild 时使用 `/p:EnableInf2cat=false`，所以日志中的 `DrvCat task was skipped as there was no catalog file to process` 是预期行为；CAT 由 `build-all.ps1` 在最终包目录中统一生成。若脚本在 MSBuild 成功后报找不到 SYS，应优先检查 `OutDir` 与实际输出位置，不应把它误判为 C/C++ 编译失败。
