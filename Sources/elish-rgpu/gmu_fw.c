// elish: parser for the Adreno 650 GMU firmware image (a650_gmu.bin), after Linux v6.6
// a6xx_gmu_fw_load.  The image is a list of blocks {addr, size, type, value} followed by
// size bytes of data.  Blocks with size 0 only describe regions and carry no data.
//
// Destination of a data block, by its address:
//   [0x00000000, 0x4000)            GMU instruction memory (a register window)
//   [0x10004000, 0x10008000)        GMU data memory (a register window)
//   anything else                   memory the GMU reaches through its own mapping
//
// This file only walks the image and reports the blocks; writing them to the hardware
// is the caller's job, so the parser can be checked without touching the device.
#include <ntddk.h>

#include "gmu_fw.h"

#define GMU_ITCM_BASE   0x00000000u
#define GMU_ITCM_SIZE   0x4000u
#define GMU_DTCM_BASE   0x10004000u     // a650 family; other A6xx use 0x00040000
#define GMU_DTCM_SIZE   0x4000u

typedef struct _GMU_FW_BLOCK_HEADER {
    ULONG Address;
    ULONG Size;
    ULONG Type;
    ULONG Value;
} GMU_FW_BLOCK_HEADER;

// Walk Image and call Visit for every block that carries data.  Returns FALSE when the
// image is malformed (a block that runs past the end), in which case nothing is trusted.
BOOLEAN GmuFwWalk(const UCHAR *Image, ULONG Length, GMU_FW_VISIT Visit, PVOID Context)
{
    ULONG offset = 0;

    if (Image == NULL || Visit == NULL) {
        return FALSE;
    }
    while (offset + sizeof(GMU_FW_BLOCK_HEADER) <= Length) {
        GMU_FW_BLOCK_HEADER header;
        GMU_FW_BLOCK block;

        RtlCopyMemory(&header, Image + offset, sizeof(header));
        offset += sizeof(header);
        if (header.Size > Length - offset) {
            return FALSE;
        }
        if (header.Size != 0) {
            block.Address = header.Address;
            block.Size = header.Size;
            block.Data = Image + offset;
            if (header.Address - GMU_ITCM_BASE < GMU_ITCM_SIZE &&
                header.Size <= GMU_ITCM_SIZE - (header.Address - GMU_ITCM_BASE)) {
                block.Where = GmuFwItcm;
                block.Offset = header.Address - GMU_ITCM_BASE;
            } else if (header.Address - GMU_DTCM_BASE < GMU_DTCM_SIZE &&
                       header.Size <= GMU_DTCM_SIZE - (header.Address - GMU_DTCM_BASE)) {
                block.Where = GmuFwDtcm;
                block.Offset = header.Address - GMU_DTCM_BASE;
            } else {
                block.Where = GmuFwMemory;
                block.Offset = header.Address;
            }
            Visit(Context, &block);
        }
        offset += header.Size;
    }
    return offset == Length;
}
