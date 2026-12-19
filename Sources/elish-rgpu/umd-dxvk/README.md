# Elish Adreno 650 DXVK D3D11 WDDM UMD

This directory contains the Elish A650 DXVK D3D11 UMD implementation for Xiaomi Pad 5 Pro (SM8250 / Adreno 650). Source files and local symbols use the `a650_*` / `A650*` prefix; device package and runtime binaries use the `elish_*` / `Elish` identity.

The runtime path is `D3D11 → elish_d3d11umd.dll → Mesa Turnip Vulkan ICD → elishrgpu.sys WDDM KMD → Elish Adreno 650`.

The Windows-native build shallow-clones the `umd` branch of `anonymix007/dxvk`, then applies two self-contained patchers in order:

1. `apply_dxvk_a650_base.py` applies the baseline DXVK changes required by the Elish UMD bridge.
2. `apply_dxvk_elish_a650.py` applies Elish A650 feature gating (`storageBuffer8BitAccess` and `VK_KHR_swapchain`).

The resolved upstream DXVK commit is recorded in `..\out\build-info\GPU_BUILD_INFO.txt`. The three output names are `elish_d3d11umd.dll`, `elish_d3d11umd_x64.dll`, and `elish_d3d11umd_x86.dll`; the INF and install scripts use the same names.

Build requirements and the one-button Windows build entry are documented in `../README.md`.
