/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * lmu - talk to the PowerBook G4's light controller ("lmu-micro", I2C
 * address 0x84 on the Uni-North I2C bus) from AmigaOS 4.1.
 *
 *   lmu REGS                  print the I2C cell's registers
 *   lmu W=<hex bytes> [R=n]   write the bytes, wait 2 ms, read n bytes
 *   lmu R=n                   read n bytes
 *
 * e.g. "lmu W=02 R=3" is Open Firmware's own presence check: it answers
 * with three bytes, the first two a month and a day.
 *
 * The bus cell and the chip are as Open Firmware describes and uses them
 * on the PowerBook5,7 (see README): cell at 0xF8001000, registers 0x10
 * apart; a write sets mode 4, the address, control 2, then feeds a byte
 * at each "data" interrupt and control 4 (stop) after the last.
 */
#include <exec/exec.h>
#include <dos/dos.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32 base = 0xf8001000;
static int lane = 3;   /* AAPL,address f8001003: the registers are the low bytes of 32-bit words */

#define R_MODE    0
#define R_CONTROL 1
#define R_STATUS  2
#define R_ISR     3
#define R_IER     4
#define R_ADDR    5
#define R_SUBADDR 6
#define R_DATA    7

#define CTL_AAK   0x01
#define CTL_XADDR 0x02
#define CTL_STOP  0x04
#define ST_AAK    0x02
#define IRQ_DATA  0x01
#define IRQ_ADDR  0x02
#define IRQ_STOP  0x04
#define MODE_STD  0x04
#define LMU_ADDR  0x84

static uint8 rd(int r)
{
    uint8 v;
    uint32 a = base + r * 0x10 + lane;
    __asm__ volatile ("lbz %0,0(%1); eieio" : "=r" (v) : "b" (a) : "memory");
    return v;
}

static void wr(int r, uint8 v)
{
    uint32 a = base + r * 0x10 + lane;
    __asm__ volatile ("stb %0,0(%1); eieio" : : "r" (v), "b" (a) : "memory");
}

static void udelay(uint32 us)
{
    uint32 start, now;
    __asm__ volatile ("mftb %0" : "=r" (start));
    do
        __asm__ volatile ("mftb %0" : "=r" (now));
    while (now - start < us * 42);
}

static uint8 wait_irq(uint8 mask)
{
    int i;
    for (i = 0; i < 2000; i++) {
        uint8 isr = rd(R_ISR) & 0x0f;
        if (isr & mask)
            return isr;
        udelay(10);
    }
    return 0;
}

/* number of bytes done, or -1 no answer, -2 timeout */
static int xfer(int read, uint8 *buf, int len)
{
    uint8 isr;
    int n = 0, i;

    /* the mode register's upper half selects the bus: the controller is on i2c-bus@0 */
    wr(R_MODE, MODE_STD);
    wr(R_ADDR, read ? (LMU_ADDR | 1) : LMU_ADDR);
    wr(R_ISR, 0x0f);
    wr(R_CONTROL, CTL_XADDR | (read && len > 1 ? CTL_AAK : 0));
    isr = wait_irq(IRQ_ADDR);
    if (!(isr & IRQ_ADDR))
        return -2;
    if (!(rd(R_STATUS) & ST_AAK)) {
        if (!(isr & IRQ_STOP))
            wr(R_CONTROL, CTL_STOP);
        wr(R_ISR, IRQ_ADDR);
        wait_irq(IRQ_STOP);
        wr(R_ISR, 0x0f);
        return -1;
    }
    if (read) {
        wr(R_ISR, IRQ_ADDR);
        while (n < len) {
            isr = wait_irq(IRQ_DATA | IRQ_STOP);
            if (!(isr & IRQ_DATA))
                break;
            buf[n++] = rd(R_DATA);
            if (n == len - 1)
                wr(R_CONTROL, 0);           /* don't acknowledge the last byte */
            else if (n == len)
                wr(R_CONTROL, CTL_STOP);
            wr(R_ISR, IRQ_DATA);
        }
    } else {
        wr(R_DATA, buf[0]);
        wr(R_ISR, IRQ_ADDR);
        while (n < len) {
            isr = wait_irq(IRQ_DATA | IRQ_STOP);
            if (!(isr & IRQ_DATA))
                break;
            if (rd(R_STATUS) & ST_AAK) {
                n++;
                if (n < len)
                    wr(R_DATA, buf[n]);
                else
                    wr(R_CONTROL, CTL_STOP);
            } else {
                wr(R_CONTROL, CTL_STOP);
                wr(R_ISR, IRQ_DATA);
                break;
            }
            wr(R_ISR, IRQ_DATA);
        }
    }
    for (i = 0; i < 2000 && !(rd(R_ISR) & IRQ_STOP); i++)
        udelay(10);
    wr(R_ISR, 0x0f);
    return n;
}

int main(void)
{
    LONG args[4] = { 0, 0, 0, 0 };
    struct RDArgs *rda = IDOS->ReadArgs("REGS/S,W/K,R/K/N,LANE/K/N", args, NULL);
    uint8 buf[64], oldmode;
    int i, n, len = 0;

    if (!rda)
        return 20;
    if (args[3])
        lane = *(LONG *)args[3];
    if (args[0]) {
        for (lane = 0; lane < 4; lane += 3) {
            printf("byte lane %d:", lane);
            for (i = 0; i < 8; i++)
                printf(" %02x", rd(i));
            printf("\n");
        }
        lane = args[3] ? *(LONG *)args[3] : 3;
    }
    if (args[1]) {
        char *p = (char *)args[1];
        while (*p && len < 16) {
            char two[3] = { p[0], p[1], 0 };
            if (!p[1])
                break;
            buf[len++] = (uint8)strtoul(two, NULL, 16);
            p += 2;
            while (*p == ' ' || *p == ',')
                p++;
        }
        IExec->Forbid();
        oldmode = rd(R_MODE);
        n = xfer(0, buf, len);
        wr(R_MODE, oldmode);
        IExec->Permit();
        printf("wrote");
        for (i = 0; i < len; i++)
            printf(" %02x", buf[i]);
        printf(": %d\n", n);
        IDOS->Delay(1);
    }
    if (args[2]) {
        len = *(LONG *)args[2];
        if (len > 32)
            len = 32;
        memset(buf, 0, sizeof(buf));
        IExec->Forbid();
        oldmode = rd(R_MODE);
        n = xfer(1, buf, len);
        wr(R_MODE, oldmode);
        IExec->Permit();
        printf("read %d:", n);
        for (i = 0; i < n; i++)
            printf(" %02x", buf[i]);
        printf("\n");
    }
    IDOS->FreeArgs(rda);
    return 0;
}
