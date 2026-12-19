#!/usr/bin/env python3
"""apply_elish_turnip_v2.py - Elish Adreno 650 Turnip Vulkan ICD overlay patcher.

Applies the self-contained Elish integration to a clean Mesa 26.2.7 source tree:
  - copies the MSM Escape / GEM / BO / Syncobj ABI headers from the Elish KMD;
  - adds the TOPAZGPU Escape query path and per-feature safe defaults (SYSMEM and
    NOUBWC unless GMEM/UBWC are independently enabled for Elish validation);
  - sets the Windows Adreno 650 subgroup-size compatibility default.

The MatePad archive references an external Adreno650-UMD-Mesa script that is not
included in the supplied source set. This patcher intentionally does not claim or
attempt to import that missing persistent shader-cache implementation; Mesa's
native cache implementation remains unchanged.
"""
import pathlib
import shutil
import sys


def replace_once(path: pathlib.Path, old: str, new: str, label: str) -> None:
    if not path.is_file():
        raise SystemExit(f"FAIL: missing file {path} ({label})")
    text = path.read_text(encoding="utf-8")
    if new in text:
        print(f"[already] {label}")
        return
    if old not in text:
        raise SystemExit(f"FAIL: anchor not found in {path} for: {label}")
    count = text.count(old)
    if count != 1:
        raise SystemExit(f"FAIL: anchor matched {count} times in {path} for: {label}")
    path.write_text(text.replace(old, new, 1), encoding="utf-8")
    print(f"[OK] {label}")


def main() -> None:
    if len(sys.argv) < 3:
        raise SystemExit("Usage: apply_elish_turnip_v2.py <mesa_root> <elish_gpu_root>")
    root = pathlib.Path(sys.argv[1]).resolve()
    v2 = pathlib.Path(sys.argv[2]).resolve()

    # 1. Copy verified Phase 1 KMD ABI headers into src/freedreno/vulkan/
    vk_dir = root / "src/freedreno/vulkan"
    for hdr in ("elish_escape.h", "msm_drm_k.h"):
        shutil.copy2(v2 / "kmd/wddm" / hdr, vk_dir / hdr)
        print(f"[OK] copied {hdr} -> {vk_dir}")

    # The MatePad script extracts a persistent-cache implementation from a missing
    # ref/Adreno650-UMD-Mesa/apply_turnip_27.py. That external reference was not shipped;
    # this Elish port deliberately leaves Mesa's cache policy unchanged instead of
    # executing an unbundled script or silently producing a partial patch.

    # 2. Patch tu_knl_wddm.cc to integrate TOPAZGPU Escape ABI and granular A650 flags
    knl_cc = vk_dir / "tu_knl_wddm.cc"
    replace_once(
        knl_cc,
        '#include "elish_abi.h"\n',
        '#include "elish_abi.h"\n'
        '#include "elish_escape.h"\n'
        '#include "msm_drm_k.h"\n',
        "tu_knl_wddm.cc: include elish_escape.h and msm_drm_k.h",
    )

    elish_esc_helper = """/* ---- Elish GPU v2 Phase 2: TOPAZGPU_ESC_MAGIC ('TGPU') KMD query ---- */
static bool
wddm_elish_escape(D3DKMT_HANDLE adapter, unsigned nr, void *payload, unsigned sz)
{
   struct topazgpu_escape esc = {};
   esc.magic = TOPAZGPU_ESC_MAGIC;
   esc.nr = nr;
   esc.size = sz;
   esc.ret = -999;
   if (payload && sz > 0 && sz <= TOPAZGPU_ESC_MAX_DATA)
      memcpy(esc.data, payload, sz);

   D3DKMT_ESCAPE req = {};
   req.hAdapter = adapter;
   req.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
   req.pPrivateDriverData = &esc;
   req.PrivateDriverDataSize = sizeof(esc);
   if (!WDDM_OK(D3DKMTEscape(&req)) || esc.ret != 0)
      return false;

   if (payload && sz > 0 && sz <= TOPAZGPU_ESC_MAX_DATA)
      memcpy(payload, esc.data, sz);
   return true;
}

static bool
wddm_elish_get_param(D3DKMT_HANDLE adapter, __u32 param, uint64_t *out_val)
{
   struct drm_msm_param p = {};
   p.pipe = MSM_PIPE_3D0;
   p.param = param;
   if (!wddm_elish_escape(adapter, DRM_COMMAND_BASE + DRM_MSM_GET_PARAM, &p, sizeof(p)))
      return false;
   *out_val = (uint64_t)p.value;
   return true;
}

VkResult
tu_knl_wddm_load(struct tu_instance *instance)"""

    replace_once(
        knl_cc,
        "VkResult\ntu_knl_wddm_load(struct tu_instance *instance)",
        elish_esc_helper,
        "tu_knl_wddm.cc: add TOPAZGPU_ESC_MAGIC escape helpers",
    )

    old_init_block = """   /* First version: no GMEM (the KMD/PEP does not program UCHE_GMEM_RANGE) and no UBWC
    * (the NC_MODE bank registers are not set); ELISH_TU_FULL=1 lifts both. */
   if (!debug_get_bool_option("ELISH_TU_FULL", false)) {
      tu_env.start_debug |= TU_DEBUG_SYSMEM | TU_DEBUG_NOUBWC;
      tu_env.debug.fetch_or(TU_DEBUG_SYSMEM | TU_DEBUG_NOUBWC, std::memory_order_acq_rel);
   }

   device->instance = instance;
   device->wddm = pw;
   device->master_fd = -1;
   device->local_fd = -1;
   device->kgsl_dma_fd = -1;
   snprintf(device->fd_path, ARRAY_SIZE(device->fd_path), "wddm");

   device->dev_id.gpu_id = 650;
   device->dev_id.chip_id = pw->info.chip_id ? pw->info.chip_id : 0x06050002u;
   device->gmem_size = debug_get_num_option("TU_GMEM", pw->info.gmem_size ? pw->info.gmem_size
                                                                           : 0x100000);
   device->gmem_base = 0x100000;"""

    new_init_block = """   /* Elish port: query the KMD's MSM ABI, but keep the existing Elish-safe
    * SYSMEM + NOUBWC defaults. MatePad Phase-5 UCHE/UBWC register programming
    * is not assumed here. Opt in independently with ELISH_TU_GMEM=1 and
    * ELISH_TU_UBWC=1 after Elish readback + stress validation. */
   device->instance = instance;
   device->wddm = pw;
   device->master_fd = -1;
   device->local_fd = -1;
   device->kgsl_dma_fd = -1;
   snprintf(device->fd_path, ARRAY_SIZE(device->fd_path), "wddm");

   uint64_t q_gpu_id = 650, q_chip_id = pw->info.chip_id ? pw->info.chip_id : ELISH_A650_CHIP_ID;
   uint64_t q_gmem_sz = pw->info.gmem_size ? pw->info.gmem_size : ELISH_A650_GMEM_SIZE;
   uint64_t q_hbb = ELISH_A650_HIGHEST_BANK_BIT, q_swizzle = ELISH_A650_UBWC_SWIZZLE;
   uint64_t q_macrotile = ELISH_A650_MACROTILE_MODE;
   bool kmd_has_gmem_ubwc = false;
   struct topazgpu_version elish_ver = {};
   if (wddm_elish_escape(pw->adapter, TOPAZGPU_NR_VERSION, &elish_ver, sizeof(elish_ver))) {
      elish_ver.name[sizeof(elish_ver.name) - 1] = '\\0';
      kmd_has_gmem_ubwc = (elish_ver.major > 2) ||
                          (elish_ver.major == 2 && (elish_ver.minor > 0 || elish_ver.patch >= 3));
      el_trace("load: elishgpu v2 escape active: %d.%d.%d (%s) gmem_ubwc=%d",
               elish_ver.major, elish_ver.minor, elish_ver.patch, elish_ver.name,
               kmd_has_gmem_ubwc ? 1 : 0);
      wddm_elish_get_param(pw->adapter, MSM_PARAM_GPU_ID, &q_gpu_id);
      wddm_elish_get_param(pw->adapter, MSM_PARAM_CHIP_ID, &q_chip_id);
      wddm_elish_get_param(pw->adapter, MSM_PARAM_GMEM_SIZE, &q_gmem_sz);
      wddm_elish_get_param(pw->adapter, MSM_PARAM_HIGHEST_BANK_BIT, &q_hbb);
      wddm_elish_get_param(pw->adapter, MSM_PARAM_UBWC_SWIZZLE, &q_swizzle);
      wddm_elish_get_param(pw->adapter, MSM_PARAM_MACROTILE_MODE, &q_macrotile);
   }

   const bool safe_mode = debug_get_bool_option("ELISH_TU_SAFE", false);
   const bool enable_gmem = !safe_mode && debug_get_bool_option("ELISH_TU_GMEM", false);
   const bool enable_ubwc = !safe_mode && debug_get_bool_option("ELISH_TU_UBWC", false);
   uint64_t elish_flags = 0;
   /* Elish: both features are opt-in independently until the actual tablet is validated. */
   if (!enable_gmem)
      elish_flags |= TU_DEBUG_SYSMEM;
   if (!enable_ubwc)
      elish_flags |= TU_DEBUG_NOUBWC;
   if (elish_flags) {
      tu_env.start_debug |= elish_flags;
      tu_env.debug.fetch_or(elish_flags, std::memory_order_acq_rel);
   }

   device->dev_id.gpu_id = (uint32_t)q_gpu_id;
   device->dev_id.chip_id = q_chip_id;
   device->gmem_size = debug_get_num_option("TU_GMEM", (uint64_t)q_gmem_sz);
   /* Keep the current Elish WDDM backend GMEM base (0x00100000). */
   device->gmem_base = debug_get_num_option("TU_GMEM_BASE", ELISH_A650_GMEM_BASE);"""

    replace_once(
        knl_cc,
        old_init_block,
        new_init_block,
        "tu_knl_wddm.cc: query elishgpu v2 escape params & granular GMEM/UBWC toggles",
    )

    replace_once(
        knl_cc,
        "   device->ubwc_config.highest_bank_bit = 16;\n"
        "   device->ubwc_config.bank_swizzle_levels = 0x6;\n"
        "   device->ubwc_config.macrotile_mode = FDL_MACROTILE_4_CHANNEL;\n",
        "   device->ubwc_config.highest_bank_bit = (uint32_t)q_hbb;\n"
        "   device->ubwc_config.bank_swizzle_levels = (uint32_t)q_swizzle;\n"
        "   device->ubwc_config.macrotile_mode = q_macrotile ? FDL_MACROTILE_4_CHANNEL : FDL_MACROTILE_INVALID;\n",
        "tu_knl_wddm.cc: populate UBWC 3.0 config dynamically from elishgpu.sys",
    )

    # Zink/WGL is intentionally not part of this D3D11 DXVK deployment; no OpenGL
    # backend binary was supplied in the MatePad archive, so it is not built/registered.

    # 3. Default tu_restrict_subgroup_size_64=True on Windows Adreno 650:
    #    Every Windows Vulkan driver (NVIDIA 32, AMD 32/64, Intel <=32, Qualcomm
    #    proprietary Adreno 64) exposes subgroupSize <= 64 and
    #    maxComputeWorkGroupInvocations <= 1024. Turnip's default 128-lane
    #    subgroupSize / 2048-invocation limit causes compute validation failures
    #    and corruption in desktop/Windows Vulkan workloads assuming <=64
    #    (e.g. Geekbench 6 Face Detection & Feature Matching, No Man's Sky).
    #    Still overridable via tu_restrict_subgroup_size_64=false if needed.
    drirc_py = vk_dir / "tu_drirc_gen.py"
    replace_once(
        drirc_py,
        '        B("tu_restrict_subgroup_size_64", False,\n',
        '        B("tu_restrict_subgroup_size_64", True,\n',
        "tu_drirc_gen.py: default tu_restrict_subgroup_size_64=True for Windows <=64 subgroup compatibility",
    )

    print("ALL_ELISH_TURNIP_PATCHES_APPLIED_OK")


if __name__ == "__main__":
    main()
