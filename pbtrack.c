/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * pbtrack.usbfd - USB function driver for the PowerBook G4's internal
 * trackpad (the mouse interface of Apple 05AC:020E) on AmigaOS 4.1.
 *
 * This first build only records: it takes the trackpad interface, writes
 * the interface's HID report descriptor and every report it sends to
 * RAM:pbtrack.log, and, while the reports look like plain mouse reports
 * (buttons, dx, dy), moves the pointer with them so the machine stays
 * usable.  The log is what the trackpad's format gets worked out from.
 *
 * ENV:pbtrack.protocol, read when the trackpad is bound:
 *   "boot"    ask for the HID boot protocol (SET_PROTOCOL 0)
 *   "report"  ask for the report protocol (SET_PROTOCOL 1)
 *   unset     leave the protocol as it is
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
#include <proto/timer.h>
#include <proto/usbsys.h>

#define LIBNAME  "pbtrack.usbfd"
#define VERSION  0
#define REVISION 1
#define VSTRING  "pbtrack.usbfd 0.1 (15.12.2026) capture build\r\n"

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

/* ---- the log ---- */

struct log {
	struct DOSIFace *IDOS;
	struct TimerIFace *ITimer;
	BPTR fh;
	char buf[4096];
	int len;
	int lines;		/* since the last flush */
	uint32 dropped;		/* lines lost while RAM: could not be opened */
};

static void log_flush(struct log *l)
{
	if (!l->len)
		return;
	if (!l->fh && l->IDOS) {
		APTR oldwin = l->IDOS->SetProcWindow((APTR)-1);

		l->fh = l->IDOS->Open("RAM:pbtrack.log", MODE_READWRITE);
		if (l->fh)
			l->IDOS->ChangeFilePosition(l->fh, 0, OFFSET_END);
		l->IDOS->SetProcWindow(oldwin);
	}
	if (l->fh)
		l->IDOS->Write(l->fh, l->buf, l->len);
	else
		l->dropped += l->lines;
	l->len = 0;
	l->lines = 0;
}

static void log_str(struct log *l, const char *s)
{
	while (*s) {
		if (l->len >= (int)sizeof(l->buf) - 1)
			log_flush(l);
		if (*s == '\n')
			l->lines++;
		l->buf[l->len++] = *s++;
	}
}

static void log_hex(struct log *l, uint32 v, int digits)
{
	static const char hex[] = "0123456789abcdef";
	char s[9];
	int i;

	if (digits > 8)
		digits = 8;
	for (i = digits - 1; i >= 0; i--) {
		s[i] = hex[v & 15];
		v >>= 4;
	}
	s[digits] = 0;
	log_str(l, s);
}

static void log_dec(struct log *l, uint32 v)
{
	char s[11];
	int i = 10;

	s[i] = 0;
	do {
		s[--i] = '0' + v % 10;
		v /= 10;
	} while (v && i);
	log_str(l, s + i);
}

static void log_bytes(struct log *l, const uint8 *b, int n)
{
	int i;

	for (i = 0; i < n; i++) {
		log_str(l, " ");
		log_hex(l, b[i], 2);
	}
}

/* milliseconds since the trackpad was bound */
static uint32 log_ms(struct log *l, struct TimeVal *t0)
{
	struct TimeVal t;

	if (!l->ITimer)
		return 0;
	l->ITimer->GetSysTime(&t);
	return (t.Seconds - t0->Seconds) * 1000 + ((int32)t.Microseconds - (int32)t0->Microseconds) / 1000;
}

/* ---- the pointer ---- */

static void send_mouse(struct IOStdReq *inreq, int dx, int dy, uint8 buttons, uint8 *prev)
{
	struct InputEvent ev;
	uint16 q = IEQUALIFIER_RELATIVEMOUSE;
	uint8 changed = buttons ^ *prev;

	if (buttons & 1)
		q |= IEQUALIFIER_LEFTBUTTON;
	if (buttons & 2)
		q |= IEQUALIFIER_RBUTTON;
	ev.ie_NextEvent = NULL;
	ev.ie_Class = IECLASS_RAWMOUSE;
	ev.ie_SubClass = 0;
	ev.ie_Code = IECODE_NOBUTTON;
	if (changed & 1)
		ev.ie_Code = IECODE_LBUTTON | ((buttons & 1) ? 0 : IECODE_UP_PREFIX);
	else if (changed & 2)
		ev.ie_Code = IECODE_RBUTTON | ((buttons & 2) ? 0 : IECODE_UP_PREFIX);
	ev.ie_Qualifier = q;
	ev.ie_X = dx;
	ev.ie_Y = dy;
	ev.ie_TimeStamp.Seconds = 0;
	ev.ie_TimeStamp.Microseconds = 0;
	inreq->io_Command = IND_ADDEVENT;
	inreq->io_Flags = 0;
	inreq->io_Data = &ev;
	inreq->io_Length = sizeof(ev);
	IExec->DoIO((struct IORequest *)inreq);
	*prev = buttons;
}

/* ---- the driver process ---- */

static int want_protocol(struct DOSIFace *IDOS)
{
	char buf[16];
	int r = -1;

	if (IDOS) {
		APTR oldwin = IDOS->SetProcWindow((APTR)-1);

		buf[0] = 0;
		if (IDOS->GetVar("pbtrack.protocol", buf, sizeof(buf), 0) > 0) {
			if ((buf[0] | 0x20) == 'b')
				r = 0;
			else if ((buf[0] | 0x20) == 'r')
				r = 1;
		}
		IDOS->SetProcWindow(oldwin);
	}
	return r;
}

static void run(struct USBFDStartupMsg *msg, struct USBSysIFace *IUSBSys, uint8 ifnum)
{
	static struct log lg;
	struct log *l = &lg;
	struct MsgPort *usbport = msg->USBReq->io_Message.mn_ReplyPort;
	struct MsgPort *noteport = NULL, *auxport = NULL;
	struct Library *dosbase = NULL;
	struct IOStdReq *inreq = NULL;
	struct TimeRequest *treq = NULL;
	struct UsbInterface *ifc = NULL;
	struct UsbEndPoint *ep0, *epin;
	struct USBIOReq *io = NULL;
	struct Message *m;
	struct TimeVal t0;
	uint8 report[256], prevbtn = 0;
	uint32 usbsig, notesig, got, n = 0, flushed_at = 0;
	int i, pending = 0, running = 1, errors = 0, input_open = 0, timer_open = 0, proto;

	for (i = 0; i < (int)sizeof(*l); i++)
		((uint8 *)l)[i] = 0;
	dosbase = IExec->OpenLibrary("dos.library", 50);
	if (dosbase)
		l->IDOS = (struct DOSIFace *)IExec->GetInterface(dosbase, "main", 1, NULL);

	noteport = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
	auxport = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
	if (!noteport || !auxport || !usbport)
		goto out;
	inreq = IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct IOStdReq),
	    ASOIOR_ReplyPort, auxport, TAG_DONE);
	treq = IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct TimeRequest),
	    ASOIOR_ReplyPort, auxport, TAG_DONE);
	if (!inreq || !treq)
		goto out;
	if (IExec->OpenDevice("input.device", 0, (struct IORequest *)inreq, 0))
		goto out;
	input_open = 1;
	if (!IExec->OpenDevice("timer.device", UNIT_MICROHZ, (struct IORequest *)treq, 0)) {
		timer_open = 1;
		l->ITimer = (struct TimerIFace *)IExec->GetInterface((struct Library *)treq->Request.io_Device,
		    "main", 1, NULL);
		if (l->ITimer)
			l->ITimer->GetSysTime(&t0);
	}

	ifc = IUSBSys->USBClaimInterface(msg->Object, (APTR)1, noteport);
	if (!ifc)
		goto out;
	ep0 = IUSBSys->USBGetEndPoint(NULL, ifc, 0);
	epin = IUSBSys->USBGetEndPoint(NULL, ifc, 0x81);
	io = IUSBSys->USBAllocRequest(msg->USBReq, TAG_DONE);
	if (!ep0 || !epin || !io)
		goto out;

	log_str(l, VSTRING "\n");
	log_str(l, "interface ");
	log_dec(l, ifnum);
	log_str(l, " claimed\n");

	/* the HID report descriptor: GET_DESCRIPTOR, type 0x22 */
	{
		int32 err;
		int len;

		for (i = 0; i < (int)sizeof(report); i++)
			report[i] = 0;
		err = IUSBSys->USBEPControlXfer(msg->USBReq, ep0, 0x06 /* GET_DESCRIPTOR */,
		    USBSDT_DIR_DEVTOHOST | USBSDT_TYP_STANDARD | USBSDT_REC_INTERFACE,
		    0x2200, ifnum, report, sizeof(report), TAG_DONE);
		/* the length is not returned: drop the zeros after it */
		for (len = sizeof(report); len > 0 && !report[len - 1]; len--)
			;
		log_str(l, "report descriptor (error ");
		log_dec(l, (uint32)err);
		log_str(l, ", ");
		log_dec(l, (uint32)len);
		log_str(l, " bytes):");
		log_bytes(l, report, len);
		log_str(l, "\n");
	}
	/* the protocol now: GET_PROTOCOL */
	{
		uint8 p = 0xff;
		int32 err = IUSBSys->USBEPControlXfer(msg->USBReq, ep0, 0x03 /* GET_PROTOCOL */,
		    USBSDT_DIR_DEVTOHOST | USBSDT_TYP_CLASS | USBSDT_REC_INTERFACE,
		    0, ifnum, &p, 1, TAG_DONE);

		log_str(l, "protocol ");
		log_hex(l, p, 2);
		log_str(l, " (error ");
		log_dec(l, (uint32)err);
		log_str(l, ")\n");
	}
	proto = want_protocol(l->IDOS);
	if (proto >= 0) {
		int32 err = IUSBSys->USBEPControlXfer(msg->USBReq, ep0, 0x0b /* SET_PROTOCOL */,
		    USBSDT_DIR_HOSTTODEV | USBSDT_TYP_CLASS | USBSDT_REC_INTERFACE,
		    proto, ifnum, NULL, 0, TAG_DONE);

		log_str(l, proto ? "SET_PROTOCOL report" : "SET_PROTOCOL boot");
		log_str(l, " (error ");
		log_dec(l, (uint32)err);
		log_str(l, ")\n");
	}
	log_flush(l);

	usbsig = 1UL << usbport->mp_SigBit;
	notesig = 1UL << noteport->mp_SigBit;

	while (running) {
		if (!pending) {
			io->io_Command = CMD_READ;
			io->io_EndPoint = epin;
			io->io_Data = report;
			io->io_Length = sizeof(report);
			io->io_SetupData = NULL;
			io->io_SetupLength = 0;
			IExec->SendIO((struct IORequest *)io);
			pending = 1;
		}
		got = IExec->Wait(usbsig | notesig);

		if (got & notesig) {
			while ((m = IExec->GetMsg(noteport))) {
				uint16 type = ((struct USBNotifyMsg *)m)->Type;

				if (type == USBNM_TYPE_INTERFACEDETACH || type == USBNM_TYPE_FUNCTIONDETACH)
					running = 0;
				IExec->ReplyMsg(m);
			}
		}
		if ((got & usbsig) && pending && IExec->CheckIO((struct IORequest *)io)) {
			uint32 ms;

			IExec->WaitIO((struct IORequest *)io);
			pending = 0;
			if (io->io_Error) {
				log_str(l, "read error ");
				log_dec(l, (uint32)(int32)io->io_Error);
				log_str(l, "\n");
				if (++errors > 4)
					running = 0;
				continue;
			}
			errors = 0;
			ms = log_ms(l, &t0);
			log_dec(l, ms);
			log_str(l, " ");
			log_dec(l, io->io_Actual);
			log_str(l, ":");
			log_bytes(l, report, io->io_Actual);
			log_str(l, "\n");
			n++;
			/* a plain mouse report: buttons, dx, dy (, wheel) */
			if (io->io_Actual >= 3 && io->io_Actual <= 4)
				send_mouse(inreq, (int8)report[1], (int8)report[2], report[0] & 3, &prevbtn);
			/* write about twice a second, not on every report */
			if (ms - flushed_at > 500 || l->len > (int)sizeof(l->buf) - 600) {
				log_flush(l);
				flushed_at = ms;
			}
		}
	}
	if (prevbtn)
		send_mouse(inreq, 0, 0, 0, &prevbtn);
	log_str(l, "released after ");
	log_dec(l, n);
	log_str(l, " reports\n");
	log_flush(l);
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
	if (l->fh)
		l->IDOS->Close(l->fh);
	l->fh = 0;
	if (l->ITimer)
		IExec->DropInterface((struct Interface *)l->ITimer);
	l->ITimer = NULL;
	if (timer_open)
		IExec->CloseDevice((struct IORequest *)treq);
	if (input_open)
		IExec->CloseDevice((struct IORequest *)inreq);
	if (treq)
		IExec->FreeSysObject(ASOT_IOREQUEST, treq);
	if (inreq)
		IExec->FreeSysObject(ASOT_IOREQUEST, inreq);
	if (noteport) {
		while ((m = IExec->GetMsg(noteport)))
			IExec->ReplyMsg(m);
		IExec->FreeSysObject(ASOT_PORT, noteport);
	}
	if (auxport)
		IExec->FreeSysObject(ASOT_PORT, auxport);
	if (l->IDOS)
		IExec->DropInterface((struct Interface *)l->IDOS);
	l->IDOS = NULL;
	if (dosbase)
		IExec->CloseLibrary(dosbase);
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

	if (!msg || !msg->Object || !msg->Descriptor || !msg->USBReq)
		return USBERR_UNSUPPORTED;
	id = (struct USBBusIntDsc *)msg->Descriptor;
	/* the trackpad only: HID, boot subclass, mouse protocol */
	if (id->id_Class != 3 || id->id_Subclass != 1 || id->id_Protocol != 2)
		return USBERR_UNSUPPORTED;

	IUSBSys = (struct USBSysIFace *)IExec->GetInterface((struct Library *)msg->USBReq->io_Device,
	    "main", 1, NULL);
	if (!IUSBSys)
		return USBERR_UNSUPPORTED;
	run(msg, IUSBSys, id->id_InterfaceID);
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
