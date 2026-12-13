/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * MediaKeys - a commodity that acts on the HID consumer keys a keyboard
 * driver sends as IECLASS_EXTENDEDRAWKEY events (pbkbd.usbfd does, for
 * the PowerBook's Fn+F-keys and its eject key):
 *
 *   volume up, volume down, mute   the master volume of the macmini.audio
 *                                  AHI driver (6.6 or later)
 *   brightness up, down            the panel backlight level in a Mobility
 *                                  Radeon (PowerBook G4)
 *   eject                          TD_EJECT to the drive behind CD0:
 *
 * Start it from WBStartup.  Tooltypes / arguments:
 *   CDDEVICE=<dos device>   the drive to eject, default CD0
 *   VERBOSE                 log what it does to RAM:MediaKeys.log (Shell only)
 */
#include <exec/exec.h>
#include <exec/interrupts.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <dos/filehandler.h>
#include <devices/input.h>
#include <devices/inputevent.h>
#include <devices/timer.h>
#include <devices/trackdisk.h>
#include <expansion/pci.h>
#include <libraries/ahi_sub.h>
#include <libraries/commodities.h>
#include <workbench/startup.h>
#include <workbench/workbench.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/commodities.h>
#include <proto/icon.h>
#include <proto/expansion.h>
#include <libraries/application.h>
#include <proto/application.h>
#include <interfaces/ahi_sub.h>
#include <stdio.h>
#include <string.h>

static const char version[] __attribute__((used)) = "$VER: MediaKeys 1.1 (13.12.2026)";

#define KEY_VOLUP   0xe9
#define KEY_VOLDOWN 0xea
#define KEY_MUTE    0xe2
#define KEY_EJECT   0xb8
#define KEY_BRIGHTUP   0x6f
#define KEY_BRIGHTDOWN 0x70

#define REPEAT_FIRST 400000	/* microseconds a volume key is held before it repeats */
#define REPEAT_NEXT  120000

struct Library *CxBase, *IconBase;
struct CommoditiesIFace *ICommodities;
struct IconIFace *IIcon;
struct Library *ApplicationBase;
struct ApplicationIFace *IApplication;
static uint32 appid;

static int verbose;
static char cddevice[32] = "CD0";

/* ---- the input handler: takes the consumer keys out of the stream ---- */

static struct Task *maintask;
static uint32 keysig;
static volatile uint16 keyq[32];	/* usage, bit 15 = released */
static volatile uint32 keyhead, keytail;
static volatile int active = 1;

static int wanted(uint16 usage)
{
	return usage == KEY_VOLUP || usage == KEY_VOLDOWN || usage == KEY_MUTE || usage == KEY_EJECT ||
	    usage == KEY_BRIGHTUP || usage == KEY_BRIGHTDOWN;
}

static struct InputEvent *handler(struct InputEvent *list, APTR data)
{
	struct InputEvent *ev;

	for (ev = list; ev; ev = ev->ie_NextEvent) {
		int up;

		if (!active || ev->ie_Class != IECLASS_EXTENDEDRAWKEY)
			continue;
		if (ev->ie_SubClass == IESUBCLASS_HID_CONSUMER_DOWN_RAWKEY)
			up = 0;
		else if (ev->ie_SubClass == IESUBCLASS_HID_CONSUMER_UP_RAWKEY)
			up = 1;
		else
			continue;
		if (!wanted(ev->ie_Code))
			continue;
		if (keyhead - keytail < 32) {
			keyq[keyhead & 31] = ev->ie_Code | (up ? 0x8000 : 0);
			keyhead++;
		}
		ev->ie_Class = IECLASS_NULL;
		IExec->Signal(maintask, keysig);
	}
	return list;
}

/* ---- a notification (Ringhio) for what a key did ---- */

static void notify(const char *title, const char *text)
{
	uint32 r;

	if (!IApplication || !appid)
		return;
	r = IApplication->Notify(appid, APPNOTIFY_Title, title, APPNOTIFY_Text, text,
	    APPNOTIFY_Update, TRUE, APPNOTIFY_PubScreenName, "FRONT", TAG_DONE);
	if (verbose && r > APPNOTIFY_OK_APPREGISTERED)
		printf("notification failed, code %lu\n", (unsigned long)r);
}

/* "-12 dB  ||||||||||||||||......" for a volume, 0x10000 = 0 dB, in 3 dB steps */
static void volume_text(int32 vol, char *buf)
{
	int steps = 0, i;
	int64 v = vol;

	if (vol <= 0) {
		strcpy(buf, "Muted");
		return;
	}
	while (v < 0xe000 && steps < 21) {
		v = v * 181 / 128;
		steps++;
	}
	buf += sprintf(buf, "%d dB  ", -3 * steps);
	for (i = 21; i > 0; i--)
		*buf++ = i > steps ? '|' : '.';
	*buf = 0;
}

/* ---- volume: the master volume of the macmini.audio AHI driver ----
 *
 * AHI's own output volume is no use for keys: AHI sets it back to its
 * preferences value whenever a program allocates audio.  The driver for
 * the built-in audio of these Macs (macmini.audio 6.6 and later) has a
 * master volume of its own for this, a factor on AHI's volume, reached
 * by opening the driver as a library.  0x10000 = unchanged, 0 = mute.
 */
#define MMAC_MasterVolume       0x8d4d4101
#define MMAC_MasterVolume_Query 0x8d4d4102
#define MMAC_MasterVolume_Min   0x8d4d4103

static int32 saved_volume = 0x10000;	/* what un-muting goes back to */

static void volume(uint16 key)
{
	struct Library *base = IExec->OpenLibrary("macmini.audio", 6);
	struct AHIsubIFace *isub;
	int32 vol, min, now;

	if (!base)
		base = IExec->OpenLibrary("DEVS:AHI/macmini.audio", 6);
	isub = base ? (struct AHIsubIFace *)IExec->GetInterface(base, "main", 1, NULL) : NULL;
	if (!isub) {
		if (verbose)
			printf("no macmini.audio driver\n");
		notify("Volume", "No macmini.audio driver (6.6 or later)");
		goto out;
	}
	min = isub->AHIsub_HardwareControl(MMAC_MasterVolume_Min, 0, NULL);
	if (min <= 0 || min >= 0x10000) {
		if (verbose)
			printf("the audio driver has no master volume (%ld)\n", (long)min);
		notify("Volume", "This audio hardware has no volume control");
		goto out;
	}
	vol = isub->AHIsub_HardwareControl(MMAC_MasterVolume_Query, 0, NULL);
	now = vol;
	switch (key) {
	case KEY_MUTE:
		if (vol > 0) {
			saved_volume = vol;
			now = 0;
		} else {
			now = saved_volume;
		}
		break;
	case KEY_VOLUP:		/* 3 dB a step */
		now = vol > 0 ? (int32)(((int64)vol * 181 + 64) / 128) : saved_volume;
		break;
	case KEY_VOLDOWN:
		now = vol > 0 ? (int32)(((int64)vol * 128 + 90) / 181) : 0;
		if (now < min)
			now = vol > min ? min : vol;	/* stop at the quietest step; mute is its own key */
		break;
	}
	if (now > 0x10000)
		now = 0x10000;
	if (now != vol)
		isub->AHIsub_HardwareControl(MMAC_MasterVolume, now, NULL);
	if (verbose)
		printf("master volume %05lx -> %05lx\n", (unsigned long)vol, (unsigned long)now);
	{
		char text[64];

		volume_text(now, text);
		notify("Volume", text);
	}
out:
	if (isub)
		IExec->DropInterface((struct Interface *)isub);
	if (base)
		IExec->CloseLibrary(base);
}

/* ---- brightness: the backlight level in the Radeon's LVDS_GEN_CNTL ----
 *
 * Bits 8-15 of the register (0x2d0) are the level, bit 16 enables it; on
 * the PowerBook5,7 it reads 0x000DFFA5 after boot (level 255) and the
 * panel follows what is written there.  15 steps, never fully dark.
 */
#define FP_HORZ_STRETCH 0x028c
#define LVDS_GEN_CNTL   0x02d0
#define BRIGHT_STEP     17
#define BRIGHT_MIN      17

static uint32 swap32(uint32 v)
{
	return v >> 24 | (v >> 8 & 0xff00) | (v << 8 & 0xff0000) | v << 24;
}

static void brightness(uint16 key)
{
	struct Library *eb = IExec->OpenLibrary("expansion.library", 50);
	struct PCIIFace *ipci = eb ? (struct PCIIFace *)IExec->GetInterface(eb, "pci", 1, NULL) : NULL;
	struct PCIDevice *dev = ipci ? ipci->FindDeviceTags(FDT_VendorID, 0x1002, TAG_DONE) : NULL;
	struct PCIResourceRange *r = dev ? dev->GetResourceRange(2) : NULL;
	char text[64];
	int done = 0;

	if (r && r->BaseAddress && r->Size >= 0x1000) {
		volatile uint32 *m = (volatile uint32 *)r->BaseAddress;
		uint32 hs = m[FP_HORZ_STRETCH / 4], lv = m[LVDS_GEN_CNTL / 4];
		/* the aperture may run in either byte order: a sane panel width tells */
		uint32 width = ((hs >> 16 & 0x1ff) + 1) * 8;
		int swapped = !(width >= 640 && width <= 2560), level, now, i;
		char *p = text;

		if (swapped) {
			lv = swap32(lv);
			hs = swap32(hs);
			width = ((hs >> 16 & 0x1ff) + 1) * 8;
		}
		if (width >= 640 && width <= 2560 && (lv & 1)) {	/* there is a panel, and it is on */
			level = lv >> 8 & 0xff;
			now = level + (key == KEY_BRIGHTUP ? BRIGHT_STEP : -BRIGHT_STEP);
			if (now > 255)
				now = 255;
			if (now < BRIGHT_MIN)
				now = level < BRIGHT_MIN ? level : BRIGHT_MIN;
			if (now != level) {
				lv = (lv & ~0xff00u) | ((uint32)now << 8) | 0x10000;
				m[LVDS_GEN_CNTL / 4] = swapped ? swap32(lv) : lv;
			}
			if (verbose)
				printf("backlight %d -> %d\n", level, now);
			for (i = 1; i <= 15; i++)
				*p++ = i * BRIGHT_STEP <= now ? '|' : '.';
			*p = 0;
			notify("Brightness", text);
			done = 1;
		}
	}
	if (!done) {
		if (verbose)
			printf("no Radeon flat panel found\n");
		notify("Brightness", "No Radeon flat panel found");
	}
	if (r)
		dev->FreeResourceRange(r);
	if (dev)
		ipci->FreeDevice(dev);
	if (ipci)
		IExec->DropInterface((struct Interface *)ipci);
	if (eb)
		IExec->CloseLibrary(eb);
}

/* ---- eject: TD_EJECT to the device a DOS device sits on ---- */

static void eject(void)
{
	struct DosList *dl;
	char devname[64] = "";
	uint32 unit = 0, flags = 0;
	struct MsgPort *port;
	struct IOStdReq *io;

	dl = IDOS->LockDosList(LDF_DEVICES | LDF_READ);
	dl = IDOS->FindDosEntry(dl, cddevice, LDF_DEVICES);
	if (dl) {
		struct FileSysStartupMsg *fssm = BADDR(((struct DeviceNode *)dl)->dn_Startup);

		if ((uint32)fssm > 1024 && fssm->fssm_Device) {
			IDOS->CopyStringBSTRToC(fssm->fssm_Device, devname, sizeof(devname));
			unit = fssm->fssm_Unit;
			flags = fssm->fssm_Flags;
		}
	}
	IDOS->UnLockDosList(LDF_DEVICES | LDF_READ);
	if (!devname[0]) {
		if (verbose)
			printf("no device behind %s:\n", cddevice);
		return;
	}
	port = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
	io = IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct IOStdReq),
	    ASOIOR_ReplyPort, port, TAG_DONE);
	if (port && io && !IExec->OpenDevice(devname, unit, (struct IORequest *)io, flags)) {
		int8 err;

		io->io_Command = TD_EJECT;
		io->io_Length = 1;
		err = IExec->DoIO((struct IORequest *)io);
		if (verbose)
			printf("eject %s unit %lu: error %d\n", devname, (unsigned long)unit, err);
		{
			char text[64];

			sprintf(text, err ? "%s: can't eject (error %d)" : "%s:", cddevice, err);
			notify("Eject", text);
		}
		IExec->CloseDevice((struct IORequest *)io);
	} else if (verbose) {
		printf("can't open %s unit %lu\n", devname, (unsigned long)unit);
	}
	if (io)
		IExec->FreeSysObject(ASOT_IOREQUEST, io);
	if (port)
		IExec->FreeSysObject(ASOT_PORT, port);
}

static void act(uint16 key)
{
	if (key == KEY_EJECT)
		eject();
	else if (key == KEY_BRIGHTUP || key == KEY_BRIGHTDOWN)
		brightness(key);
	else
		volume(key);
}

/* ---- arguments ---- */

static void read_args(int argc, char **argv)
{
	if (argc == 0) {	/* from Workbench: tooltypes of the program's icon */
		struct WBStartup *wb = (struct WBStartup *)argv;
		struct DiskObject *dob;
		BPTR old;

		if (!IIcon || wb->sm_NumArgs < 1)
			return;
		old = IDOS->SetCurrentDir(wb->sm_ArgList[0].wa_Lock);
		if ((dob = IIcon->GetDiskObject(wb->sm_ArgList[0].wa_Name))) {
			STRPTR s = IIcon->FindToolType(dob->do_ToolTypes, "CDDEVICE");

			if (s && *s)
				strncpy(cddevice, s, sizeof(cddevice) - 1);
			IIcon->FreeDiskObject(dob);
		}
		IDOS->SetCurrentDir(old);
	} else {
		LONG args[2] = { 0, 0 };
		struct RDArgs *rda = IDOS->ReadArgs("CDDEVICE/K,VERBOSE/S", args, NULL);

		if (rda) {
			if (args[0])
				strncpy(cddevice, (char *)args[0], sizeof(cddevice) - 1);
			verbose = args[1] != 0;
			IDOS->FreeArgs(rda);
		}
	}
	if (cddevice[0] && cddevice[strlen(cddevice) - 1] == ':')
		cddevice[strlen(cddevice) - 1] = 0;
}

int main(int argc, char **argv)
{
	struct MsgPort *cxport = NULL, *inport = NULL, *timerport = NULL;
	struct IOStdReq *inreq = NULL;
	struct TimeRequest *tr = NULL;
	struct Interrupt is;
	struct NewBroker nb;
	CxObj *broker = NULL;
	CxMsg *msg;
	int32 cxerr = 0;
	int8 sigbit = -1;
	int input_open = 0, timer_open = 0, handler_on = 0, timer_pending = 0, running = 1;
	uint16 held = 0;	/* the volume or brightness key being held, for repeat */
	uint32 got;

	CxBase = IExec->OpenLibrary("commodities.library", 50);
	IconBase = IExec->OpenLibrary("icon.library", 50);
	ICommodities = CxBase ? (struct CommoditiesIFace *)IExec->GetInterface(CxBase, "main", 1, NULL) : NULL;
	IIcon = IconBase ? (struct IconIFace *)IExec->GetInterface(IconBase, "main", 1, NULL) : NULL;
	if (!ICommodities)
		goto out;
	ApplicationBase = IExec->OpenLibrary("application.library", 53);
	IApplication = ApplicationBase ?
	    (struct ApplicationIFace *)IExec->GetInterface(ApplicationBase, "application", 2, NULL) : NULL;
	read_args(argc, argv);
	if (verbose) {
		/* a program started with Run does not get the Shell's redirection */
		freopen("RAM:MediaKeys.log", "w", stdout);
		setvbuf(stdout, NULL, _IONBF, 0);
	}

	cxport = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
	inport = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
	timerport = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
	if (!cxport || !inport || !timerport)
		goto out;
	memset(&nb, 0, sizeof(nb));
	nb.nb_Version = NB_VERSION;
	nb.nb_Name = "MediaKeys";
	nb.nb_Title = "MediaKeys 1.1";
	nb.nb_Descr = "Volume, brightness and eject keys";
	nb.nb_Unique = NBU_UNIQUE | NBU_NOTIFY;
	nb.nb_Port = cxport;
	if (!(broker = ICommodities->CxBroker(&nb, &cxerr)))
		goto out;	/* a second copy: the first one was told, nothing to do */

	inreq = IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct IOStdReq),
	    ASOIOR_ReplyPort, inport, TAG_DONE);
	tr = IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct TimeRequest),
	    ASOIOR_ReplyPort, timerport, TAG_DONE);
	if (!inreq || !tr)
		goto out;
	if (IExec->OpenDevice("input.device", 0, (struct IORequest *)inreq, 0))
		goto out;
	input_open = 1;
	if (IExec->OpenDevice("timer.device", UNIT_MICROHZ, (struct IORequest *)tr, 0))
		goto out;
	timer_open = 1;
	if ((sigbit = IExec->AllocSignal(-1)) < 0)
		goto out;
	maintask = IExec->FindTask(NULL);
	keysig = 1UL << sigbit;

	memset(&is, 0, sizeof(is));
	is.is_Node.ln_Type = NT_INTERRUPT;
	is.is_Node.ln_Pri = 60;		/* ahead of Intuition */
	is.is_Node.ln_Name = "MediaKeys";
	is.is_Code = (VOID (*)())handler;
	inreq->io_Command = IND_ADDHANDLER;
	inreq->io_Data = &is;
	IExec->DoIO((struct IORequest *)inreq);
	handler_on = 1;
	if (IApplication)
		appid = IApplication->RegisterApplication("MediaKeys", REGAPP_URLIdentifier, "amigaos4-pbkbd.github.com",
		    REGAPP_Description, "Volume, brightness and eject keys", REGAPP_NoIcon, TRUE, REGAPP_Hidden, TRUE,
		    TAG_DONE);
	ICommodities->ActivateCxObj(broker, TRUE);
	if (verbose)
		printf("MediaKeys running, eject device %s\n", cddevice);

	while (running) {
		if (verbose > 1)
			printf("waiting, head %lu tail %lu\n", (unsigned long)keyhead, (unsigned long)keytail);
		got = IExec->Wait(keysig | (1UL << cxport->mp_SigBit) | (1UL << timerport->mp_SigBit) |
		    SIGBREAKF_CTRL_C);
		if (got & SIGBREAKF_CTRL_C)
			running = 0;

		while ((msg = (CxMsg *)IExec->GetMsg(cxport))) {
			uint32 type = ICommodities->CxMsgType(msg), id = ICommodities->CxMsgID(msg);

			IExec->ReplyMsg((struct Message *)msg);
			if (type != CXM_COMMAND)
				continue;
			switch (id) {
			case CXCMD_KILL:
				running = 0;
				break;
			case CXCMD_DISABLE:
				active = 0;
				ICommodities->ActivateCxObj(broker, FALSE);
				break;
			case CXCMD_ENABLE:
				active = 1;
				ICommodities->ActivateCxObj(broker, TRUE);
				break;
			}
		}

		if (timer_pending && IExec->CheckIO((struct IORequest *)tr)) {
			IExec->WaitIO((struct IORequest *)tr);
			timer_pending = 0;
			if (held && running) {
				act(held);
				tr->Request.io_Command = TR_ADDREQUEST;
				tr->Time.Seconds = 0;
				tr->Time.Microseconds = REPEAT_NEXT;
				IExec->SendIO((struct IORequest *)tr);
				timer_pending = 1;
			}
		}

		while (keytail != keyhead) {
			uint16 k = keyq[keytail & 31];

			keytail++;
			if (verbose)
				printf("key %03x %s\n", k & 0x7fff, (k & 0x8000) ? "up" : "down");
			if (k & 0x8000) {
				if ((k & 0x7fff) == held)
					held = 0;
				continue;
			}
			act(k);
			if (k == KEY_EJECT)
				continue;
			held = 0;
			if (timer_pending) {
				if (!IExec->CheckIO((struct IORequest *)tr))
					IExec->AbortIO((struct IORequest *)tr);
				IExec->WaitIO((struct IORequest *)tr);
				timer_pending = 0;
			}
			if (k != KEY_MUTE) {
				held = k;
				tr->Request.io_Command = TR_ADDREQUEST;
				tr->Time.Seconds = 0;
				tr->Time.Microseconds = REPEAT_FIRST;
				IExec->SendIO((struct IORequest *)tr);
				timer_pending = 1;
			}
		}
	}
out:
	if (handler_on) {
		inreq->io_Command = IND_REMHANDLER;
		inreq->io_Data = &is;
		IExec->DoIO((struct IORequest *)inreq);
	}
	if (timer_pending) {
		if (!IExec->CheckIO((struct IORequest *)tr))
			IExec->AbortIO((struct IORequest *)tr);
		IExec->WaitIO((struct IORequest *)tr);
	}
	if (appid)
		IApplication->UnregisterApplication(appid, TAG_DONE);
	if (IApplication)
		IExec->DropInterface((struct Interface *)IApplication);
	if (ApplicationBase)
		IExec->CloseLibrary(ApplicationBase);
	if (broker)
		ICommodities->DeleteCxObjAll(broker);
	if (cxport)
		while ((msg = (CxMsg *)IExec->GetMsg(cxport)))
			IExec->ReplyMsg((struct Message *)msg);
	if (sigbit >= 0)
		IExec->FreeSignal(sigbit);
	if (timer_open)
		IExec->CloseDevice((struct IORequest *)tr);
	if (input_open)
		IExec->CloseDevice((struct IORequest *)inreq);
	if (tr)
		IExec->FreeSysObject(ASOT_IOREQUEST, tr);
	if (inreq)
		IExec->FreeSysObject(ASOT_IOREQUEST, inreq);
	if (timerport)
		IExec->FreeSysObject(ASOT_PORT, timerport);
	if (inport)
		IExec->FreeSysObject(ASOT_PORT, inport);
	if (cxport)
		IExec->FreeSysObject(ASOT_PORT, cxport);
	if (IIcon)
		IExec->DropInterface((struct Interface *)IIcon);
	if (ICommodities)
		IExec->DropInterface((struct Interface *)ICommodities);
	if (IconBase)
		IExec->CloseLibrary(IconBase);
	if (CxBase)
		IExec->CloseLibrary(CxBase);
	return 0;
}
