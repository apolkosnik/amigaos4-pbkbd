/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * MediaKeys - a commodity that acts on the HID consumer keys a keyboard
 * driver sends as IECLASS_EXTENDEDRAWKEY events (pbkbd.usbfd does, for
 * the PowerBook's Fn+F-keys and its eject key):
 *
 *   volume up, volume down, mute   the master volume of the macmini.audio
 *                                  AHI driver (6.6 or later; g5.audio on a
 *                                  Power Mac G5)
 *   brightness up, down            the panel backlight level in a Mobility
 *                                  Radeon (PowerBook G4)
 *   keyboard light off, down, up   the PowerBook's light controller
 *   eject                          TD_EJECT to the drive behind CD0:
 *
 * On a Power Mac G5 the brightness and keyboard light keys are left alone:
 * the registers behind them belong to other chips there.
 *
 * Start it from S:User-Startup (Run >NIL:) or WBStartup.  Tooltypes / arguments:
 *   CDDEVICE=<dos device>   the drive to eject, default CD0
 *   VERBOSE                 log what it does to RAM:MediaKeys.log (Shell only)
 *   NOHOTKEYS               no Ctrl-Alt hot keys (cursor keys: volume and
 *                           brightness, M: mute, E: eject)
 *   AUTOLIGHT               PowerBook5,7: the display follows the light in the
 *                           room, and the keyboard is lit in the dark (autolight.h)
 *   FKEYS                   F10, F11, F12 without a qualifier: mute, volume
 *                           down, volume up, as printed on Apple's aluminium
 *                           USB keyboard, which sends plain function keys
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
#include <intuition/intuition.h>
#include <intuition/screens.h>
#include <graphics/rastport.h>
#include <graphics/text.h>
#include <proto/intuition.h>
#include <proto/graphics.h>
#include <interfaces/ahi_sub.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char version[] __attribute__((used)) = "$VER: MediaKeys 1.13 (31.12.2026)";

#define KEY_VOLUP   0xe9
#define KEY_VOLDOWN 0xea
#define KEY_MUTE    0xe2
#define KEY_EJECT   0xb8
#define KEY_BRIGHTUP   0x6f
#define KEY_BRIGHTDOWN 0x70
#define KEY_KBDUP      0x79
#define KEY_KBDDOWN    0x7a
#define KEY_KBDTOGGLE  0x7c
#define KEY_RESTORE    0xfff	/* not a key: put back the level saved before the last boot */

#define REPEAT_FIRST 400000	/* microseconds a volume key is held before it repeats */
#define REPEAT_NEXT  120000

struct Library *CxBase, *IconBase;
struct CommoditiesIFace *ICommodities;
struct IconIFace *IIcon;
struct Library *ApplicationBase;
struct ApplicationIFace *IApplication;
struct Library *IntuitionBase, *GfxBase;
struct IntuitionIFace *IIntuition;
struct GraphicsIFace *IGraphics;
static uint32 appid;

static int verbose;
static char cddevice[32] = "CD0";

/* ---- the input handler: takes the consumer keys out of the stream ---- */

static struct Task *maintask;
static uint32 keysig;
static volatile uint16 keyq[32];	/* usage, bit 15 = released */
static volatile uint32 keyhead, keytail;
static volatile int active = 1;

/* A Power Mac G5 (PowerPC 970).  No panel and no light controller there:
 * the X1950 has something else at the panel's registers, and 0xF8001000 is
 * the G5's own system controller. */
static int g5;

static int is_g5(void)
{
	uint32 pvr;
	APTR sys = IExec->SuperState();

	__asm__ volatile ("mfspr %0,287" : "=r" (pvr));
	if (sys)
		IExec->UserState(sys);
	pvr >>= 16;
	return pvr == 0x39 || pvr == 0x3c || pvr == 0x44 || pvr == 0x45;
}

static int wanted(uint16 usage)
{
	if (usage == KEY_VOLUP || usage == KEY_VOLDOWN || usage == KEY_MUTE || usage == KEY_EJECT)
		return 1;
	if (g5)
		return 0;
	return usage == KEY_BRIGHTUP || usage == KEY_BRIGHTDOWN ||
	    usage == KEY_KBDUP || usage == KEY_KBDDOWN || usage == KEY_KBDTOGGLE;
}

/* Hot keys, for keyboards without such keys: Ctrl-Alt with these. */
static int hotkeys = 1;
static const struct { uint8 raw; uint16 usage; } hotmap[] = {
	{ 0x4c, KEY_VOLUP },		/* cursor up */
	{ 0x4d, KEY_VOLDOWN },		/* cursor down */
	{ 0x4e, KEY_BRIGHTUP },		/* cursor right */
	{ 0x4f, KEY_BRIGHTDOWN },	/* cursor left */
	{ 0x37, KEY_MUTE },		/* M */
	{ 0x12, KEY_EJECT },		/* E */
};
static int fkeys;			/* FKEYS: these without a qualifier */
static const struct { uint8 raw; uint16 usage; } fkeymap[] = {
	{ 0x59, KEY_MUTE },		/* F10 */
	{ 0x4b, KEY_VOLDOWN },		/* F11 */
	{ 0x6f, KEY_VOLUP },		/* F12 */
};
static uint8 hotdown = 0xff;	/* the raw code of the hot key that is down, 0xff = none */
static uint16 hotusage;		/* and what it does */

static void put_key(uint16 k)
{
	if (keyhead - keytail < 32) {
		keyq[keyhead & 31] = k;
		keyhead++;
	}
	IExec->Signal(maintask, keysig);
}

/* what a key does as a hot key, 0 = nothing */
static uint16 hot_usage(uint8 raw, uint16 q)
{
	unsigned i;

	if (q & (IEQUALIFIER_LSHIFT | IEQUALIFIER_RSHIFT | IEQUALIFIER_LCOMMAND | IEQUALIFIER_RCOMMAND))
		return 0;
	if ((q & IEQUALIFIER_CONTROL) && (q & (IEQUALIFIER_LALT | IEQUALIFIER_RALT))) {
		for (i = 0; hotkeys && i < sizeof(hotmap) / sizeof(hotmap[0]); i++)
			if (hotmap[i].raw == raw && wanted(hotmap[i].usage))
				return hotmap[i].usage;
	} else if (!(q & (IEQUALIFIER_CONTROL | IEQUALIFIER_LALT | IEQUALIFIER_RALT))) {
		for (i = 0; fkeys && i < sizeof(fkeymap) / sizeof(fkeymap[0]); i++)
			if (fkeymap[i].raw == raw)
				return fkeymap[i].usage;
	}
	return 0;
}

static int hotkey(struct InputEvent *ev)
{
	uint8 raw = ev->ie_Code & 0x7f;
	uint16 usage;

	if (ev->ie_Code & IECODE_UP_PREFIX) {
		/* the release counts whatever the qualifiers are by now */
		if (raw != hotdown)
			return 0;
		hotdown = 0xff;
		put_key(hotusage | 0x8000);
		return 1;
	}
	if ((ev->ie_Qualifier & IEQUALIFIER_REPEAT) && raw == hotdown)
		return 1;		/* MediaKeys repeats by itself */
	if (!(usage = hot_usage(raw, ev->ie_Qualifier)))
		return 0;
	if (!(ev->ie_Qualifier & IEQUALIFIER_REPEAT)) {
		if (hotdown != 0xff && hotdown != raw)
			put_key(hotusage | 0x8000);
		hotdown = raw;
		hotusage = usage;
		put_key(usage);
	}
	return 1;
}

static struct InputEvent *handler(struct InputEvent *list, APTR data)
{
	struct InputEvent *ev;

	for (ev = list; ev; ev = ev->ie_NextEvent) {
		int up;

		if (active && (hotkeys || fkeys) && ev->ie_Class == IECLASS_RAWKEY && hotkey(ev)) {
			ev->ie_Class = IECLASS_NULL;
			continue;
		}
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
		put_key(ev->ie_Code | (up ? 0x8000 : 0));
		ev->ie_Class = IECLASS_NULL;
	}
	return list;
}

/* ---- the levels are kept in environment variables across boots ---- */

#define VAR_VOLUME     "MediaKeys.volume"
#define VAR_BRIGHTNESS "MediaKeys.brightness"
#define VAR_KEYLIGHT   "MediaKeys.keylight"

static int32 set_volume = -1, set_brightness = -1;	/* what the keys last set, -1 = nothing */
static int32 kept_volume = -1, kept_brightness = -1;	/* what is in the variables */
static int32 set_keylight = -1, kept_keylight = -1;	/* keyboard light, in steps 0-6 */
#define VAR_AUTOLIGHT  "MediaKeys.autolight"
static int32 set_auto = -1, kept_auto = -1;	/* AUTOLIGHT: what the keys added to its level, + 256 */

static int32 load_level(const char *name)
{
	char buf[16];
	char *end;
	long v;

	if (IDOS->GetVar(name, buf, sizeof(buf), GVF_GLOBAL_ONLY) <= 0)
		return -1;
	v = strtol(buf, &end, 10);
	return end != buf && v >= 0 && v <= 0x10000 ? v : -1;
}

static void keep_levels(void)
{
	char buf[16];

	if (set_volume >= 0 && set_volume != kept_volume) {
		sprintf(buf, "%ld", (long)set_volume);
		IDOS->SetVar(VAR_VOLUME, buf, -1, GVF_GLOBAL_ONLY | GVF_SAVE_VAR);
		kept_volume = set_volume;
	}
	if (set_brightness >= 0 && set_brightness != kept_brightness) {
		sprintf(buf, "%ld", (long)set_brightness);
		IDOS->SetVar(VAR_BRIGHTNESS, buf, -1, GVF_GLOBAL_ONLY | GVF_SAVE_VAR);
		kept_brightness = set_brightness;
	}
	if (set_keylight >= 0 && set_keylight != kept_keylight) {
		sprintf(buf, "%ld", (long)set_keylight);
		IDOS->SetVar(VAR_KEYLIGHT, buf, -1, GVF_GLOBAL_ONLY | GVF_SAVE_VAR);
		kept_keylight = set_keylight;
	}
	if (set_auto >= 0 && set_auto != kept_auto) {
		sprintf(buf, "%ld", (long)set_auto);
		IDOS->SetVar(VAR_AUTOLIGHT, buf, -1, GVF_GLOBAL_ONLY | GVF_SAVE_VAR);
		kept_auto = set_auto;
	}
}


/* ---- what a key did, shown on the screen ----
 *
 * A small window without border in the lower part of the Workbench
 * screen, redrawn in place while a key is held and closed OSD_TIME after
 * the last change.  Ringhio's bubbles close and open again at every
 * change, they are only used if the window cannot be opened.
 */
#define OSD_TIME 1500000	/* microseconds */

static struct Window *osdwin;
static struct TimeRequest *osdtr;	/* set up in main, replies to the timer port */
static int osd_pending;

static void osd_close(void)
{
	if (osdwin)
		IIntuition->CloseWindow(osdwin);
	osdwin = NULL;
}

static int osd_show(const char *title, const char *text)
{
	struct RastPort *rp;
	struct TextFont *tf;
	int32 w, h, x;

	if (!IIntuition || !IGraphics || !osdtr)
		return 0;
	if (!osdwin) {
		struct Screen *scr = IIntuition->LockPubScreen(NULL);

		if (!scr)
			return 0;
		tf = scr->RastPort.Font;
		w = (tf ? tf->tf_XSize : 8) * 40 + 24;
		h = (tf ? tf->tf_YSize : 8) * 2 + 20;
		if (w > scr->Width)
			w = scr->Width;
		osdwin = IIntuition->OpenWindowTags(NULL, WA_PubScreen, scr,
		    WA_Left, (scr->Width - w) / 2, WA_Top, scr->Height - scr->Height / 5 - h,
		    WA_Width, w, WA_Height, h, WA_Borderless, TRUE, WA_Activate, FALSE,
		    WA_ToolBox, TRUE, WA_StayTop, TRUE, WA_RMBTrap, TRUE, WA_SmartRefresh, TRUE,
		    TAG_DONE);
		IIntuition->UnlockPubScreen(NULL, scr);
		if (!osdwin)
			return 0;
	}
	rp = osdwin->RPort;
	tf = rp->Font;
	w = osdwin->Width;
	h = osdwin->Height;
	IGraphics->SetDrMd(rp, JAM2);
	IGraphics->SetAPen(rp, 1);
	IGraphics->RectFill(rp, 0, 0, w - 1, h - 1);
	IGraphics->SetAPen(rp, 2);
	IGraphics->RectFill(rp, 2, 2, w - 3, h - 3);
	IGraphics->SetAPen(rp, 1);
	IGraphics->SetBPen(rp, 2);
	x = (w - IGraphics->TextLength(rp, title, strlen(title))) / 2;
	IGraphics->Move(rp, x > 6 ? x : 6, 7 + tf->tf_Baseline);
	IGraphics->Text(rp, title, strlen(title));
	x = (w - IGraphics->TextLength(rp, text, strlen(text))) / 2;
	IGraphics->Move(rp, x > 6 ? x : 6, 13 + tf->tf_YSize + tf->tf_Baseline);
	IGraphics->Text(rp, text, strlen(text));

	if (osd_pending) {
		if (!IExec->CheckIO((struct IORequest *)osdtr))
			IExec->AbortIO((struct IORequest *)osdtr);
		IExec->WaitIO((struct IORequest *)osdtr);
	}
	osdtr->Request.io_Command = TR_ADDREQUEST;
	osdtr->Time.Seconds = OSD_TIME / 1000000;
	osdtr->Time.Microseconds = OSD_TIME % 1000000;
	IExec->SendIO((struct IORequest *)osdtr);
	osd_pending = 1;
	return 1;
}

static void notify(const char *title, const char *text)
{
	uint32 r;

	if (osd_show(title, text))
		return;
	if (!IApplication || !appid)
		return;
	r = IApplication->Notify(appid, APPNOTIFY_Title, title, APPNOTIFY_Text, text,
	    APPNOTIFY_Update, TRUE, APPNOTIFY_PubScreenName, "FRONT", TAG_DONE);
	if (verbose && r > APPNOTIFY_OK_APPREGISTERED)
		printf("notification failed, code %lu\n", (unsigned long)r);
}

/* "80%  |||||||||||||||||....  -12 dB" for a volume, 0x10000 = 0 dB, in 3 dB steps */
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
	buf += sprintf(buf, "%d%%  ", (21 - steps) * 100 / 21);
	for (i = 21; i > 0; i--)
		*buf++ = i > steps ? '|' : '.';
	sprintf(buf, "  %d dB", -3 * steps);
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
	struct Library *base = IExec->OpenLibrary(g5 ? "g5.audio" : "macmini.audio", 6);
	struct AHIsubIFace *isub;
	int32 vol, min, now;

	if (!base)
		base = IExec->OpenLibrary(g5 ? "DEVS:AHI/g5.audio" : "DEVS:AHI/macmini.audio", 6);
	isub = base ? (struct AHIsubIFace *)IExec->GetInterface(base, "main", 1, NULL) : NULL;
	if (!isub) {
		if (verbose)
			printf("no %s driver\n", g5 ? "g5.audio" : "macmini.audio");
		if (key != KEY_RESTORE)
			notify("Volume", g5 ? "No g5.audio driver" : "No macmini.audio driver (6.6 or later)");
		goto out;
	}
	min = isub->AHIsub_HardwareControl(MMAC_MasterVolume_Min, 0, NULL);
	if (min <= 0 || min >= 0x10000) {
		if (verbose)
			printf("the audio driver has no master volume (%ld)\n", (long)min);
		if (key != KEY_RESTORE)
			notify("Volume", "This audio hardware has no volume control");
		goto out;
	}
	vol = isub->AHIsub_HardwareControl(MMAC_MasterVolume_Query, 0, NULL);
	now = vol;
	switch (key) {
	case KEY_RESTORE:
		now = kept_volume;
		if (now != 0 && now < min)
			now = min;
		break;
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
	if (key != KEY_RESTORE) {
		set_volume = now;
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
			if (key == KEY_RESTORE)
				now = kept_brightness;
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
			p += sprintf(p, "%d%%  ", (now * 100 + 127) / 255);
			for (i = 1; i <= 15; i++)
				*p++ = i * BRIGHT_STEP <= now ? '|' : '.';
			*p = 0;
			if (key != KEY_RESTORE) {
				set_brightness = now;
				notify("Brightness", text);
			}
			done = 1;
		}
	}
	if (!done) {
		if (verbose)
			printf("no Radeon flat panel found\n");
		if (key != KEY_RESTORE)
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

/* ---- keyboard light: the PowerBook's light controller ----
 *
 * "lmu-micro" (compatible "lmu-controller") at I2C address 0x84 on bus 0
 * of the Uni-North I2C cell at 0xF8001000 (registers 0x10 apart, in the
 * low byte of each word).  The transfer follows Open Firmware's own
 * write-i2c: mode 4, address, control 2 (start), then a byte at each
 * data interrupt and control 4 (stop) after the last.  The chip takes
 * command 01 followed by a 16-bit level for the keyboard light; that was
 * found by trying commands on a PowerBook5,7 (see README).  The chip is
 * not asked for the level, so the level is kept here, in 6 steps.
 *
 * Only a PowerBook's keyboard driver sends these keys, so the registers
 * are not touched on other machines.
 */
#define LMU_CELL  0xf8001003
#define LMU_ADDR  0x84

static uint8 lmu_rd(int r)
{
	uint8 v;
	uint32 a = LMU_CELL + r * 0x10;

	__asm__ volatile ("lbz %0,0(%1); eieio" : "=r" (v) : "b" (a) : "memory");
	return v;
}

static void lmu_wr(int r, uint8 v)
{
	uint32 a = LMU_CELL + r * 0x10;

	__asm__ volatile ("stb %0,0(%1); eieio" : : "r" (v), "b" (a) : "memory");
}

static uint8 lmu_wait(uint8 mask)
{
	int i;

	for (i = 0; i < 2000; i++) {
		uint8 isr = lmu_rd(3) & 0x0f;
		uint32 start, now;

		if (isr & mask)
			return isr;
		__asm__ volatile ("mftb %0" : "=r" (start));
		do
			__asm__ volatile ("mftb %0" : "=r" (now));
		while (now - start < 420);	/* about 10 microseconds */
	}
	return 0;
}

/* write len bytes to the light controller; the number acknowledged */
static int lmu_write(const uint8 *buf, int len)
{
	uint8 isr, oldmode;
	int n = 0;

	IExec->Forbid();
	oldmode = lmu_rd(0);
	lmu_wr(0, 0x04);		/* plain transfer, bus 0 */
	lmu_wr(5, LMU_ADDR);
	lmu_wr(3, 0x0f);
	lmu_wr(1, 0x02);		/* send the address */
	isr = lmu_wait(0x02);
	if ((isr & 0x02) && (lmu_rd(2) & 0x02)) {
		lmu_wr(7, buf[0]);
		lmu_wr(3, 0x02);
		while (n < len) {
			isr = lmu_wait(0x01 | 0x04);
			if (!(isr & 0x01))
				break;
			if (!(lmu_rd(2) & 0x02)) {
				lmu_wr(1, 0x04);
				lmu_wr(3, 0x01);
				break;
			}
			n++;
			if (n < len)
				lmu_wr(7, buf[n]);
			else
				lmu_wr(1, 0x04);	/* stop */
			lmu_wr(3, 0x01);
		}
	} else if (isr && !(isr & 0x04)) {
		lmu_wr(1, 0x04);
	}
	lmu_wait(0x04);
	lmu_wr(3, 0x0f);
	lmu_wr(0, oldmode);
	IExec->Permit();
	return n;
}

/* read the light controller; the number of bytes that came */
static int lmu_read(uint8 *buf, int len)
{
	uint8 isr, oldmode;
	int n = 0;

	IExec->Forbid();
	oldmode = lmu_rd(0);
	lmu_wr(0, 0x04);
	lmu_wr(5, LMU_ADDR | 1);
	lmu_wr(3, 0x0f);
	lmu_wr(1, 0x02 | (len > 1 ? 0x01 : 0));	/* send the address, acknowledge what comes */
	isr = lmu_wait(0x02);
	if ((isr & 0x02) && (lmu_rd(2) & 0x02)) {
		lmu_wr(3, 0x02);
		while (n < len) {
			isr = lmu_wait(0x01 | 0x04);
			if (!(isr & 0x01))
				break;
			buf[n++] = lmu_rd(7);
			if (n == len - 1)
				lmu_wr(1, 0);		/* not the last byte */
			else if (n == len)
				lmu_wr(1, 0x04);	/* stop */
			lmu_wr(3, 0x01);
		}
	} else if (isr && !(isr & 0x04)) {
		lmu_wr(1, 0x04);
	}
	lmu_wait(0x04);
	lmu_wr(3, 0x0f);
	lmu_wr(0, oldmode);
	IExec->Permit();
	return n;
}

#define KL_STEPS 6

/* a step of the keyboard light as the controller's level; 3 = taken */
static int keylight_put(int32 step)
{
	uint32 value = step > 0 ? 0x40u << step : 0;	/* below 0080 the keys stay dark */
	uint8 cmd[3];

	if (value > 0xff0)
		value = 0xff0;
	cmd[0] = 0x01;
	cmd[1] = value >> 8;
	cmd[2] = value & 0xff;
	return lmu_write(cmd, 3);
}

static int32 keylight_before = KL_STEPS / 2;	/* what the on/off key goes back to */

static void keylight(uint16 key)
{
	int32 level = set_keylight >= 0 ? set_keylight : kept_keylight >= 0 ? kept_keylight : 0, now = level;
	char text[64], *p = text;
	int i;

	switch (key) {
	case KEY_KBDUP:
		now = level + 1;
		break;
	case KEY_KBDDOWN:
		now = level - 1;
		break;
	case KEY_KBDTOGGLE:
		if (level > 0) {
			keylight_before = level;
			now = 0;
		} else {
			now = keylight_before;
		}
		break;
	}
	if (now > KL_STEPS)
		now = KL_STEPS;
	if (now < 0)
		now = 0;
	/* The light is full at 0ff0 and no brighter above it; ffff turns it
	 * off.  Each step doubles the level: smaller steps cannot be told
	 * apart at the bright end. */
	i = keylight_put(now);
	if (verbose)
		printf("keyboard light %ld -> %ld (%d bytes taken)\n", (long)level, (long)now, i);
	if (i != 3) {
		if (key != KEY_RESTORE)
			notify("Keyboard light", "The light controller does not answer");
		return;
	}
	if (key == KEY_RESTORE)
		return;
	set_keylight = now;
	if (now == 0) {
		strcpy(text, "Off");
	} else {
		p += sprintf(p, "%ld%%  ", (long)(now * 100 / KL_STEPS));
		for (i = 1; i <= KL_STEPS; i++)
			*p++ = i <= now ? '|' : '.';
		*p = 0;
	}
	notify("Keyboard light", text);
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
		{
			char text[64];

			sprintf(text, "No drive %s:", cddevice);
			notify("Eject", text);
		}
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
	} else {
		char text[64];

		if (verbose)
			printf("can't open %s unit %lu\n", devname, (unsigned long)unit);
		sprintf(text, "%s: can't open the drive", cddevice);
		notify("Eject", text);
	}
	if (io)
		IExec->FreeSysObject(ASOT_IOREQUEST, io);
	if (port)
		IExec->FreeSysObject(ASOT_PORT, port);
}

#include "autolight.h"

static void act(uint16 key)
{
	if (key != KEY_RESTORE && !wanted(key))
		return;
	if (key == KEY_EJECT)
		eject();
	else if (key == KEY_BRIGHTUP || key == KEY_BRIGHTDOWN)
		brightness(key);
	else if (key == KEY_KBDUP || key == KEY_KBDDOWN || key == KEY_KBDTOGGLE) {
		keylight(key);
		auto_keys_touched();
	}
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
			if (IIcon->FindToolType(dob->do_ToolTypes, "NOHOTKEYS"))
				hotkeys = 0;
			if (IIcon->FindToolType(dob->do_ToolTypes, "AUTOLIGHT"))
				autolight = 1;
			if (IIcon->FindToolType(dob->do_ToolTypes, "FKEYS"))
				fkeys = 1;
			IIcon->FreeDiskObject(dob);
		}
		IDOS->SetCurrentDir(old);
	} else {
		LONG args[5] = { 0, 0, 0, 0, 0 };
		struct RDArgs *rda = IDOS->ReadArgs("CDDEVICE/K,VERBOSE/S,NOHOTKEYS/S,FKEYS/S,AUTOLIGHT/S", args, NULL);

		if (rda) {
			if (args[0])
				strncpy(cddevice, (char *)args[0], sizeof(cddevice) - 1);
			verbose = args[1] != 0;
			hotkeys = args[2] == 0;
			fkeys = args[3] != 0;
			autolight = args[4] != 0;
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
	IntuitionBase = IExec->OpenLibrary("intuition.library", 50);
	GfxBase = IExec->OpenLibrary("graphics.library", 50);
	IIntuition = IntuitionBase ? (struct IntuitionIFace *)IExec->GetInterface(IntuitionBase, "main", 1, NULL) : NULL;
	IGraphics = GfxBase ? (struct GraphicsIFace *)IExec->GetInterface(GfxBase, "main", 1, NULL) : NULL;
	g5 = is_g5();	/* before the first key or saved level */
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
	nb.nb_Title = "MediaKeys 1.13";
	nb.nb_Descr = g5 ? "Volume, eject" : "Volume, brightness, keyboard light, eject";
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
	osdtr = IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Duplicate, tr, TAG_DONE);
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
		    REGAPP_Description, "Volume, brightness, keyboard light, eject", REGAPP_NoIcon, TRUE, REGAPP_Hidden, TRUE,
		    TAG_DONE);
	ICommodities->ActivateCxObj(broker, TRUE);
	if (verbose)
		printf("MediaKeys running, eject device %s\n", cddevice);
	/* the levels of before the last boot */
	if ((kept_volume = load_level(VAR_VOLUME)) >= 0)
		volume(KEY_RESTORE);
	kept_brightness = g5 ? -1 : load_level(VAR_BRIGHTNESS);
	if (kept_brightness >= BRIGHT_MIN && kept_brightness <= 255)
		brightness(KEY_RESTORE);
	kept_keylight = g5 ? -1 : load_level(VAR_KEYLIGHT);
	if (kept_keylight > KL_STEPS)
		kept_keylight = KL_STEPS;
	if (kept_keylight > 0)		/* it is off after a boot anyway */
		keylight(KEY_RESTORE);
	if (autolight && !g5)
		auto_start(tr);

	while (running) {
		if (verbose > 1)
			printf("waiting, head %lu tail %lu\n", (unsigned long)keyhead, (unsigned long)keytail);
		auto_arm();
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

		auto_tick();
		if (osd_pending && IExec->CheckIO((struct IORequest *)osdtr)) {
			IExec->WaitIO((struct IORequest *)osdtr);
			osd_pending = 0;
			osd_close();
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
				keep_levels();		/* once per press, when the key is let go */
				continue;
			}
			act(k);
			if (k == KEY_EJECT || k == KEY_KBDTOGGLE)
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
	if (osd_pending) {
		if (!IExec->CheckIO((struct IORequest *)osdtr))
			IExec->AbortIO((struct IORequest *)osdtr);
		IExec->WaitIO((struct IORequest *)osdtr);
	}
	auto_stop();
	osd_close();
	if (osdtr)
		IExec->FreeSysObject(ASOT_IOREQUEST, osdtr);
	if (IGraphics)
		IExec->DropInterface((struct Interface *)IGraphics);
	if (IIntuition)
		IExec->DropInterface((struct Interface *)IIntuition);
	if (GfxBase)
		IExec->CloseLibrary(GfxBase);
	if (IntuitionBase)
		IExec->CloseLibrary(IntuitionBase);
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
