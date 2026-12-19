# Elish Adreno 650 DXVK D3D11 WDDM UMD

本目录是面向 Xiaomi Pad 5 Pro（SM8250 / Adreno 650）的 DXVK D3D11 UMD 实现。源码文件和内部符号统一采用 `a650_*` / `A650*` 前缀；设备包、运行时 DLL 和缓存采用 `elish_*` / `Elish` 命名。

运行路径：`D3D11 应用 → elish_d3d11umd.dll → Mesa Turnip Vulkan ICD → elishrgpu.sys WDDM KMD → Elish Adreno 650`。

Windows 原生构建会递归浅克隆 `anonymix007/dxvk` 的 `umd` 分支（`git clone --recurse-submodules --shallow-submodules`），确保 `subprojects/dxbc-spirv`、Vulkan/DirectX headers 和 `libdisplay-info` 均已检出，然后按顺序执行两个补丁器：

1. `apply_dxvk_a650_base.py`：应用 Elish UMD 桥接所需的 DXVK 基础修改；
2. `apply_dxvk_elish_a650.py`：应用 Elish A650 功能适配，包括 `storageBuffer8BitAccess` 和 `VK_KHR_swapchain` 能力门控。

实际 DXVK commit 会记录在 `..\out\build-info\GPU_BUILD_INFO.txt`。三个输出文件名为 `elish_d3d11umd.dll`、`elish_d3d11umd_x64.dll`、`elish_d3d11umd_x86.dll`；INF 与安装脚本使用完全相同的名称。

构建依赖和 Windows 一键构建入口见上级 `README.md`。


`dxbc_signature.h` 位于 `subprojects/dxbc-spirv` Git submodule 内。若手动克隆主仓库后执行补丁器，必须先在 DXVK 根目录运行 `git submodule update --init --recursive`。构建脚本会自动执行并在补丁前检查文件，缺失时输出明确的初始化提示。
