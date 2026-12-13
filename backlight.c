/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Backlight - show or set the panel backlight level of a PowerBook G4
 * with a Mobility Radeon, on AmigaOS 4.1.
 *
 *   Backlight              print LVDS_GEN_CNTL and the level in it
 *   Backlight LEVEL=n      set the level (0-255)
 *   Backlight RAW=hex      write the whole register (for experiments)
 *
 * The level is a field of the Radeon's LVDS_GEN_CNTL register (0x2d0),
 * bits 8-15, with bit 16 set to enable it; see README for how that was
 * found.
 */
#include <exec/exec.h>
#include <dos/dos.h>
#include <expansion/pci.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/expansion.h>
#include <stdio.h>
#include <stdlib.h>

static const char __attribute__((used)) verstag[] = "$VER: Backlight 1.0 (13.12.2026)";

#define FP_HORZ_STRETCH 0x028c
#define LVDS_GEN_CNTL   0x02d0

static uint32 swap(uint32 v)
{
    return v >> 24 | (v >> 8 & 0xff00) | (v << 8 & 0xff0000) | v << 24;
}

int main(void)
{
    LONG args[2] = { 0, 0 };
    struct RDArgs *rda = IDOS->ReadArgs("LEVEL/K/N,RAW/K", args, NULL);
    struct Library *eb = IExec->OpenLibrary("expansion.library", 50);
    struct PCIIFace *ipci = eb ? (struct PCIIFace *)IExec->GetInterface(eb, "pci", 1, NULL) : NULL;
    struct PCIDevice *dev;
    int rc = 5;

    if (rda && ipci && (dev = ipci->FindDeviceTags(FDT_VendorID, 0x1002, TAG_DONE))) {
        struct PCIResourceRange *r = dev->GetResourceRange(2);
        if (r && r->BaseAddress && r->Size >= 0x1000) {
            volatile uint32 *m = (volatile uint32 *)r->BaseAddress;
            uint32 hs = m[FP_HORZ_STRETCH / 4], lv = m[LVDS_GEN_CNTL / 4], w;
            /* the aperture may run in either byte order: the panel width tells */
            int swapped = !((((hs >> 16 & 0x1ff) + 1) * 8) >= 640 && (((hs >> 16 & 0x1ff) + 1) * 8) <= 2560);
            if (swapped)
                lv = swap(lv);
            printf("LVDS_GEN_CNTL %08lx, level %lu, modulation %s\n", (unsigned long)lv,
                   (unsigned long)(lv >> 8 & 0xff), (lv & 0x10000) ? "on" : "off");
            w = lv;
            if (args[0])
                w = (lv & ~0xff00u) | ((uint32)(*(LONG *)args[0] & 0xff) << 8) | 0x10000;
            if (args[1])
                w = strtoul((char *)args[1], NULL, 16);
            if (w != lv) {
                m[LVDS_GEN_CNTL / 4] = swapped ? swap(w) : w;
                lv = m[LVDS_GEN_CNTL / 4];
                if (swapped)
                    lv = swap(lv);
                printf("wrote %08lx, reads %08lx\n", (unsigned long)w, (unsigned long)lv);
            }
            rc = 0;
        }
        if (r)
            dev->FreeResourceRange(r);
        ipci->FreeDevice(dev);
    }
    if (rc)
        printf("no Radeon register aperture found\n");
    if (ipci)
        IExec->DropInterface((struct Interface *)ipci);
    if (eb)
        IExec->CloseLibrary(eb);
    if (rda)
        IDOS->FreeArgs(rda);
    return rc;
}
