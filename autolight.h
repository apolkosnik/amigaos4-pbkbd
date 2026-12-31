/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * AUTOLIGHT for MediaKeys: the PowerBook5,7's display follows the light in
 * the room, and its keyboard is lit in the dark.
 *
 * The light controller answers a plain read with four 16-bit values: the
 * sensors under the two speaker grilles and, twice, a mean.  A sensor has two
 * ranges: with bit 10 set the other ten bits count about 16 times as much.
 * Seen on a PowerBook5,7: 5 to 40 covered, 150 to 300 in a dark room, 700 to
 * 1000 in the evening with a desk lamp, up to 14000 with a lamp held to it.
 *
 * The brighter sensor counts (a hand may lie on the other).  The level goes
 * with the logarithm of the light and moves slowly.  What the brightness keys
 * change is added to it from then on.
 */
#define AUTO_TICK   200000	/* microseconds */
#define AUTO_LOOK   5		/* ticks from one look at the sensors to the next */
#define AUTO_START  14		/* levels off before the display starts to move */
#define KL_ON       350		/* the keyboard's light goes on below, off above */
#define KL_OFF      550

static int autolight, auto_on;
static struct TimeRequest *autotr;
static int auto_pending;
static int32 auto_light8;	/* log2 of the light, times 256, smoothed */
static int32 auto_level = -1;	/* what we last set, -1 = nothing yet */
static int32 auto_added;	/* by the keys */
static int auto_moving, auto_count, auto_dark = -1;
static volatile uint32 *auto_mmio;
static int auto_swapped;

static uint32 auto_sensor(const uint8 *b)
{
	uint32 v = (uint32)b[0] << 8 | b[1];

	return v & 0x400 ? (v & 0x3ff) << 4 : v & 0x3ff;
}

/* log2, times 256; 1 and below = 0 */
static int32 auto_log(uint32 v)
{
	int32 n = 0;

	if (v < 2)
		return 0;
	while (v >> (n + 1))
		n++;
	return n * 256 + (int32)(((v << 8) >> n) - 256);
}

/* covered 60, evening with a lamp 175, daylight 255 */
static int32 auto_target(int32 light8)
{
	int32 l = 52 + (light8 - 4 * 256) * 22 / 256 + auto_added;

	return l < BRIGHT_MIN ? BRIGHT_MIN : l > 255 ? 255 : l;
}

static uint32 auto_reg(void)
{
	uint32 v = auto_mmio[LVDS_GEN_CNTL / 4];

	return auto_swapped ? swap32(v) : v;
}

static void auto_set(int32 level)
{
	uint32 v = (auto_reg() & ~0xff00u) | (uint32)level << 8 | 0x10000;

	auto_mmio[LVDS_GEN_CNTL / 4] = auto_swapped ? swap32(v) : v;
	auto_level = level;
}

/* a key changed the keyboard's light: it stays so until the room gets dark or light again */
static void auto_keys_touched(void)
{
	if (auto_on && auto_count >= 0)
		auto_count = 0;
}

static void auto_look(void)
{
	uint8 b[8];
	uint32 l, r;
	int32 now, v;

	if (lmu_read(b, 8) != 8)
		return;
	l = auto_sensor(b);
	r = auto_sensor(b + 2);
	if (r > l)
		l = r;
	v = auto_log(l);
	auto_light8 = auto_level < 0 ? v : auto_light8 + (v - auto_light8) / 3;
	now = auto_reg() >> 8 & 255;
	if (auto_level >= 0 && now != auto_level) {	/* the keys: from here on */
		auto_added += now - auto_target(auto_light8);
		if (auto_added > 255)
			auto_added = 255;
		if (auto_added < -255)
			auto_added = -255;
		set_auto = auto_added + 256;
		auto_moving = 0;
		keep_levels();
	}
	auto_level = now;
	if (auto_dark != 1 && auto_light8 < auto_log(KL_ON)) {
		auto_dark = 1;
		keylight_put(set_keylight > 0 ? set_keylight : kept_keylight > 0 ? kept_keylight : KL_STEPS / 2);
	} else if (auto_dark != 0 && auto_light8 > auto_log(KL_OFF)) {
		auto_dark = 0;
		keylight_put(0);
	}
	if (verbose)
		printf("light %lu, log %ld, level %ld, wanted %ld, keyboard %s\n", (unsigned long)l, (long)auto_light8, (long)now,
		    (long)auto_target(auto_light8), auto_dark == 1 ? "lit" : "dark");
}

static void auto_arm(void)
{
	if (!auto_on || auto_pending)
		return;
	autotr->Request.io_Command = TR_ADDREQUEST;
	autotr->Time.Seconds = 0;
	autotr->Time.Microseconds = AUTO_TICK;
	IExec->SendIO((struct IORequest *)autotr);
	auto_pending = 1;
}

static void auto_tick(void)
{
	int32 want, d;

	if (!auto_pending || !IExec->CheckIO((struct IORequest *)autotr))
		return;
	IExec->WaitIO((struct IORequest *)autotr);
	auto_pending = 0;
	if (!active)
		return;
	if (++auto_count >= AUTO_LOOK) {
		auto_count = 0;
		auto_look();
	}
	if (auto_level < 0 || (int32)(auto_reg() >> 8 & 255) != auto_level)
		return;					/* the keys are at it: auto_look() sees to that */
	want = auto_target(auto_light8);
	d = want - auto_level;
	if (d >= AUTO_START || d <= -AUTO_START)
		auto_moving = 1;
	if (!d)
		auto_moving = 0;
	if (auto_moving)
		auto_set(auto_level + (d > 3 ? 3 : d < -3 ? -3 : d));
}

/* like: an open timer request to copy */
static void auto_start(struct TimeRequest *like)
{
	struct Library *eb = IExec->OpenLibrary("expansion.library", 50);
	struct PCIIFace *ipci = eb ? (struct PCIIFace *)IExec->GetInterface(eb, "pci", 1, NULL) : NULL;
	struct PCIDevice *dev = ipci ? ipci->FindDeviceTags(FDT_VendorID, 0x1002, TAG_DONE) : NULL;
	struct PCIResourceRange *r = dev ? dev->GetResourceRange(2) : NULL;	/* kept, with the library, until we end */
	uint8 b[8];
	uint32 w = 0;

	if (r && r->BaseAddress && r->Size >= 0x1000) {
		auto_mmio = (volatile uint32 *)r->BaseAddress;
		w = ((auto_mmio[FP_HORZ_STRETCH / 4] >> 16 & 0x1ff) + 1) * 8;
		auto_swapped = !(w >= 640 && w <= 2560);
		if (auto_swapped)
			w = ((swap32(auto_mmio[FP_HORZ_STRETCH / 4]) >> 16 & 0x1ff) + 1) * 8;
	}
	if (w < 640 || w > 2560 || !(auto_reg() & 1) || lmu_read(b, 8) != 8) {
		if (verbose)
			printf("AUTOLIGHT: no panel, or no light sensors\n");
		return;
	}
	if (!(autotr = IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Duplicate, like, TAG_DONE)))
		return;
	if ((kept_auto = load_level(VAR_AUTOLIGHT)) >= 0 && kept_auto <= 512)
		auto_added = kept_auto - 256;
	auto_on = 1;
	auto_look();
}

static void auto_stop(void)
{
	if (auto_pending) {
		if (!IExec->CheckIO((struct IORequest *)autotr))
			IExec->AbortIO((struct IORequest *)autotr);
		IExec->WaitIO((struct IORequest *)autotr);
		auto_pending = 0;
	}
	if (autotr)
		IExec->FreeSysObject(ASOT_IOREQUEST, autotr);
	autotr = NULL;
}
