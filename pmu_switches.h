/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef PMU_SWITCHES_H
#define PMU_SWITCHES_H
#include "pmuio.h"

/* The switches of a G4 Mac: dc alone, without a length byte, and one byte back, as the
 * machine's own firmware does it. 1 = lid closed, 4 = adapter connected, 8 = power button
 * down. -1 = no answer. */
static int pmu_switches(void)
{
    uint8 ier, r = 0;
    int ok;

    IExec->Disable();
    ier = pmu_setup();
    ok = send_byte(0xdc) && recv_byte(&r);
    pmu_done(ier);
    IExec->Enable();
    return ok ? r : -1;
}
#endif
