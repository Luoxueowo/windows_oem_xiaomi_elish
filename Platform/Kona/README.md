# Platform\Kona — 高通 SM8250 (Kona) 平台通用驱动目录

本目录存放高通 **SM8250 (Kona)** 平台的通用预编译驱动，已按依赖优先级 `01_..16_` 排列（安装时 `Install\install-all.ps1` 会按目录序号依次安装）：

- `01_SCM`、`02_GPIO`、`03_SPMI`、`04_ACPI`、`05_BusAccessModule`、`06_GLINK`、`07_GPI`、`08_I2C`
- `09_PMIC_Core`、`10_PMIC_Extension`、`11_PMIC_Apps`、`12_PMIC_GPIO`、`13_VoltageCurrent`、`14_PMIC_TypeC`、`15_TypeCPortManager`、`16_ResetProtection`

## 版权声明

本目录内预编译驱动的版权归各自上游厂商所有：**Qualcomm Technologies, Inc.**、**Xiaomi Corporation** 及对应外设芯片原厂。
