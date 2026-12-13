# pbkbd.usbfd: PowerBook G4 keyboard driver for AmigaOS 4

`pbkbd.usbfd` is a USB function driver for the internal keyboard of the
aluminium PowerBook G4 (Apple "Internal Keyboard/Trackpad", USB ID
05AC:020E) under AmigaOS 4.1. With the stock HID driver the Fn key does
nothing and the NumLock light on F6 is always on. This driver takes the
keyboard in its place and fixes both.

**Status:** experimental. Run on one 17" PowerBook G4 (PowerBook5,7)
with AmigaOS 4.1 and USB stack 53.31: typing, key repeat, CapsLock, the
NumLock light and Fn+F6 work, and the driver stops cleanly when the USB
stack is restarted. Not tested: a cold boot with the installed driver,
other PowerBook models (their keyboards have other product IDs and are
not matched), and whether anything in AmigaOS reacts to the media-key
events below.

## What it does

| Keys | Result |
|---|---|
| all ordinary keys | the normal raw key events, with the repeat delay and rate of the Input preferences |
| Option, Command | Alt, Amiga |
| CapsLock | toggles, and its light follows |
| Fn+F6 | switches NumLock; the light on F6 is on only while it is on |
| NumLock on, or Fn held | the keys with small keypad legends (7 8 9 0, U I O P, J K L ;, M . /) give the keypad keys printed on them |
| Fn+arrows | Home, End, PageUp, PageDown |
| Fn+Delete | forward delete |
| Fn+F1, Fn+F2 | HID consumer keys 0x70, 0x6F (display brightness down, up) |
| Fn+F3, F4, F5 | HID consumer keys 0xE2, 0xEA, 0xE9 (mute, volume down, up) |
| Fn+F8, F9, F10 | HID consumer keys 0x7C, 0x7A, 0x79 (keyboard light off, down, up) |
| eject | HID consumer key 0xB8 |
| F1 to F12 without Fn | unchanged |

The consumer keys are sent as `IECLASS_EXTENDEDRAWKEY` events with the
`IESUBCLASS_HID_CONSUMER_DOWN_RAWKEY` / `_UP_RAWKEY` subclasses. The
driver only sends them; changing the volume or the backlight is left to
whatever listens for them. Fn+F7 does nothing.

The trackpad is not touched: the driver declines that interface and
AmigaOS's own driver keeps it.

## Install

Copy `pbkbd.usbfd` to `DEVS:USB/fd/` and `pbkbd.fdclass` to
`DEVS:USB/fdclasses/`, then reboot or run `USBCtrl RESTART`. The
descriptor file binds the driver to this keyboard only, ahead of the
HID driver.

To remove it, delete `DEVS:USB/fdclasses/pbkbd.fdclass` and reboot; the
HID driver takes the keyboard again.

To try a build without installing it, put the driver in `RAM:` and set
`DRIVER "RAM:pbkbd.usbfd"` in the descriptor file. After a reboot the
RAM copy is gone and the stack falls back to the HID driver.

## Build

```
make CC=/opt/<toolchain>/bin/ppc-amigaos-gcc SDK=/path/to/SDK/Include/include_h
```

It needs the AmigaOS 4 SDK 54.x headers (`usb/eventhooks.h` for
`kbprobe`). `make DEBUG=1` makes the driver report through
`DebugPrintF`.

## How the keyboard works

The keyboard is a USB function with three HID interfaces:

| Interface | Class | Endpoint | Report |
|---|---|---|---|
| 0 | 03/01/01 keyboard | 0x83, 8 bytes | modifiers, reserved, five key usages, one vendor byte (usage page 0xFF, usage 3) |
| 1 | 03/01/02 | 0x81 | the trackpad, in a vendor format |
| 2 | 03/00/00 | 0x84, 1 byte | consumer usage 0xB8: the eject key |

Bit 0 of the vendor byte is the Fn key: Fn+F6 arrives as
`00 00 3f 00 00 00 00 01`. The keyboard itself translates nothing, so
the Fn layer and NumLock are the host's job. The two lights are set
with the standard HID output report (`SET_REPORT`, one byte: bit 0
NumLock, bit 1 CapsLock). The stock HID driver sends that report with
the NumLock bit always set, which is why the light stays on.

`kbprobe` is the tool these facts were found with. It lists the
interfaces and their owners, prints the report descriptors, and with
`WATCH=<seconds> TRACE` prints the raw key events and the USB
transfers of the running system (through the USB stack's I/O trace
hook), while the normal driver keeps working.

## Sources

Everything here was worked out from the keyboard's own descriptors and
from its reports traced on a running AmigaOS system, and written
against the public AmigaOS 4 SDK (headers, the `usbfd`, `usbsys`,
`usbresource` and `input.device` autodocs, and the layout of the SDK's
function-driver example). No other operating system's driver for this
keyboard was read or used.

## License

GPL-2.0-or-later, see `LICENSE`.
