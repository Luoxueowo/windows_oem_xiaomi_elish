/*
 * elish W3: Windows stand-in for tu_cs_breadcrumbs.cc (which streams breadcrumbs over a
 * UDP socket for GPU hang debugging; TU_BREADCRUMBS_ENABLED is 0 by default anyway).
 * SPDX-License-Identifier: MIT
 */

#include "tu_cs.h"
#include "tu_device.h"

void
tu_breadcrumbs_init(struct tu_device *device)
{
   device->breadcrumbs_ctx = NULL;
}

void
tu_breadcrumbs_finish(struct tu_device *device)
{
   (void) device;
}

void
tu_cs_emit_sync_breadcrumb(struct tu_cs *cs, uint8_t opcode, uint16_t cnt)
{
   (void) cs;
   (void) opcode;
   (void) cnt;
}
