# elish-gpu — Xiaomi Pad 5 Pro Adreno 650 GPU 解耦上电与 Zap/GMU 验证驱动

## 1. 概述
- 通过 RPMh (`mx.lvl` / `gfx.lvl`) 与 GCC/GPUCC 寄存器完成 `GPU_CC_CX_GDSCR` 上电；
- 开启 `GPU_CC_CX_GMU_CLK`（200 MHz）及 GPU SMMU 时钟并校验 `0x03DA0000` (`sCR0` / `IDR0`)；
- 写入 `FAL_INTF` / `FALNEXT_INTF` 与 `GMU_GENERAL_7`；
- 通过 SCM (`PAS_INIT_IMAGE` / `PAS_MEM_SETUP` / `PAS_AUTH_AND_RESET` / `SET_REMOTE_STATE`, PAS ID `13`) 加载并鉴权 `a650_zap.mdt` + `a650_zap.b00..`。

## 2. 固件依赖
请从平板原厂 `vendor/firmware` 提取 `a650_zap.mdt` 及 `a650_zap.b00`~`a650_zap.b02`（或完整分段），放到：
`C:\Windows\System32\drivers\elish-gpu\a650_zap.*`

## 3. 测试命令（平板端）
```powershell
powershell -ExecutionPolicy Bypass -File "C:\...\Platform\Extensions\Scripts\elish-gpu.ps1" status
powershell -ExecutionPolicy Bypass -File "C:\...\Platform\Extensions\Scripts\elish-gpu.ps1" auth
```
