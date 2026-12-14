/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * keywatch - list what input.device hands out while keys are pressed:
 * every event that is not a timer tick or a mouse move, with its class,
 * subclass, code and qualifiers.  For finding out what a keyboard's
 * special keys send.
 *
 *   keywatch [seconds, default 20]
 */
#include <exec/exec.h>
#include <exec/interrupts.h>
#include <dos/dos.h>
#include <devices/input.h>
#include <devices/inputevent.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static volatile uint32 count;
static struct { uint8 class, sub; uint16 code, qual; } evlog[512];

static struct InputEvent *handler(struct InputEvent *list, APTR data)
{
	struct InputEvent *ev;

	for (ev = list; ev; ev = ev->ie_NextEvent) {
		if (ev->ie_Class == IECLASS_TIMER || ev->ie_Class == IECLASS_NULL)
			continue;
		if (ev->ie_Class == IECLASS_RAWMOUSE && ev->ie_Code == IECODE_NOBUTTON)
			continue;
		if (count < 512) {
			evlog[count].class = ev->ie_Class;
			evlog[count].sub = ev->ie_SubClass;
			evlog[count].code = ev->ie_Code;
			evlog[count].qual = ev->ie_Qualifier;
			count++;
		}
	}
	return list;
}

int main(int argc, char **argv)
{
	struct MsgPort *port = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
	struct IOStdReq *io = IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct IOStdReq),
	    ASOIOR_ReplyPort, port, TAG_DONE);
	struct Interrupt is;
	uint32 secs = argc > 1 ? strtoul(argv[1], NULL, 0) : 20, shown = 0, t;

	if (!io || IExec->OpenDevice("input.device", 0, (struct IORequest *)io, 0)) {
		printf("can't open input.device\n");
		return 20;
	}
	memset(&is, 0, sizeof(is));
	is.is_Node.ln_Type = NT_INTERRUPT;
	is.is_Node.ln_Pri = 100;
	is.is_Node.ln_Name = "keywatch";
	is.is_Code = (VOID (*)())handler;
	io->io_Command = IND_ADDHANDLER;
	io->io_Data = &is;
	IExec->DoIO((struct IORequest *)io);
	printf("watching for %lu s\n", (unsigned long)secs);
	for (t = 0; t < secs * 10; t++) {
		IDOS->Delay(5);
		for (; shown < count; shown++)
			printf("%3lu.%lu s  class %02x sub %02x code %04x qual %04x%s\n", (unsigned long)(t / 10),
			    (unsigned long)(t % 10), evlog[shown].class, evlog[shown].sub, evlog[shown].code,
			    evlog[shown].qual, evlog[shown].class == IECLASS_RAWKEY ?
			    ((evlog[shown].code & 0x80) ? "  key up" : "  key down") : "");
		if (IExec->SetSignal(0, SIGBREAKF_CTRL_C) & SIGBREAKF_CTRL_C)
			break;
	}
	io->io_Command = IND_REMHANDLER;
	io->io_Data = &is;
	IExec->DoIO((struct IORequest *)io);
	IExec->CloseDevice((struct IORequest *)io);
	IExec->FreeSysObject(ASOT_IOREQUEST, io);
	IExec->FreeSysObject(ASOT_PORT, port);
	return 0;
}
