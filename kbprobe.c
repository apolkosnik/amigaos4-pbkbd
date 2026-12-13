/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * kbprobe - look at the PowerBook G4's internal USB keyboard (05AC:020E)
 * from AmigaOS 4.1: who owns its three HID interfaces, their report
 * descriptors, what the third interface (the one no AmigaOS driver
 * takes) reports, and the keyboard's LEDs.
 *
 *   kbprobe              interfaces, owners, report descriptors
 *   kbprobe WATCH=n      also print the third interface's reports for n s
 *   kbprobe LED=n        send the LED output report n to the keyboard
 *                        (bit 0 NumLock, bit 1 CapsLock)
 */
#include <exec/exec.h>
#include <dos/dos.h>
#include <usb/usb.h>
#include <usb/system.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/usbsys.h>
#include <devices/input.h>
#include <devices/inputevent.h>
#include <exec/interrupts.h>
#include <utility/hooks.h>
#include <usb/eventhooks.h>
#include <proto/usbresource.h>
#include <stdio.h>
#include <string.h>

struct USBSysIFace *IUSBSys;
struct USBResourceIFace *IUSBResource;

/* I/O trace events of the USB stack, noted by a hook */
struct trace {
    uint32 point, func, len, actual, setuplen;
    uint16 cmd;
    int8 err;
    uint8 eptype, epnum, flags, ndata, pad;
    uint8 data[16], setup[8];
};
static struct trace tlog[512];
static volatile uint32 tcount, tlost;

static void tracehook(struct Hook *hook, APTR object, struct USBIoTraceEventData *ev)
{
    struct trace *t;
    uint32 i, n;
    if (ev->EndPointType != USBEPTT_INTERRUPT && ev->EndPointType != USBEPTT_CONTROL)
        return;
    /* not the hubs' one-byte status polls; only what the stack begins and replies */
    if (ev->EndPointNumber == 0x81 && ev->IoLength == 1)
        return;
    /* the keyboard's endpoints only (and control transfers), not a mouse's stream */
    if (ev->EndPointType == USBEPTT_INTERRUPT && ev->EndPointNumber != 0x83 && ev->EndPointNumber != 0x84)
        return;
    if (ev->EndPointType == USBEPTT_INTERRUPT ? ev->TracePoint != USB_IOTRACE_POINT_END
        : (ev->TracePoint != USB_IOTRACE_POINT_END && ev->TracePoint != USB_IOTRACE_POINT_BEGIN))
        return;
    if (tcount >= 512) {
        tlost++;
        return;
    }
    t = &tlog[tcount];
    t->point = ev->TracePoint;
    t->func = (uint32)ev->Function;
    t->len = ev->IoLength;
    t->actual = ev->IoActual;
    t->setuplen = ev->IoSetupLength;
    t->cmd = ev->IoCommand;
    t->err = ev->IoError;
    t->eptype = ev->EndPointType;
    t->epnum = ev->EndPointNumber;
    t->flags = (uint8)ev->Flags;
    t->ndata = 0;
    memset(t->setup, 0, 8);
    if (ev->Flags & USB_IOTRACEF_BUFFERACCESS) {
        n = (ev->TracePoint & USB_IOTRACE_POINTF_RETURNING) ? ev->IoActual : ev->IoLength;
        if (n > 16)
            n = 16;
        if (ev->IoData)
            for (i = 0; i < n; i++)
                t->data[i] = ((uint8 *)ev->IoData)[i];
        t->ndata = ev->IoData ? n : 0;
        if (ev->IoSetupData && ev->IoSetupLength >= 8)
            memcpy(t->setup, ev->IoSetupData, 8);
    }
    tcount++;
}

/* raw key events as input.device hands them out, noted by a handler */
static volatile uint32 keylog[256];
static volatile uint32 keycount;

static struct InputEvent *keyhandler(struct InputEvent *list, APTR data)
{
    struct InputEvent *ev;
    for (ev = list; ev; ev = ev->ie_NextEvent)
        if (ev->ie_Class == IECLASS_RAWKEY && keycount < 256)
            keylog[keycount++] = ((uint32)(ev->ie_Code & 0xff) << 16) | ev->ie_Qualifier;
        else if (ev->ie_Class == IECLASS_EXTENDEDRAWKEY && keycount < 256)
            keylog[keycount++] = 0x80000000 | ((uint32)ev->ie_SubClass << 28) | ((uint32)(ev->ie_Code & 0xfff) << 16) | ev->ie_Qualifier;
    return list;
}

int main(void)
{
    LONG args[4] = { 0, 0, 0, 0 };
    struct Library *resbase = NULL;
    struct Hook hook;
    ULONG hookkey = 0;
    uint32 tshown = 0;
    struct RDArgs *rda = IDOS->ReadArgs("WATCH/K/N,LED/K/N,TRACE/S,INJECT/K/N", args, NULL);
    struct MsgPort *port = IExec->CreateMsgPort();
    struct IORequest *req = IExec->CreateIORequest(port, sizeof(struct IORequest));
    struct UsbRawInterface *raw, *next, *third = NULL;
    struct UsbInterface *ifc = NULL;
    struct UsbFunction *fkt = NULL;
    struct UsbEndPoint *ep0, *ep;
    uint8 buf[512];
    int i, n, rlen[3] = { 0, 0, 0 };

    if (!rda || !req || IExec->OpenDevice("usbsys.device", 0, req, 0)) {
        printf("kbprobe: cannot open usbsys.device\n");
        return 20;
    }
    IUSBSys = (struct USBSysIFace *)IExec->GetInterface((struct Library *)req->io_Device, "main", 1, NULL);

    for (raw = IUSBSys->USBFindInterface(NULL, USBA_VendorID, 0x05ac, USBA_ProductID, 0x020e,
                                         USBA_SeeClaimed, TRUE, TAG_DONE); raw; raw = next) {
        struct USBBusIntDsc *id = NULL;
        STRPTR owner = NULL;
        int keep = 0;
        IUSBSys->USBGetRawInterfaceAttrs(raw, USBA_InterfaceDesc, &id, USBA_OwnerStr, &owner, TAG_DONE);
        if (id) {
            printf("interface %d: class %02x/%02x/%02x, owner %s\n", id->id_InterfaceID, id->id_Class,
                   id->id_Subclass, id->id_Protocol, owner ? (char *)owner : "(none)");
            if (id->id_Subclass == 0 && !third) {
                third = raw;
                keep = 1;
            }
            IUSBSys->USBFreeDescriptors((struct USBBusDscHead *)id);
        }
        if (owner)
            IExec->FreeVec(owner);
        next = IUSBSys->USBFindInterface(raw, USBA_VendorID, 0x05ac, USBA_ProductID, 0x020e,
                                         USBA_SeeClaimed, TRUE, TAG_DONE);
        if (!keep)
            IUSBSys->USBUnlockInterface(raw);
    }
    if (!third) {
        printf("no unclaimed-type interface found\n");
        goto out;
    }
    ifc = IUSBSys->USBClaimInterface(third, (APTR)1, NULL);
    IUSBSys->USBUnlockInterface(third);
    if (!ifc) {
        /* the interfaces are taken, but the function itself may be free:
           its default control pipe is enough for descriptors and LEDs */
        struct UsbRawFunction *rf = IUSBSys->USBFindFunction(NULL, USBA_VendorID, 0x05ac,
            USBA_ProductID, 0x020e, USBA_SeeClaimed, TRUE, TAG_DONE);
        printf("can't claim the third interface (someone has it)\n");
        if (rf) {
            fkt = IUSBSys->USBClaimFunction(rf, (APTR)1, NULL);
            IUSBSys->USBUnlockFunction(rf);
        }
        printf(fkt ? "claimed the function instead\n" : "can't claim the function either\n");
    }
    ep0 = fkt ? IUSBSys->USBGetEndPoint(fkt, NULL, 0) : ifc ? IUSBSys->USBGetEndPoint(NULL, ifc, 0) : NULL;
    printf("control endpoint %p\n", ep0);
    if (ep0) {
        LONG err;
        memset(buf, 0, sizeof(buf));
        err = IUSBSys->USBEPControlXfer(req, ep0, USBREQC_GET_DESCRIPTOR,
                  USBSDT_DIR_DEVTOHOST | USBSDT_TYP_STANDARD | USBSDT_REC_DEVICE,
                  0x0200, 0, buf, 255, TAG_DONE);
        n = buf[2] | (buf[3] << 8);
        if (n > 255)
            n = 255;
        printf("configuration descriptor (error %ld, %d bytes):", (long)err, n);
        for (int k = 0; k < n; k++)
            printf("%s%02x", k % 24 ? " " : "\n  ", buf[k]);
        printf("\n");
        /* the HID descriptors (type 0x21) carry each report descriptor's length */
        for (int k = 0, cur = -1; k + 1 < n && buf[k]; k += buf[k]) {
            if (buf[k + 1] == 4)
                cur = buf[k + 2];
            if (buf[k + 1] == 0x21 && cur >= 0 && cur < 3)
                rlen[cur] = buf[k + 7] | (buf[k + 8] << 8);
        }
    }
    for (i = 0; ep0 && i < 3; i++) {
        LONG err;
        memset(buf, 0, sizeof(buf));
        err = IUSBSys->USBEPControlXfer(req, ep0, USBREQC_GET_DESCRIPTOR,
                  USBSDT_DIR_DEVTOHOST | USBSDT_TYP_STANDARD | USBSDT_REC_INTERFACE,
                  0x2200, i, buf, rlen[i] ? rlen[i] : 256, TAG_DONE);
        for (n = 256; n > 0 && buf[n - 1] == 0; n--)
            ;
        printf("report descriptor of interface %d (error %ld, %d bytes):", i, (long)err, n);
        for (int k = 0; k < n; k++)
            printf("%s%02x", k % 24 ? " " : "\n  ", buf[k]);
        printf("\n");
    }
    if (ep0 && args[1]) {
        LONG err;
        buf[0] = (uint8)*(LONG *)args[1];
        err = IUSBSys->USBEPControlXfer(req, ep0, 0x09,
                  USBSDT_DIR_HOSTTODEV | USBSDT_TYP_CLASS | USBSDT_REC_INTERFACE,
                  0x0200, 0, buf, 1, TAG_DONE);
        printf("LED report %02x sent to interface 0: error %ld\n", buf[0], (long)err);
    }
    if (args[0]) {
        struct USBIOReq *io = IUSBSys->USBAllocRequest(req, TAG_DONE);
        int ticks = *(LONG *)args[0] * 10, total = ticks, pending = 0;
        struct MsgPort *iport = IExec->CreateMsgPort();
        struct IOStdReq *ireq = (struct IOStdReq *)IExec->CreateIORequest(iport, sizeof(struct IOStdReq));
        struct Interrupt is;
        int handler = 0;
        uint32 shown = 0;
        if (args[2] && (resbase = IExec->OpenLibrary("usbresource.library", 0))) {
            IUSBResource = (struct USBResourceIFace *)IExec->GetInterface(resbase, "main", 1, NULL);
            memset(&hook, 0, sizeof(hook));
            hook.h_Entry = (HOOKFUNC)tracehook;
            if (IUSBResource)
                hookkey = IUSBResource->USBResAddHook(USB_HOOKEVENT_IOTRACE, &hook, "kbprobe");
            printf("I/O trace hook key %lu\n", (unsigned long)hookkey);
        }
        memset(&is, 0, sizeof(is));
        is.is_Node.ln_Type = NT_INTERRUPT;
        is.is_Node.ln_Pri = 100;
        is.is_Node.ln_Name = "kbprobe";
        is.is_Code = (VOID (*)())keyhandler;
        if (ireq && !IExec->OpenDevice("input.device", 0, (struct IORequest *)ireq, 0)) {
            ireq->io_Command = IND_ADDHANDLER;
            ireq->io_Data = &is;
            IExec->DoIO((struct IORequest *)ireq);
            handler = 1;
            {
                /* the input handler chain, highest priority first */
                struct List *hl = NULL;
                struct Node *n;
                ireq->io_Command = IND_GETHANDLERLIST;
                ireq->io_Data = &hl;
                ireq->io_Length = sizeof(hl);
                if (!IExec->DoIO((struct IORequest *)ireq) && hl) {
                    IExec->Forbid();
                    for (n = hl->lh_Head; n->ln_Succ; n = n->ln_Succ)
                        printf("handler pri %4d  %s\n", n->ln_Pri, n->ln_Name ? n->ln_Name : "(no name)");
                    IExec->Permit();
                }
            }
        }
        ep = ifc ? IUSBSys->USBGetEndPoint(NULL, ifc, 0x84) : NULL;
        if (!ep && ifc)
            ep = IUSBSys->USBGetEndPoint(NULL, ifc, 4);
        printf("interrupt endpoint %p; watching for %ld s\n", ep, (long)*(LONG *)args[0]);
        while (io && ticks-- > 0) {
            if (!pending && ep) {
                io->io_Command = CMD_READ;
                io->io_EndPoint = ep;
                io->io_Data = buf;
                io->io_Length = 8;
                io->io_SetupData = NULL;
                io->io_SetupLength = 0;
                IExec->SendIO((struct IORequest *)io);
                pending = 1;
            }
            if (pending && IExec->CheckIO((struct IORequest *)io)) {
                IExec->WaitIO((struct IORequest *)io);
                pending = 0;
                printf("%5.1f s  report (error %d, %lu bytes):", (total - ticks) / 10.0, io->io_Error, (unsigned long)io->io_Actual);
                for (i = 0; i < (int)io->io_Actual && i < 8; i++)
                    printf(" %02x", buf[i]);
                printf("\n");
                continue;
            }
            if (args[3] && handler && (ticks == total - 10 || ticks == total - 12)) {
                /* send a HID consumer key down, then up, the way a keyboard driver would */
                struct InputEvent ie;
                memset(&ie, 0, sizeof(ie));
                ie.ie_Class = IECLASS_EXTENDEDRAWKEY;
                ie.ie_SubClass = ticks == total - 10 ? IESUBCLASS_HID_CONSUMER_DOWN_RAWKEY : IESUBCLASS_HID_CONSUMER_UP_RAWKEY;
                ie.ie_Code = (uint16)*(LONG *)args[3];
                ie.ie_Qualifier = IEQUALIFIER_RELATIVEMOUSE;
                ireq->io_Command = IND_ADDEVENT;
                ireq->io_Data = &ie;
                ireq->io_Length = sizeof(ie);
                printf("%5.1f s  injected consumer key %03x: error %d\n", (total - ticks) / 10.0,
                       (unsigned)*(LONG *)args[3], IExec->DoIO((struct IORequest *)ireq));
            }
            while (shown < keycount) {
                if (keylog[shown] & 0x80000000)
                    printf("%5.1f s  extended key, subclass %lu, code %03lx\n", (total - ticks) / 10.0,
                           (unsigned long)((keylog[shown] >> 28) & 7), (unsigned long)((keylog[shown] >> 16) & 0xfff));
                else
                printf("%5.1f s  rawkey %02lx qualifier %04lx\n", (total - ticks) / 10.0, (unsigned long)(keylog[shown] >> 16),
                       (unsigned long)(keylog[shown] & 0xffff));
                shown++;
            }
            while (tshown < tcount) {
                struct trace *t = &tlog[tshown++];
                printf("%5.1f s  io point %04lx fkt %08lx ep %d type %d cmd %d len %lu actual %lu err %d",
                       (total - ticks) / 10.0, (unsigned long)t->point, (unsigned long)t->func, t->epnum,
                       t->eptype, t->cmd, (unsigned long)t->len, (unsigned long)t->actual, t->err);
                if (t->setuplen) {
                    printf(" setup");
                    for (i = 0; i < 8; i++)
                        printf(" %02x", t->setup[i]);
                }
                if (t->ndata) {
                    printf(" data");
                    for (i = 0; i < t->ndata; i++)
                        printf(" %02x", t->data[i]);
                }
                printf("\n");
            }
            IDOS->Delay(5);
        }
        if (hookkey)
            IUSBResource->USBResRemoveHook(USB_HOOKEVENT_IOTRACE, hookkey);
        if (tlost)
            printf("%lu trace events not kept\n", (unsigned long)tlost);
        if (IUSBResource)
            IExec->DropInterface((struct Interface *)IUSBResource);
        if (resbase)
            IExec->CloseLibrary(resbase);
        if (handler) {
            ireq->io_Command = IND_REMHANDLER;
            ireq->io_Data = &is;
            IExec->DoIO((struct IORequest *)ireq);
            IExec->CloseDevice((struct IORequest *)ireq);
        }
        if (ireq)
            IExec->DeleteIORequest((struct IORequest *)ireq);
        if (iport)
            IExec->DeleteMsgPort(iport);
        if (io && pending) {
            IExec->AbortIO((struct IORequest *)io);
            IExec->WaitIO((struct IORequest *)io);
        }
        if (io)
            IUSBSys->USBFreeRequest(io);
    }
out:
    if (ifc)
        IUSBSys->USBDeclaimInterface(ifc);
    if (fkt)
        IUSBSys->USBDeclaimFunction(fkt);
    IExec->DropInterface((struct Interface *)IUSBSys);
    IExec->CloseDevice(req);
    IExec->DeleteIORequest(req);
    IExec->DeleteMsgPort(port);
    IDOS->FreeArgs(rda);
    return 0;
}
