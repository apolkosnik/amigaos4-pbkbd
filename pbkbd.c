/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * pbkbd.usbfd - USB function driver for the PowerBook G4's internal
 * keyboard (Apple 05AC:020E) on AmigaOS 4.1.
 *
 * The stock HID driver drops the keyboard's Fn key and keeps the NumLock
 * light on.  This driver takes the keyboard interface (and the one-byte
 * eject-key interface) in its place and:
 *
 *   - turns the keyboard's reports into raw key events, with key repeat;
 *   - makes F1-F10 do what is printed on them, as on a Mac: F6 switches
 *     NumLock, the others and eject are sent as HID consumer keys
 *     (brightness, volume, keyboard light); Fn+F-key is the plain F-key
 *     (ENV:pbkbd.fkeys = "function" swaps the two);
 *   - adds the Fn layer: Fn+arrows are Home/End/PageUp/PageDown,
 *     Fn+Delete is forward delete;
 *   - makes NumLock real: the keys with small keypad legends give keypad
 *     keys while it is on (or while Fn is held), and the light on F6
 *     shows it.
 *
 * What is known about the keyboard comes from its own descriptors and
 * from its reports, traced on a running system (see README).  The key
 * report is 8 bytes: modifiers, a reserved byte, five key usages, and a
 * vendor byte whose bit 0 is Fn.
 */
#define __NOLIBBASE__
#define __NOGLOBALIFACE__
#include <exec/exec.h>
#include <exec/resident.h>
#include <exec/interfaces.h>
#include <exec/libraries.h>
#include <dos/dos.h>
#include <devices/input.h>
#include <devices/inputevent.h>
#include <devices/timer.h>
#include <usb/usb.h>
#include <usb/system.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/usbsys.h>

#define LIBNAME  "pbkbd.usbfd"
#define VERSION  1
#define REVISION 2
#define VSTRING  "pbkbd.usbfd 1.2 (13.12.2026)\r\n"

#ifndef PBKBD_DEBUG
#define PBKBD_DEBUG 0
#endif
#define DBG(...) do { if (PBKBD_DEBUG) IExec->DebugPrintF(LIBNAME ": " __VA_ARGS__); } while (0)

int32 _start(void)
{
	return -1;
}

static const char verstag[] __attribute__((used)) = "\0$VER: " VSTRING;

struct ExecIFace *IExec;

struct PbBase {
	struct Library lib;
	BPTR seglist;
};

/* ---- key tables ---- */

#define NOKEY 0xff

/* HID keyboard usage -> Amiga raw key */
static const uint8 usage_to_raw[0x66] = {
	NOKEY, NOKEY, NOKEY, NOKEY,
	0x20, 0x35, 0x33, 0x22, 0x12, 0x23, 0x24, 0x25, 0x17, 0x26,	/* a-j */
	0x27, 0x28, 0x37, 0x36, 0x18, 0x19, 0x10, 0x13, 0x21, 0x14,	/* k-t */
	0x16, 0x34, 0x11, 0x32, 0x15, 0x31,				/* u-z */
	0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a,	/* 1-0 */
	0x44, 0x45, 0x41, 0x42, 0x40,		/* return esc backspace tab space */
	0x0b, 0x0c, 0x1a, 0x1b, 0x0d,		/* - = [ ] \ */
	0x2b, 0x29, 0x2a, 0x00, 0x38, 0x39, 0x3a,	/* # ; ' ` , . / */
	0x62,					/* caps lock */
	0x50, 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,	/* F1-F10 */
	0x4b, 0x6f,				/* F11 F12 */
	0x6d, NOKEY, 0x6e,			/* print screen, scroll lock, pause */
	0x47, 0x70, 0x48, 0x46, 0x71, 0x49,	/* insert home pgup del end pgdn */
	0x4e, 0x4f, 0x4d, 0x4c,			/* right left down up */
	0x5a,					/* num lock / clear */
	0x5c, 0x5d, 0x4a, 0x5e, 0x43,		/* keypad / * - + enter */
	0x1d, 0x1e, 0x1f, 0x2d, 0x2e, 0x2f, 0x3d, 0x3e, 0x3f, 0x0f,	/* keypad 1-0 */
	0x3c,					/* keypad . */
	0x30, 0x6b				/* key left of z, menu */
};

/* modifier bit of the report's first byte -> raw key and qualifier */
static const uint8 mod_raw[8] = { 0x63, 0x60, 0x64, 0x66, 0x63, 0x61, 0x65, 0x67 };
static const uint16 mod_qual[8] = {
	IEQUALIFIER_CONTROL, IEQUALIFIER_LSHIFT, IEQUALIFIER_LALT, IEQUALIFIER_LCOMMAND,
	IEQUALIFIER_CONTROL, IEQUALIFIER_RSHIFT, IEQUALIFIER_RALT, IEQUALIFIER_RCOMMAND
};

struct map { uint8 usage; uint16 code; };

/* The embedded keypad, as printed on the key caps: usage -> keypad raw key */
static const struct map pad_map[] = {
	{ 0x24, 0x3d }, { 0x25, 0x3e }, { 0x26, 0x3f }, { 0x27, 0x5c },	/* 7 8 9 0 -> 7 8 9 / */
	{ 0x18, 0x2d }, { 0x0c, 0x2e }, { 0x12, 0x2f }, { 0x13, 0x5d },	/* u i o p -> 4 5 6 * */
	{ 0x0d, 0x1d }, { 0x0e, 0x1e }, { 0x0f, 0x1f }, { 0x33, 0x4a },	/* j k l ; -> 1 2 3 - */
	{ 0x10, 0x0f }, { 0x37, 0x3c }, { 0x38, 0x5e },			/* m . / -> 0 . + */
	{ 0, 0 }
};

/* Fn + key -> another raw key */
static const struct map fn_raw_map[] = {
	{ 0x52, 0x48 }, { 0x51, 0x49 },		/* up, down -> page up, page down */
	{ 0x50, 0x70 }, { 0x4f, 0x71 },		/* left, right -> home, end */
	{ 0x2a, 0x46 },				/* delete (backspace) -> forward delete */
	{ 0, 0 }
};

/* the F-keys' printed functions -> HID consumer usage */
static const struct map fn_consumer_map[] = {
	{ 0x3a, 0x70 }, { 0x3b, 0x6f },		/* F1, F2: display brightness down, up */
	{ 0x3c, 0xe2 }, { 0x3d, 0xea }, { 0x3e, 0xe9 },	/* F3-F5: mute, volume down, up */
	{ 0x41, 0x7c }, { 0x42, 0x7a }, { 0x43, 0x79 },	/* F8-F10: keyboard light off, down, up */
	{ 0, 0 }
};

#define USAGE_CAPSLOCK 0x39
#define USAGE_F6       0x3f
#define CONSUMER_EJECT 0xb8

enum { K_NONE, K_RAW, K_CONSUMER };

struct key {
	uint8 usage, kind;
	uint16 code;
};

struct ctx {
	struct USBSysIFace *IUSBSys;
	struct IORequest *usbreq;	/* the start message's request */
	struct UsbEndPoint *ep0;
	struct IOStdReq *inreq;
	struct TimeRequest *timereq;
	int timer_pending;
	uint16 quals;			/* modifier and lock qualifiers */
	uint8 prev_mods;
	uint8 caps, numlock;
	uint8 fkeys_first;		/* plain F1-F10 are function keys, Fn gives what is printed */
	struct key down[6];
	uint8 prev1code, prev1qual, prev2code, prev2qual;
	uint16 repeat;			/* raw key being repeated, or NOKEY */
};

static uint16 lookup(const struct map *m, uint8 usage)
{
	for (; m->usage; m++)
		if (m->usage == usage)
			return m->code;
	return NOKEY;
}

static int is_keypad(uint16 raw)
{
	return raw == 0x0f || (raw >= 0x1d && raw <= 0x1f) || (raw >= 0x2d && raw <= 0x2f) ||
	    (raw >= 0x3c && raw <= 0x3f) || raw == 0x43 || raw == 0x4a || (raw >= 0x5a && raw <= 0x5e);
}

/* ---- events ---- */

static void send_event(struct ctx *c, struct InputEvent *ev)
{
	c->inreq->io_Command = IND_ADDEVENT;
	c->inreq->io_Flags = 0;
	c->inreq->io_Data = ev;
	c->inreq->io_Length = sizeof(*ev);
	IExec->DoIO((struct IORequest *)c->inreq);
}

static void send_raw(struct ctx *c, uint16 raw, int up, int repeat)
{
	struct InputEvent ev;
	uint16 q = c->quals | IEQUALIFIER_RELATIVEMOUSE;

	if (is_keypad(raw))
		q |= IEQUALIFIER_NUMERICPAD;
	if (repeat)
		q |= IEQUALIFIER_REPEAT;
	ev.ie_NextEvent = NULL;
	ev.ie_Class = IECLASS_RAWKEY;
	ev.ie_SubClass = 0;
	ev.ie_Code = raw | (up ? IECODE_UP_PREFIX : 0);
	ev.ie_Qualifier = q;
	ev.ie_Prev1DownCode = c->prev1code;
	ev.ie_Prev1DownQual = c->prev1qual;
	ev.ie_Prev2DownCode = c->prev2code;
	ev.ie_Prev2DownQual = c->prev2qual;
	ev.ie_TimeStamp.Seconds = 0;
	ev.ie_TimeStamp.Microseconds = 0;
	if (!up && !repeat) {
		c->prev2code = c->prev1code;
		c->prev2qual = c->prev1qual;
		c->prev1code = (uint8)raw;
		c->prev1qual = (uint8)q;
	}
	send_event(c, &ev);
}

static void send_consumer(struct ctx *c, uint16 usage, int up)
{
	struct InputEvent ev;

	ev.ie_NextEvent = NULL;
	ev.ie_Class = IECLASS_EXTENDEDRAWKEY;
	ev.ie_SubClass = up ? IESUBCLASS_HID_CONSUMER_UP_RAWKEY : IESUBCLASS_HID_CONSUMER_DOWN_RAWKEY;
	ev.ie_Code = usage;
	ev.ie_Qualifier = c->quals | IEQUALIFIER_RELATIVEMOUSE;
	ev.ie_EventAddress = NULL;
	ev.ie_TimeStamp.Seconds = 0;
	ev.ie_TimeStamp.Microseconds = 0;
	send_event(c, &ev);
}

/* ---- key repeat ---- */

static void stop_repeat(struct ctx *c)
{
	if (c->timer_pending) {
		if (!IExec->CheckIO((struct IORequest *)c->timereq))
			IExec->AbortIO((struct IORequest *)c->timereq);
		IExec->WaitIO((struct IORequest *)c->timereq);
		c->timer_pending = 0;
	}
	c->repeat = NOKEY;
}

/* Arm the timer with input.device's repeat threshold or period. */
static void arm_repeat(struct ctx *c, uint16 command)
{
	struct TimeRequest ask;
	uint32 s = 0, us = 0;

	ask.Request = *(struct IORequest *)c->inreq;
	ask.Request.io_Command = command;
	ask.Request.io_Flags = IOF_QUICK;
	ask.Time.Seconds = 0;
	ask.Time.Microseconds = 0;
	if (!IExec->DoIO(&ask.Request)) {
		s = ask.Time.Seconds;
		us = ask.Time.Microseconds;
	}
	if (s == 0 && us < 10000) {	/* no answer, or too fast to be meant */
		s = 0;
		us = command == IND_GETTHRESH ? 500000 : 50000;
	}
	c->timereq->Request.io_Command = TR_ADDREQUEST;
	c->timereq->Time.Seconds = s;
	c->timereq->Time.Microseconds = us;
	IExec->SendIO((struct IORequest *)c->timereq);
	c->timer_pending = 1;
}

static void start_repeat(struct ctx *c, uint16 raw)
{
	stop_repeat(c);
	c->repeat = raw;
	arm_repeat(c, IND_GETTHRESH);
}

/* ---- LEDs ---- */

static void set_leds(struct ctx *c)
{
	uint8 led = (c->numlock ? 1 : 0) | (c->caps ? 2 : 0);
	int32 err = c->IUSBSys->USBEPControlXfer(c->usbreq, c->ep0, 0x09 /* SET_REPORT */,
	    USBSDT_DIR_HOSTTODEV | USBSDT_TYP_CLASS | USBSDT_REC_INTERFACE,
	    0x0200 /* output report, id 0 */, 0 /* keyboard interface */, &led, 1, TAG_DONE);

	if (err)
		DBG("LED report %02lx failed, error %ld\n", (uint32)led, err);
}

/* ---- the keyboard report ---- */

static void key_down(struct ctx *c, struct key *k, uint8 usage, int fn)
{
	uint16 code;
	/* F1-F10: what is printed on the key, or the function key?  As on a
	   Mac, the printed function comes first and Fn gives the F-key,
	   unless the user asked for the opposite. */
	int special = (usage >= 0x3a && usage <= 0x43) ? (c->fkeys_first ? fn : !fn) : 0;

	k->usage = usage;
	k->kind = K_NONE;
	k->code = 0;

	if (usage == USAGE_CAPSLOCK) {
		c->caps = !c->caps;
		if (c->caps)
			c->quals |= IEQUALIFIER_CAPSLOCK;
		else
			c->quals &= ~IEQUALIFIER_CAPSLOCK;
		set_leds(c);
		k->kind = K_RAW;
		k->code = 0x62;
		send_raw(c, 0x62, 0, 0);
		return;
	}
	if (special && usage == USAGE_F6) {
		c->numlock = !c->numlock;
		set_leds(c);
		return;
	}
	if (special && (code = lookup(fn_consumer_map, usage)) != NOKEY) {
		k->kind = K_CONSUMER;
		k->code = code;
		send_consumer(c, code, 0);
		return;
	}
	code = NOKEY;
	if (fn)
		code = lookup(fn_raw_map, usage);
	if (code == NOKEY && (fn || c->numlock))
		code = lookup(pad_map, usage);
	if (code == NOKEY && usage < sizeof(usage_to_raw))
		code = usage_to_raw[usage];
	if (code == NOKEY)
		return;
	k->kind = K_RAW;
	k->code = code;
	send_raw(c, code, 0, 0);
	start_repeat(c, code);
}

static void key_up(struct ctx *c, struct key *k)
{
	if (k->kind == K_RAW) {
		if (c->repeat == k->code)
			stop_repeat(c);
		send_raw(c, k->code, 1, 0);
	} else if (k->kind == K_CONSUMER) {
		send_consumer(c, k->code, 1);
	}
	k->usage = 0;
	k->kind = K_NONE;
}

static void do_report(struct ctx *c, const uint8 *r)
{
	int fn = r[7] & 1;
	uint8 changed = r[0] ^ c->prev_mods;
	int i, j;

	/* a keyboard that can't tell which keys are down says so in every slot */
	if (r[2] == 1 && r[3] == 1)
		return;

	for (i = 0; i < 8; i++) {
		if (!(changed & (1 << i)))
			continue;
		if (r[0] & (1 << i)) {
			c->quals |= mod_qual[i];
			send_raw(c, mod_raw[i], 0, 0);
		} else {
			/* both control keys share one qualifier */
			if (!(mod_qual[i] == IEQUALIFIER_CONTROL && (r[0] & 0x11)))
				c->quals &= ~mod_qual[i];
			send_raw(c, mod_raw[i], 1, 0);
		}
	}
	c->prev_mods = r[0];

	for (i = 0; i < 6; i++) {
		if (!c->down[i].usage)
			continue;
		for (j = 2; j < 7; j++)
			if (r[j] == c->down[i].usage)
				break;
		if (j == 7)
			key_up(c, &c->down[i]);
	}
	for (j = 2; j < 7; j++) {
		int free_slot = -1;

		if (r[j] < 4)
			continue;
		for (i = 0; i < 6; i++) {
			if (c->down[i].usage == r[j])
				break;
			if (!c->down[i].usage && free_slot < 0)
				free_slot = i;
		}
		if (i == 6 && free_slot >= 0)
			key_down(c, &c->down[free_slot], r[j], fn);
	}
}

/* ---- the driver process, one for each interface ---- */

/* ENV:pbkbd.fkeys = "function" makes plain F1-F10 function keys.  Read
 * when the keyboard is bound (boot, or USBCtrl RESTART). */
static int fkeys_first(void)
{
	struct Library *dosbase = IExec->OpenLibrary("dos.library", 50);
	struct DOSIFace *IDOS = dosbase ? (struct DOSIFace *)IExec->GetInterface(dosbase, "main", 1, NULL) : NULL;
	char buf[16];
	int r = 0;

	if (IDOS) {
		/* no "insert volume ENV:" requester if this runs before ENV: exists */
		APTR oldwin = IDOS->SetProcWindow((APTR)-1);

		buf[0] = 0;
		if (IDOS->GetVar("pbkbd.fkeys", buf, sizeof(buf), 0) > 0)
			r = (buf[0] | 0x20) == 'f';
		IDOS->SetProcWindow(oldwin);
		IExec->DropInterface((struct Interface *)IDOS);
	}
	if (dosbase)
		IExec->CloseLibrary(dosbase);
	return r;
}

static void run(struct USBFDStartupMsg *msg, struct USBSysIFace *IUSBSys, int keyboard)
{
	struct ctx ctx, *c = &ctx;
	struct MsgPort *usbport = msg->USBReq->io_Message.mn_ReplyPort;
	struct MsgPort *noteport = NULL, *auxport = NULL, *timerport = NULL;
	struct UsbInterface *ifc = NULL;
	struct UsbEndPoint *epin;
	struct USBIOReq *io = NULL;
	struct Message *m;
	uint8 report[8];
	uint32 usbsig, notesig, timersig, got;
	int i, pending = 0, running = 1, errors = 0, input_open = 0, timer_open = 0;
	uint8 eject_down = 0;

	for (i = 0; i < (int)sizeof(ctx); i++)
		((uint8 *)c)[i] = 0;
	c->IUSBSys = IUSBSys;
	c->usbreq = msg->USBReq;
	c->repeat = NOKEY;
	if (keyboard)
		c->fkeys_first = fkeys_first();

	noteport = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
	auxport = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);	/* input.device replies */
	timerport = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
	if (!noteport || !auxport || !timerport || !usbport)
		goto out;
	c->inreq = IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct IOStdReq),
	    ASOIOR_ReplyPort, auxport, TAG_DONE);
	c->timereq = IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct TimeRequest),
	    ASOIOR_ReplyPort, timerport, TAG_DONE);
	if (!c->inreq || !c->timereq)
		goto out;
	if (IExec->OpenDevice("input.device", 0, (struct IORequest *)c->inreq, 0))
		goto out;
	input_open = 1;
	if (IExec->OpenDevice("timer.device", UNIT_MICROHZ, (struct IORequest *)c->timereq, 0))
		goto out;
	timer_open = 1;

	ifc = IUSBSys->USBClaimInterface(msg->Object, (APTR)1, noteport);
	if (!ifc) {
		DBG("can't claim the %s interface\n", keyboard ? "keyboard" : "eject");
		goto out;
	}
	c->ep0 = IUSBSys->USBGetEndPoint(NULL, ifc, 0);
	epin = IUSBSys->USBGetEndPoint(NULL, ifc, keyboard ? 0x83 : 0x84);
	io = IUSBSys->USBAllocRequest(msg->USBReq, TAG_DONE);
	if (!c->ep0 || !epin || !io) {
		DBG("no endpoint or request (%p %p %p)\n", c->ep0, epin, io);
		goto out;
	}
	DBG("%s interface claimed\n", keyboard ? "keyboard" : "eject");
	if (keyboard) {
		/* After a cold boot the boot keyboard driver has had the keyboard
		   first and left it in the HID boot protocol, whose reports have a
		   sixth key where the Fn byte is.  Ask for the report protocol. */
		int32 err = IUSBSys->USBEPControlXfer(msg->USBReq, c->ep0, 0x0b /* SET_PROTOCOL */,
		    USBSDT_DIR_HOSTTODEV | USBSDT_TYP_CLASS | USBSDT_REC_INTERFACE,
		    1 /* report protocol */, 0 /* keyboard interface */, NULL, 0, TAG_DONE);

		if (err)
			DBG("SET_PROTOCOL failed, error %ld\n", err);
		set_leds(c);	/* both lights off */
	}

	usbsig = 1UL << usbport->mp_SigBit;
	notesig = 1UL << noteport->mp_SigBit;
	timersig = 1UL << timerport->mp_SigBit;

	while (running) {
		if (!pending) {
			io->io_Command = CMD_READ;
			io->io_EndPoint = epin;
			io->io_Data = report;
			io->io_Length = keyboard ? 8 : 1;
			io->io_SetupData = NULL;
			io->io_SetupLength = 0;
			IExec->SendIO((struct IORequest *)io);
			pending = 1;
		}
		got = IExec->Wait(usbsig | notesig | timersig);

		if (got & notesig) {
			while ((m = IExec->GetMsg(noteport))) {
				uint16 type = ((struct USBNotifyMsg *)m)->Type;

				if (type == USBNM_TYPE_INTERFACEDETACH || type == USBNM_TYPE_FUNCTIONDETACH)
					running = 0;
				IExec->ReplyMsg(m);
			}
		}
		if ((got & timersig) && c->timer_pending && IExec->CheckIO((struct IORequest *)c->timereq)) {
			IExec->WaitIO((struct IORequest *)c->timereq);
			c->timer_pending = 0;
			if (c->repeat != NOKEY && running) {
				send_raw(c, c->repeat, 0, 1);
				arm_repeat(c, IND_GETPERIOD);
			}
		}
		if ((got & usbsig) && pending && IExec->CheckIO((struct IORequest *)io)) {
			IExec->WaitIO((struct IORequest *)io);
			pending = 0;
			if (io->io_Error) {
				DBG("read error %ld\n", (int32)io->io_Error);
				if (++errors > 4)
					running = 0;
			} else if (keyboard) {
				errors = 0;
				if (io->io_Actual >= 8)
					do_report(c, report);
			} else {
				errors = 0;
				if (io->io_Actual >= 1 && !report[0] != !eject_down) {
					eject_down = report[0] != 0;
					send_consumer(c, CONSUMER_EJECT, !eject_down);
				}
			}
		}
	}

	/* leave no key held down */
	stop_repeat(c);
	for (i = 0; i < 6; i++)
		if (c->down[i].usage)
			key_up(c, &c->down[i]);
	for (i = 0; i < 8; i++)
		if (c->prev_mods & (1 << i)) {
			c->quals &= ~mod_qual[i];
			send_raw(c, mod_raw[i], 1, 0);
		}
	if (eject_down)
		send_consumer(c, CONSUMER_EJECT, 1);
	DBG("%s interface released\n", keyboard ? "keyboard" : "eject");
out:
	if (io) {
		if (pending) {
			if (!IExec->CheckIO((struct IORequest *)io))
				IExec->AbortIO((struct IORequest *)io);
			IExec->WaitIO((struct IORequest *)io);
		}
		IUSBSys->USBFreeRequest(io);
	}
	if (ifc)
		IUSBSys->USBDeclaimInterface(ifc);
	if (timer_open) {
		stop_repeat(c);
		IExec->CloseDevice((struct IORequest *)c->timereq);
	}
	if (input_open)
		IExec->CloseDevice((struct IORequest *)c->inreq);
	if (c->timereq)
		IExec->FreeSysObject(ASOT_IOREQUEST, c->timereq);
	if (c->inreq)
		IExec->FreeSysObject(ASOT_IOREQUEST, c->inreq);
	if (noteport) {
		while ((m = IExec->GetMsg(noteport)))
			IExec->ReplyMsg(m);
		IExec->FreeSysObject(ASOT_PORT, noteport);
	}
	if (auxport)
		IExec->FreeSysObject(ASOT_PORT, auxport);
	if (timerport)
		IExec->FreeSysObject(ASOT_PORT, timerport);
}

/* ---- the function driver interface ---- */

struct USBFDIFace;

static uint32 fd_obtain(struct Interface *Self) { return ++Self->Data.RefCount; }
static uint32 fd_release(struct Interface *Self) { return --Self->Data.RefCount; }

static void fd_getattrsa(struct USBFDIFace *Self, struct TagItem *tags)
{
}

static void fd_getattrs(struct USBFDIFace *Self, ...)
{
}

static int32 fd_runfunction(struct USBFDIFace *Self, struct USBFDStartupMsg *msg)
{
	return USBERR_UNSUPPORTED;
}

static int32 fd_runinterface(struct USBFDIFace *Self, struct USBFDStartupMsg *msg)
{
	struct USBBusIntDsc *id;
	struct USBSysIFace *IUSBSys;
	int keyboard;

	if (!msg || !msg->Object || !msg->Descriptor || !msg->USBReq)
		return USBERR_UNSUPPORTED;
	id = (struct USBBusIntDsc *)msg->Descriptor;
	if (id->id_Class != 3)
		return USBERR_UNSUPPORTED;
	if (id->id_Subclass == 1 && id->id_Protocol == 1)
		keyboard = 1;
	else if (id->id_Subclass == 0 && id->id_Protocol == 0)
		keyboard = 0;
	else
		return USBERR_UNSUPPORTED;	/* the trackpad stays with its own driver */

	IUSBSys = (struct USBSysIFace *)IExec->GetInterface((struct Library *)msg->USBReq->io_Device,
	    "main", 1, NULL);
	if (!IUSBSys)
		return USBERR_UNSUPPORTED;
	run(msg, IUSBSys, keyboard);
	IExec->DropInterface((struct Interface *)IUSBSys);
	return USBERR_NOERROR;
}

/* ---- the library ---- */

static struct Library *lib_open(struct LibraryManagerInterface *Self, uint32 version)
{
	struct Library *lib = Self->Data.LibBase;

	lib->lib_OpenCnt++;
	lib->lib_Flags &= ~LIBF_DELEXP;
	return lib;
}

static BPTR lib_expunge(struct LibraryManagerInterface *Self)
{
	struct PbBase *pb = (struct PbBase *)Self->Data.LibBase;
	BPTR seg;

	if (pb->lib.lib_OpenCnt) {
		pb->lib.lib_Flags |= LIBF_DELEXP;
		return 0;
	}
	seg = pb->seglist;
	IExec->Remove(&pb->lib.lib_Node);
	IExec->DeleteLibrary(&pb->lib);
	return seg;
}

static BPTR lib_close(struct LibraryManagerInterface *Self)
{
	struct Library *lib = Self->Data.LibBase;

	if (lib->lib_OpenCnt)
		lib->lib_OpenCnt--;
	if (!lib->lib_OpenCnt && (lib->lib_Flags & LIBF_DELEXP))
		return lib_expunge(Self);
	return 0;
}

static uint32 mgr_obtain(struct LibraryManagerInterface *Self) { return ++Self->Data.RefCount; }
static uint32 mgr_release(struct LibraryManagerInterface *Self) { return --Self->Data.RefCount; }

static struct Library *lib_init(struct Library *libbase, BPTR seglist, struct ExecIFace *ie)
{
	struct PbBase *pb = (struct PbBase *)libbase;

	IExec = ie;
	pb->seglist = seglist;
	pb->lib.lib_Node.ln_Type = NT_LIBRARY;
	pb->lib.lib_Node.ln_Pri = 0;
	pb->lib.lib_Node.ln_Name = (STRPTR)LIBNAME;
	pb->lib.lib_Flags = LIBF_SUMUSED | LIBF_CHANGED;
	pb->lib.lib_Version = VERSION;
	pb->lib.lib_Revision = REVISION;
	pb->lib.lib_IdString = (STRPTR)VSTRING;
	return libbase;
}

static const APTR mgr_vectors[] = {
	(APTR)mgr_obtain,
	(APTR)mgr_release,
	NULL,
	NULL,
	(APTR)lib_open,
	(APTR)lib_close,
	(APTR)lib_expunge,
	NULL,
	(APTR)-1
};

static const struct TagItem mgr_tags[] = {
	{ MIT_Name,        (Tag)"__library" },
	{ MIT_VectorTable, (Tag)mgr_vectors },
	{ MIT_Version,     1 },
	{ TAG_DONE,        0 }
};

static const APTR main_vectors[] = {
	(APTR)fd_obtain,
	(APTR)fd_release,
	NULL,
	NULL,
	(APTR)fd_getattrsa,
	(APTR)fd_getattrs,
	(APTR)fd_runfunction,
	(APTR)fd_runinterface,
	(APTR)-1
};

static const struct TagItem main_tags[] = {
	{ MIT_Name,        (Tag)"main" },
	{ MIT_VectorTable, (Tag)main_vectors },
	{ MIT_Version,     1 },
	{ TAG_DONE,        0 }
};

static const CONST_APTR lib_interfaces[] = { mgr_tags, main_tags, NULL };

static const struct TagItem lib_create_tags[] = {
	{ CLT_DataSize,   sizeof(struct PbBase) },
	{ CLT_InitFunc,   (Tag)lib_init },
	{ CLT_Interfaces, (Tag)lib_interfaces },
	{ TAG_DONE,       0 }
};

static const struct Resident rom_tag __attribute__((used)) = {
	RTC_MATCHWORD,
	(struct Resident *)&rom_tag,
	(APTR)(&rom_tag + 1),
	RTF_NATIVE | RTF_AUTOINIT,
	VERSION,
	NT_LIBRARY,
	0,
	(STRPTR)LIBNAME,
	(STRPTR)VSTRING,
	(APTR)lib_create_tags
};
