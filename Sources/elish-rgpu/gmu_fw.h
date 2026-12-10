// elish: see gmu_fw.c.
#pragma once

typedef enum _GMU_FW_WHERE {
    GmuFwItcm,      // GMU instruction memory, Offset is the byte offset in it
    GmuFwDtcm,      // GMU data memory, same
    GmuFwMemory     // memory the GMU reaches at Offset through its own mapping
} GMU_FW_WHERE;

typedef struct _GMU_FW_BLOCK {
    ULONG Address;          // address as the image states it
    ULONG Size;             // bytes of data
    const UCHAR *Data;      // points into the image
    GMU_FW_WHERE Where;
    ULONG Offset;
} GMU_FW_BLOCK;

typedef VOID (*GMU_FW_VISIT)(PVOID Context, const GMU_FW_BLOCK *Block);

BOOLEAN GmuFwWalk(const UCHAR *Image, ULONG Length, GMU_FW_VISIT Visit, PVOID Context);
