#!/usr/bin/env python3
"""
ELISH-PAD5PRO (SM8250 / Adreno 650) incremental DXVK UMD patch.
Applied on top of apply_dxvk_a650_base.py.

1. Adreno 650 (A6xx gen3) supports Vulkan 1.3 + storageBuffer16BitAccess + shaderInt8,
   but does NOT support hardware storageBuffer8BitAccess (props.storage_8bit = false,
   added in A6xx gen4 / A660+). DXVK & dxbc-spirv never emit StorageBuffer8BitAccess
   in any shader, so making storageBuffer8BitAccess optional enables full DXVK D3D11
   on Turnip Adreno 650.
2. In DXVK_BUILD_UMD mode, WDDM DXGI (a650_dxgi.c) handles presentation directly;
   DXVK never creates a Vulkan swapchain, so VK_KHR_swapchain is optional (allows
   running on headless WDDM Turnip ICDs without WSI).
"""
import pathlib
import sys

PATCHES = [
    (
        "ENABLE_FEATURE(vk12, storageBuffer8BitAccess, true),",
        "ENABLE_FEATURE(vk12, storageBuffer8BitAccess, false), /* A650: props.storage_8bit=false */",
    ),
    (
        "ENABLE_EXT(khrSwapchain, true),",
        "ENABLE_EXT(khrSwapchain, false), /* DXVK_BUILD_UMD uses WDDM DXGI Present */",
    ),
]

def main():
    if len(sys.argv) != 2:
        print(f"Usage: {sys.argv[0]} <dxvk-umd-path>", file=sys.stderr)
        sys.exit(1)
    p = pathlib.Path(sys.argv[1]) / "src" / "dxvk" / "dxvk_device_info.cpp"
    text = p.read_text(encoding="utf-8")
    changed = False
    for old, new in PATCHES:
        if new in text:
            continue
        if old not in text:
            print(f"ERROR: expected pattern not found in {p}: {old}", file=sys.stderr)
            sys.exit(1)
        text = text.replace(old, new, 1)
        changed = True
    if changed:
        p.write_text(text, encoding="utf-8")
        print("DXVK Adreno 650 patches applied cleanly.")
    else:
        print("DXVK Adreno 650 patches already applied.")

if __name__ == "__main__":
    main()
