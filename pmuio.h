/*
 * Polled access to the PMU behind the VIA at MacIO + 0x16000, shared by
 * PMU and Battery.  Needs IExec; include after the exec, expansion and
 * PCI headers.  The protocol (bytes through the VIA shift register with
 * the TREQ/TACK handshake, command numbers) follows Linux via-pmu.c.
 * The same file is in the amigaos4-pmu and amigaos4-battery
 * repositories.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef PMUIO_H
#define PMUIO_H

#define MACIO_PHYS  0x80000000u     /* DBAT5 maps it 1:1, user and supervisor */
#define VIA_OFF     0x16000u
#define RS          0x200           /* VIA register spacing */
#define B           (0 * RS)
#define DIRB        (2 * RS)
#define SR          (10 * RS)
#define ACR         (11 * RS)
#define IFR         (13 * RS)
#define IER         (14 * RS)

#define TACK        0x08            /* port B: transfer acknowledge (in, active low) */
#define TREQ        0x10            /* port B: transfer request (out, active low) */
#define SR_CTRL     0x1c
#define SR_EXT      0x0c
#define SR_OUT      0x10
#define SR_INT      0x04

#define PMU_SHUTDOWN 0x7e
#define PMU_RESET    0xd0
#define PMU_POWER_EVENTS            0x8f
#define PMU_PWR_GET_POWERUP_EVENTS  0x00
#define PMU_PWR_SET_POWERUP_EVENTS  0x01
#define PMU_PWR_CLR_POWERUP_EVENTS  0x02
#define PMU_PWR_WAKEUP_AC_INSERT    0x02   /* power on when AC returns: Linux's "server mode" */
#define PMU_PWR_WAKEUP_AC_CHANGE    0x04
#define PMU_SMART_BATTERY_STATE      0x6f

#define TB_PER_MS   41600           /* Mac mini G4 timebase: 41.6 MHz */

static volatile uint8 *via;
static inline uint8 via_r(uint32 off)
{
    uint8 v = via[off];
    __asm__ volatile ("eieio" ::: "memory");
    return v;
}

static inline void via_w(uint32 off, uint8 v)
{
    via[off] = v;
    __asm__ volatile ("eieio" ::: "memory");
}

static uint32 tbl(void)
{
    uint32 t;
    __asm__ volatile ("mftb %0" : "=r" (t));
    return t;
}

static int wait_tack(uint8 want, uint32 ms)
{
    uint32 s = tbl();
    while ((via_r(B) & TACK) != want)
        if (tbl() - s > ms * TB_PER_MS)
            return 0;
    return 1;
}

static int send_byte(uint8 x)
{
    if (!wait_tack(TACK, 50))
        return 0;
    via_w(ACR, (via_r(ACR) & ~SR_CTRL) | SR_OUT | SR_EXT);
    via_w(SR, x);
    via_w(B, via_r(B) & ~TREQ);
    if (!wait_tack(0, 50))
        return 0;
    via_w(B, via_r(B) | TREQ);
    if (!wait_tack(TACK, 50))
        return 0;
    via_w(IFR, SR_INT);
    return 1;
}

static int recv_byte(uint8 *out)
{
    uint32 s;
    if (!wait_tack(TACK, 50))
        return 0;
    via_w(ACR, (via_r(ACR) & ~SR_CTRL) | SR_EXT);
    (void)via_r(SR);
    via_w(B, via_r(B) & ~TREQ);
    if (!wait_tack(0, 50))
        return 0;
    via_w(B, via_r(B) | TREQ);
    if (!wait_tack(TACK, 50))
        return 0;
    s = tbl();
    while (!(via_r(IFR) & SR_INT) && tbl() - s < TB_PER_MS)
        ;
    *out = via_r(SR);
    via_w(IFR, SR_INT);
    return 1;
}

/* Start a transaction: VIA interrupts off (the shift register would
   otherwise raise one per byte), TREQ high, TACK an input.  Returns the
   interrupt-enable bits to hand to pmu_done(). */
static uint8 pmu_setup(void)
{
    uint8 ier = via_r(IER) & 0x7f;      /* bit 7 reads as 1 */
    via_w(IER, 0x7f);
    via_w(B, via_r(B) | TREQ);
    via_w(DIRB, (via_r(DIRB) | TREQ) & ~TACK);
    return ier;
}

/* End a transaction: give back the VIA interrupts that were enabled
   before it, so whatever else uses the VIA (the system's own PMU or ADB
   handling) keeps working after PMU or Battery has run.  SR_INT has
   been cleared after each byte, so no interrupt is left pending. */
static void pmu_done(uint8 ier)
{
    via_w(IER, 0x7f);
    if (ier)
        via_w(IER, 0x80 | ier);
}

/* variable-length request/reply; reply length or -1. Interrupts are off for
   the whole transaction (a few hundred microseconds, at most ~50 ms per byte
   if the PMU does not answer). */
static int pmu_var(uint8 cmd, const uint8 *d, int n, uint8 *r, int max)
{
    uint8 len = 0, ier;
    int i, ok = 0;
    IExec->Disable();
    ier = pmu_setup();
    if (send_byte(cmd) && send_byte((uint8)n)) {
        for (i = 0; i < n && send_byte(d[i]); i++)
            ;
        if (i == n && recv_byte(&len)) {
            for (i = 0; i < len; i++) {
                uint8 b;
                if (!recv_byte(&b))
                    break;
                if (i < max)
                    r[i] = b;
            }
            ok = i == len;
        }
    }
    pmu_done(ier);
    IExec->Enable();
    return ok ? len : -1;
}

static int __attribute__((unused)) pmu_cmd(const uint8 *b, int n)
{
    int i;
    uint8 ier;
    IExec->Disable();
    ier = pmu_setup();
    for (i = 0; i < n && send_byte(b[i]); i++)
        ;
    pmu_done(ier);
    IExec->Enable();
    return i == n;
}

/* the VIA through the MacIO PCI BAR if the kernel lists it, else at the
   fixed Mac mini address */
static void find_via(void)
{
    struct Library *eb = IExec->OpenLibrary("expansion.library", 50);
    struct PCIIFace *ipci = eb ? (struct PCIIFace *)IExec->GetInterface(eb, "pci", 1, NULL) : NULL;
    uint32 base = MACIO_PHYS;
    int i;
    if (ipci) {
        for (i = 0; i < 16; i++) {
            struct PCIDevice *d = ipci->FindDeviceTags(FDT_VendorID, 0x106b, FDT_Index, i, TAG_DONE);
            struct PCIResourceRange *r;
            if (!d)
                break;
            if ((r = d->GetResourceRange(0))) {
                if (r->Physical == MACIO_PHYS && r->Size >= 0x80000)
                    base = r->BaseAddress;
                d->FreeResourceRange(r);
            }
            ipci->FreeDevice(d);
        }
        IExec->DropInterface((struct Interface *)ipci);
    }
    if (eb)
        IExec->CloseLibrary(eb);
    via = (volatile uint8 *)(base + VIA_OFF);
}

#endif
