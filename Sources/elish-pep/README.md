# elish-pep (`qcpep.sys` / `qcpep8250.inf`)

## 上游源码说明

本驱动直接采用开源 **QualcommPEP** 项目的 SM8250 (`QcPep8250`) 移植版：

- **上游仓库**：<https://github.com/nishant713/woa-pipa-v2/tree/main/pep/QualcommPEP>
- **绑定设备**：`ACPI\QCOM2519`（`\_SB.PEP0`，依赖 `DSDT.aml` 中 `make_elish_k.py --qpep-crs` 注入的 RSC DRV2 `0x18220000` 与 AOP MSGRAM `0x0C300000`）
- **服务名称**：`qcpep_8480`（`StartType = 0` Boot-Start，`LoadOrderGroup = Base`）

## 为什么仓库内保留预编译包

QualcommPEP 完整源码工程体积较大（数百个头文件与库文件），且本项目暂无需对其做定制修改。为保持仓库精简，现仅在 `Platform\Drivers\01_elish-pep\` 中提供预编译二进制驱动包（`qcpep.sys`、`qcpep8250.inf`、`qcpep.cat`）。

每次运行 `Install\build-all.ps1` 时，脚本会自动保留 `Platform\Drivers\01_elish-pep\`，并使用你本地的测试证书重新签名 `qcpep.sys` 及重新生成/签名 `qcpep.cat`。如需自行从源码重新编译，请从上述上游仓库拉取后编译 `QcPep8250.sln`（ARM64 Release）。
