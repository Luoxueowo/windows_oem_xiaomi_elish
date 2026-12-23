# elish-venus — Venus（IRIS2 / HFI v6xx）硬件视频解码驱动（ARM64 / WDM）

小米平板 5 Pro（elish, SM8250-AC）的 **Venus 硬件视频解码** IP 的内核态驱动。

## 用户态接口（QcomIris 契约）

内核态导出 `\\Device\\QcomIris`（并建 `\\DosDevices\\QcomIris`、`\\DosDevices\\WinQcomIris`），
用户态通过 `win_iris_ioctl.h` 通信：

| IOCTL | 作用 |
|---|---|
| `IOCTL_QCOMIRIS_OPEN` | 打开解码会话，返回 `WIN_IRIS_INFO` |
| `IOCTL_QCOMIRIS_CLOSE` | 关闭会话 |
| `IOCTL_QCOMIRIS_DECODE` | 提交一帧码流，返回解码结果 |

这套契约与 Qualcomm Iris/QcomIris UMD 一致，**D3D11VA 解码器可以直接复用**。

## 固件位置

固件由本项目放在 `Platform\Extensions\Firmware\System32_drivers\elish-gpu\`
（`venus.mdt`、`venus.b00`..`venus.b19`、`venus.mbn`），安装后落在
`C:\Windows\System32\drivers\elish-gpu\`。驱动从
`\\SystemRoot\\System32\drivers\elish-gpu\venus.mdt` 读取

## 日志

`\\SystemRoot\\elish-venus.log`（追加写）。开机自检、时钟、HFI 握手、固件加载过程都在里面。

## 4K 硬解：为什么 Android/Linux 能做，Windows 目前不能

### 现象

1080p 正常（Venus 日志能看到真实 `FBD#... err=0` 出帧）；
**4K 会话直接失败**：

```
[dec] internal bufs: scratch=50331648 scratch1=100663296 persist1=2097152 (fw-reported)
[dec] VenusAllocDma(50331648, type=6) window 0 failed
[dec] VenusAllocDma(50331648, type=6) window 1 failed
[dec] VenusAllocDma(50331648, type=6) window 2 failed
[dec] VenusAllocDma(50331648, type=6, cached=0) FAILED
[dec] scratch buffer (50331648 bytes) registration failed
```

注意 `fw-reported`：**这 48 MiB / 96 MiB 是固件自己上报的真实需求**
（`HFI_PROPERTY_CONFIG_BUFFER_REQUIREMENTS` → `s->req[]`），不是本驱动的猜测。
4K 还要额外的 DPB（20 × ~12.4 MiB ≈ 249 MiB）。

### 根因：stage-2 BYPASS ⇒ 必须物理连续

本驱动的 Venus SMMU 走 **stage-2 BYPASS**（stage-1 被旁路，见
`elishvenus.c` 的 `SMMU_S2CR_TYPE_BYPASS` / `SMMU_CBAR_S1_S2_BYPASS`），
于是**固件看到的地址就是物理地址**，没有 IOVA 翻译，
一个 buffer **不可能由不连续的物理页拼出来**。
`MmAllocateContiguousMemorySpecifyCache()` 在 6 GB 平板上拿不到 48 MiB 连续块
（0x26000000..0xD8FFFFFF 这段被碎片化），会话就中止，片子回退软解。

### Android / Linux 为什么没这个问题

* Android 与 Linux 的 Venus 走 **V4L2 stateful M2M + DMA-BUF**
  （Linux 侧是 `qcom-va-driver-venus`，Android 侧是 `msm_drv_video`）；
* buffer 由 `dma_alloc_coherent` 分配，**物理页可以是不连续的**，
  再经 **SMMU stage-1 翻译**把 IOVA 映射到这组物理页，固件只认 IOVA；
* 所以 4K 的 48 MiB scratch、96 MiB scratch1 和 ~249 MiB DPB 都能用非连续页拼出来。

**结论：Android/Linux 能播 4K 的关键不是「有更多内存」，而是「用了 stage-1 IOMMU」。**

### 已做的两步

1. **UEFI 预留一块连续区**（`Mu-Silicium/.../MemoryMapLib.c`，f680）：
   ```
   {"Venus Reserved", 0x95000000, 0x03000000, ...}   /* 48 MiB */
   ```
   选这块的依据：官方 `Resources/DTBs/elish.dtb` 的 `/reserved-memory` 里
   **根本没有 Venus carve-out**（只有 HYP/AOP/QTEE/TZ/SLPI/ADSP/SPSS/CDSP/
   fastrpc/ramoops）—— 这正是 Android 不需要预留的原因；而 0x95000000..0x98062000
   是真机 KMD 日志 `fbmap: OS physical ranges` 里**固件与 UEFI 都没占**的最大连续空洞。
   本驱动新增 `VenusReservedAlloc()`：优先从这块预留区切大块（≥4 MiB），
   并用 `MmGetPhysicalMemoryRanges()` 校验该区间**确实不在 OS RAM 里**
   ——UEFI 没重新刷时自动退回普通分配器，绝不会踩 Windows 的页。
2. **剩余缺口**：48 MiB 预留区只够 4K 的 **scratch**；
   **scratch1（96 MiB）与 DPB（249 MiB）仍拿不到**，
   而且 UEFI 侧也腾不出来（DXE heap 已经用到 0x9B008000，显示 carve-out 由
   平台描述固定在 0x9C000000）。
   **真正的解法是实现 SMMU stage-1 翻译**（把 `gpu_smmu.c` 里 GPU 已经跑通的
   stage-1 代码复用到 Venus 的 SMR/context bank），让固件用 IOVA。

## 还没做完的部分（下一步）

1. **SMMU stage-1 翻译**：给 Venus 开一个独立的 SMR + context bank，
   把 DMA buffer 改成「任意物理页 + IOVA」，从而支持 4K 与非连续内存。
2. **UEFI 重新编译并刷 `boot_a`**：`Venus Reserved` 只有在 UEFI 重新刷过之后
   才真正从 Windows 内存里消失。

## 相关

- 硬件资料：`Mu-Silicium/Resources/DTBs/elish.dtb`、`Mu-Silicium/Resources/BOOT.XF.3.2-00304-SM8250-2`
- SMC 调用：`elish_smc.asm`（与 `Sources/elish-rgpu/smc.asm` 同源，导出 `ElishSmc`）
