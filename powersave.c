/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * PowerSave - display sleep for a PowerBook G4 with a Mobility Radeon on
 * AmigaOS 4.1.
 *
 * After a time without keyboard or mouse input it switches the panel's
 * backlight off; the next key or mouse event switches it on again (that
 * key or click is turned into a press of the Shift key, so it does nothing else
 * but end a screen blanker).  It is a commodity: Exchange can disable it (the display
 * then never sleeps) and remove it.
 *
 *   PowerSave               idle time from ENV:PowerSave.idle (minutes), else 10
 *   PowerSave IDLE=n        n minutes; 0 sleeps never
 *   PowerSave NOW           sleep the display at once (a test), then go on
 *   PowerSave NOLID         leave the lid alone
 *
 * Closing the lid switches the backlight off as well, opening it on again.
 * The PMU is asked once a second (pmu_switches.h).
 *
 * The backlight is the LVDS_BLON bit (19) of the Radeon's LVDS_GEN_CNTL
 * register (0x2d0); the level bits that MediaKeys and Backlight set are
 * left as they are.  A machine without a panel (LVDS off) is left alone.
 */
#include <exec/exec.h>
#include <exec/interrupts.h>
#include <dos/dos.h>
#include <devices/input.h>
#include <devices/inputevent.h>
#include <devices/timer.h>
#include <expansion/pci.h>
#include <libraries/commodities.h>
#include <workbench/startup.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/expansion.h>
#include <proto/commodities.h>
#include <proto/icon.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pmu_switches.h"

static const char __attribute__((used)) verstag[] = "$VER: PowerSave 0.3 (31.12.2026)";

#define FP_HORZ_STRETCH 0x028c
#define LVDS_GEN_CNTL   0x02d0
#define LVDS_ON         0x00000001
#define LVDS_BLON       0x00080000

/* ---- the panel ---- */

static volatile uint32 *mmio;
static int swapped;
struct PCIIFace *IPCI;
static struct PCIDevice *rdev;
static struct PCIResourceRange *rres;

static uint32 swap32(uint32 v)
{
	return v >> 24 | (v >> 8 & 0xff00) | (v << 8 & 0xff0000) | v << 24;
}

static uint32 rd(uint32 reg)
{
	uint32 v = mmio[reg / 4];
	return swapped ? swap32(v) : v;
}

static void wr(uint32 reg, uint32 v)
{
	mmio[reg / 4] = swapped ? swap32(v) : v;
}

static int find_panel(void)
{
	uint32 hs, w;

	if (!(rdev = IPCI->FindDeviceTags(FDT_VendorID, 0x1002, TAG_DONE)))
		return 0;
	rres = rdev->GetResourceRange(2);
	if (!rres || !rres->BaseAddress || rres->Size < 0x1000)
		return 0;
	mmio = (volatile uint32 *)rres->BaseAddress;
	/* the aperture may run in either byte order: the panel width tells */
	hs = mmio[FP_HORZ_STRETCH / 4];
	w = ((hs >> 16 & 0x1ff) + 1) * 8;
	swapped = !(w >= 640 && w <= 2560);
	return (rd(LVDS_GEN_CNTL) & LVDS_ON) != 0;
}

static void backlight(int on)
{
	uint32 v = rd(LVDS_GEN_CNTL);

	v = on ? (v | LVDS_BLON) : (v & ~LVDS_BLON);
	wr(LVDS_GEN_CNTL, v);
}

/* ---- input ---- */

struct shared {
	struct Task *task;
	uint32 sig;
	volatile int asleep;
	volatile int activity;
	volatile int shift;	/* the Shift press is out, its release is due */
};

/* input.device calls this for every event chain, before Intuition */
static struct InputEvent *handler(struct InputEvent *events, struct shared *s)
{
	struct InputEvent *e;

	for (e = events; e; e = e->ie_NextEvent) {
		if (e->ie_Class != IECLASS_RAWKEY && e->ie_Class != IECLASS_RAWMOUSE &&
		    e->ie_Class != IECLASS_EXTENDEDRAWKEY && e->ie_Class != IECLASS_MOUSEWHEEL)
			continue;
		s->activity = 1;
		if (s->asleep) {
			/* The key or click that wakes the display does nothing else.
			 * A press of the left Shift key takes its place: a screen
			 * blanker that is on needs to see something, too, and a
			 * small mouse move is not enough for it.  main() sends
			 * the release. */
			if (e->ie_Class != IECLASS_RAWMOUSE || e->ie_Code != IECODE_NOBUTTON) {
				e->ie_Class = s->shift ? IECLASS_NULL : IECLASS_RAWKEY;
				e->ie_SubClass = 0;
				e->ie_Code = 0x60;
				e->ie_Qualifier = IEQUALIFIER_LSHIFT;
				e->ie_EventAddress = NULL;
				s->shift = 1;
			}
			IExec->Signal(s->task, s->sig);
		}
	}
	return events;
}

/* ---- main ---- */

static int32 env_minutes(void)
{
	char buf[16];

	if (IDOS->GetVar("PowerSave.idle", buf, sizeof(buf), 0) > 0)
		return atol(buf);
	return 10;
}

static void read_tooltypes(struct WBStartup *wb, int32 *idle)
{
	struct Library *iconbase = IExec->OpenLibrary("icon.library", 50);
	struct IconIFace *IIcon = iconbase ? (struct IconIFace *)IExec->GetInterface(iconbase, "main", 1, NULL) : NULL;
	struct DiskObject *dob;
	BPTR old;

	if (IIcon && wb->sm_NumArgs >= 1) {
		old = IDOS->SetCurrentDir(wb->sm_ArgList[0].wa_Lock);
		if ((dob = IIcon->GetDiskObject(wb->sm_ArgList[0].wa_Name))) {
			STRPTR t = IIcon->FindToolType(dob->do_ToolTypes, "IDLE");

			if (t && *t)
				*idle = atol(t);
			IIcon->FreeDiskObject(dob);
		}
		IDOS->SetCurrentDir(old);
	}
	if (IIcon)
		IExec->DropInterface((struct Interface *)IIcon);
	if (iconbase)
		IExec->CloseLibrary(iconbase);
}

int main(int argc, char **argv)
{
	struct Library *eb = NULL, *cxbase = NULL;
	struct CommoditiesIFace *ICx = NULL;
	struct MsgPort *inport = NULL, *timerport = NULL, *cxport = NULL;
	struct IOStdReq *inreq = NULL;
	struct TimeRequest *tr = NULL;
	struct Interrupt is;
	struct NewBroker nb;
	CxObj *broker = NULL;
	struct shared sh;
	int32 idle_min = env_minutes(), idle_s = 0;
	int handler_in = 0, input_open = 0, timer_open = 0, timer_pending = 0, now = 0, enabled = 1, running = 1, rc = 20;
	int lid = 0, use_lid = 1;	/* lid = 1: it is closed, and the backlight off for that */
	int8 wakesig = -1;

	memset(&sh, 0, sizeof(sh));
	if (argc == 0) {
		read_tooltypes((struct WBStartup *)argv, &idle_min);
	} else {
		LONG args[3] = { 0, 0, 0 };
		struct RDArgs *rda = IDOS->ReadArgs("IDLE/K/N,NOW/S,NOLID/S", args, NULL);

		if (!rda) {
			IDOS->PrintFault(IDOS->IoErr(), "PowerSave");
			return 20;
		}
		if (args[0])
			idle_min = *(LONG *)args[0];
		now = args[1] != 0;
		use_lid = args[2] == 0;
		IDOS->FreeArgs(rda);
	}

	eb = IExec->OpenLibrary("expansion.library", 50);
	IPCI = eb ? (struct PCIIFace *)IExec->GetInterface(eb, "pci", 1, NULL) : NULL;
	if (!IPCI || !find_panel()) {
		if (argc)
			printf("PowerSave: no Radeon flat panel found\n");
		rc = 5;
		goto out;
	}
	backlight(1);	/* in case an earlier copy left it off */
	if (use_lid) {
		find_via();
		use_lid = pmu_switches() >= 0;	/* no answer: without the lid */
	}

	cxbase = IExec->OpenLibrary("commodities.library", 50);
	ICx = cxbase ? (struct CommoditiesIFace *)IExec->GetInterface(cxbase, "main", 1, NULL) : NULL;
	cxport = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
	inport = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
	timerport = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
	wakesig = IExec->AllocSignal(-1);
	if (!ICx || !cxport || !inport || !timerport || wakesig < 0)
		goto out;

	memset(&nb, 0, sizeof(nb));
	nb.nb_Version = NB_VERSION;
	nb.nb_Name = "PowerSave";
	nb.nb_Title = "PowerSave 0.3";
	nb.nb_Descr = "Backlight off when idle or the lid is closed";
	nb.nb_Unique = NBU_UNIQUE | NBU_NOTIFY;
	nb.nb_Port = cxport;
	broker = ICx->CxBroker(&nb, NULL);
	if (!broker) {
		rc = 5;		/* already running */
		goto out;
	}
	ICx->ActivateCxObj(broker, 1);

	inreq = IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct IOStdReq),
	    ASOIOR_ReplyPort, inport, TAG_DONE);
	tr = IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct TimeRequest),
	    ASOIOR_ReplyPort, timerport, TAG_DONE);
	if (!inreq || !tr || IExec->OpenDevice("input.device", 0, (struct IORequest *)inreq, 0))
		goto out;
	input_open = 1;
	if (IExec->OpenDevice("timer.device", UNIT_VBLANK, (struct IORequest *)tr, 0))
		goto out;
	timer_open = 1;

	sh.task = IExec->FindTask(NULL);
	sh.sig = 1UL << wakesig;
	memset(&is, 0, sizeof(is));
	is.is_Node.ln_Type = NT_INTERRUPT;
	is.is_Node.ln_Pri = 100;
	is.is_Node.ln_Name = "PowerSave";
	is.is_Code = (VOID (*)())handler;
	is.is_Data = &sh;
	inreq->io_Command = IND_ADDHANDLER;
	inreq->io_Data = &is;
	if (IExec->DoIO((struct IORequest *)inreq))
		goto out;
	handler_in = 1;
	rc = 0;

	if (now) {
		sh.asleep = 1;
		backlight(0);
	}

	while (running) {
		uint32 got;
		struct Message *m;

		if (!timer_pending) {
			tr->Request.io_Command = TR_ADDREQUEST;
			tr->Time.Seconds = 1;
			tr->Time.Microseconds = 0;
			IExec->SendIO((struct IORequest *)tr);
			timer_pending = 1;
		}
		got = IExec->Wait(sh.sig | (1UL << timerport->mp_SigBit) | (1UL << cxport->mp_SigBit) |
		    SIGBREAKF_CTRL_C);

		if (got & SIGBREAKF_CTRL_C)
			running = 0;
		while ((m = IExec->GetMsg(cxport))) {
			uint32 type = ICx->CxMsgType((CxMsg *)m), id = ICx->CxMsgID((CxMsg *)m);

			IExec->ReplyMsg(m);
			if (type != CXM_COMMAND)
				continue;
			if (id == CXCMD_DISABLE) {
				enabled = 0;
				ICx->ActivateCxObj(broker, 0);
			} else if (id == CXCMD_ENABLE) {
				enabled = 1;
				ICx->ActivateCxObj(broker, 1);
			} else if (id == CXCMD_KILL || id == CXCMD_UNIQUE) {
				running = 0;
			}
		}
		if (timer_pending && IExec->CheckIO((struct IORequest *)tr)) {
			IExec->WaitIO((struct IORequest *)tr);
			timer_pending = 0;
		}
		if (use_lid && !timer_pending) {	/* a second has passed */
			int sw = pmu_switches();

			if (sw >= 0 && (sw & 1) && !lid && enabled) {
				lid = 1;
				backlight(0);
			} else if (lid && ((sw >= 0 && !(sw & 1)) || !enabled)) {
				lid = 0;
				sh.asleep = 0;		/* whoever opens it wants to see something */
				idle_s = 0;
				backlight(1);
			}
		}
		if (sh.activity) {
			sh.activity = 0;
			idle_s = 0;
			if (sh.asleep) {
				if (!lid)
					backlight(1);
				sh.asleep = 0;
			}
			if (sh.shift) {
				struct InputEvent up;

				memset(&up, 0, sizeof(up));
				up.ie_Class = IECLASS_RAWKEY;
				up.ie_Code = 0x60 | IECODE_UP_PREFIX;
				sh.shift = 0;
				inreq->io_Command = IND_ADDEVENT;
				inreq->io_Data = &up;
				inreq->io_Length = sizeof(up);
				IExec->DoIO((struct IORequest *)inreq);
				sh.activity = 0;
			}
		} else if (!(got & sh.sig) && (got & (1UL << timerport->mp_SigBit))) {
			idle_s++;
			if (enabled && idle_min > 0 && !sh.asleep && idle_s >= idle_min * 60) {
				sh.asleep = 1;
				backlight(0);
			}
		}
		if (!enabled && sh.asleep) {
			backlight(1);
			sh.asleep = 0;
		}
	}
out:
	if (handler_in) {
		inreq->io_Command = IND_REMHANDLER;
		inreq->io_Data = &is;
		IExec->DoIO((struct IORequest *)inreq);
	}
	if (mmio && (sh.asleep || lid))
		backlight(1);
	if (input_open)
		IExec->CloseDevice((struct IORequest *)inreq);
	if (timer_pending) {
		IExec->AbortIO((struct IORequest *)tr);
		IExec->WaitIO((struct IORequest *)tr);
	}
	if (timer_open)
		IExec->CloseDevice((struct IORequest *)tr);
	if (tr)
		IExec->FreeSysObject(ASOT_IOREQUEST, tr);
	if (inreq)
		IExec->FreeSysObject(ASOT_IOREQUEST, inreq);
	if (broker)
		ICx->DeleteCxObjAll(broker);
	if (cxport) {
		struct Message *m;

		while ((m = IExec->GetMsg(cxport)))
			IExec->ReplyMsg(m);
		IExec->FreeSysObject(ASOT_PORT, cxport);
	}
	if (inport)
		IExec->FreeSysObject(ASOT_PORT, inport);
	if (timerport)
		IExec->FreeSysObject(ASOT_PORT, timerport);
	if (wakesig >= 0)
		IExec->FreeSignal(wakesig);
	if (ICx)
		IExec->DropInterface((struct Interface *)ICx);
	if (cxbase)
		IExec->CloseLibrary(cxbase);
	if (rres)
		rdev->FreeResourceRange(rres);
	if (rdev)
		IPCI->FreeDevice(rdev);
	if (IPCI)
		IExec->DropInterface((struct Interface *)IPCI);
	if (eb)
		IExec->CloseLibrary(eb);
	return rc;
}
