# pbkbd.usbfd: PowerBook G4 keyboard driver for AmigaOS 4

`pbkbd.usbfd` is a USB function driver for the internal keyboard of the
aluminium PowerBook G4 (Apple "Internal Keyboard/Trackpad", USB ID
05AC:020E) under AmigaOS 4.1. With the stock HID driver the Fn key does
nothing and the NumLock light on F6 is always on. This driver takes the
keyboard in its place and fixes both.

With it comes `MediaKeys`, a small commodity that makes the volume and
eject keys do something.

**Status:** experimental. Run on one 17" PowerBook G4 (PowerBook5,7)
with AmigaOS 4.1 and USB stack 53.31. Tested there: typing, key repeat,
CapsLock, NumLock and its light, the F-keys with and without Fn, loading
at a cold boot, a clean stop when the USB stack is restarted; with
`MediaKeys`, the volume keys, mute, brightness, the keyboard light and
eject. Not tested: other PowerBook models (their keyboards have other
product IDs and are not matched) and the `pbkbd.fkeys` switch. The saved
levels come back after a reboot.

## What the driver does

| Keys | Result |
|---|---|
| all ordinary keys | the normal raw key events, with the repeat delay and rate of the Input preferences |
| Option, Command | Alt, Amiga |
| CapsLock | toggles, and its light follows |
| F6 | switches NumLock; the light on F6 is on only while it is on |
| NumLock on, or Fn held | the keys with small keypad legends (7 8 9 0, U I O P, J K L ;, M . /) give the keypad keys printed on them |
| F1, F2 | HID consumer keys 0x70, 0x6F (display brightness down, up) |
| F3, F4, F5 | HID consumer keys 0xE2, 0xEA, 0xE9 (mute, volume down, up) |
| F8, F9, F10 | HID consumer keys 0x7C, 0x7A, 0x79 (keyboard light off, down, up) |
| eject | HID consumer key 0xB8 |
| Fn+F1 to Fn+F10 | the plain function keys |
| F7, F11, F12 | plain function keys, with or without Fn |
| Fn+arrows | Home, End, PageUp, PageDown |
| Fn+Delete | forward delete |

As on a Mac, the top-row keys do what is printed on them and Fn gives
the function key. To have it the other way round, set the environment
variable `pbkbd.fkeys` to `function` (`SetEnv SAVE pbkbd.fkeys function`);
it is read when the keyboard is bound, at boot or `USBCtrl RESTART`.

The consumer keys are sent as `IECLASS_EXTENDEDRAWKEY` events with the
`IESUBCLASS_HID_CONSUMER_DOWN_RAWKEY` / `_UP_RAWKEY` subclasses. The
driver only sends them; acting on them is left to whatever listens,
such as `MediaKeys` below.

The trackpad is not touched: the driver declines that interface and
AmigaOS's own driver keeps it.

## MediaKeys

`MediaKeys` is a commodity that takes these consumer keys out of the
input stream and acts on them. What a key did is shown for a moment in
a small window in the lower part of the Workbench screen (Ringhio's
bubbles close and open again at every change, so they are only the
fallback):

| Key | Action |
|---|---|
| volume up, down | the master volume of the `macmini.audio` AHI driver, 3 dB a step, repeating while held |
| mute | master volume to zero, and back to where it was |
| brightness up, down | the panel backlight level in the Mobility Radeon, 15 steps, never fully dark, repeating while held |
| keyboard light off/on, down, up | the level of the keyboard light, 6 steps |
| eject | `TD_EJECT` to the drive behind `CD0:` (tooltype or argument `CDDEVICE=<name>` for another); without such a drive it says so |

The volume needs `macmini.audio` 6.6 or later
(https://github.com/apolkosnik/amigaos4-macmini-audio), the AHI driver for the
built-in audio of these Macs. AHI's own output volume can't be used
for keys: AHI sets it back to its preferences value every time a
program allocates audio, so a change made through AHI is gone with the
next sound. The driver therefore has a master volume of its own, a
factor on AHI's volume, which `MediaKeys` reaches by opening the driver
as a library. In the driver it starts at 100 % at every boot.

The backlight level is a field of the Radeon's `LVDS_GEN_CNTL` register
(0x2d0): bits 8-15 are the level and bit 16 enables it. On the
PowerBook5,7 the register reads 0x000DFFA5 after boot (level 255), and
the panel visibly follows a value written there; that is how the field
was identified. The level is back at full after a reboot. `Backlight`
is the command-line tool it was tried with (`Backlight`,
`Backlight LEVEL=<0-255>`).

The keyboard light belongs to the PowerBook's light controller. Open
Firmware lists it as `/uni-n/i2c/i2c-bus@0/lmu-micro` (compatible
`lmu-controller`, `reg` 0x84) on a `keywest-i2c` cell at 0xF8001000
(`AAPL,address` 0xF8001003, `AAPL,address-step` 0x10), and its own
`write-i2c` and `lmu-present?` words (`see` at the Open Firmware prompt)
show how the cell is driven and that the chip is command-driven:
written the byte 02, it answers with three bytes, here `01 14 03`. A
plain read gives four 16-bit values: the light sensors under the right
and the left speaker grille and, twice, a mean. A sensor has two ranges:
with bit 10 set, the other ten bits count about 16 times as much. The command for the keyboard light was found by trying
command bytes 00 to 07 with a 16-bit value on the PowerBook5,7: **01
followed by a 16-bit level** sets it, 0 is off. The light is
full at `0ff0`: larger values look the same, and `ffff` turns it off.
`MediaKeys` doubles the level with each of its 6 steps, `0080` to
`0ff0`: below `0080` the keys look dark in a lit room, and smaller
steps cannot be told apart at the bright end. Nothing else in
AmigaOS uses the chip; the light is off until `MediaKeys` sets it.
`lmu` is the command-line tool for these experiments (`lmu REGS`,
`lmu W=02 R=3`, `lmu R=8`, `lmu W=018000`).

Volume, brightness and keyboard light are saved in the environment
variables `MediaKeys.volume`, `MediaKeys.brightness` and
`MediaKeys.keylight` (in ENVARC:) when a key is let go, and put back
when `MediaKeys` starts.

For keyboards without such keys, `MediaKeys` also takes Ctrl-Alt with
the cursor keys (up and down: volume, right and left: brightness), M
(mute) and E (eject). The tooltype or argument `NOHOTKEYS` turns that
off. Volume and brightness by hot key were tried on a 15" PowerBook
with a USB keyboard. The stock `hid.usbfd` passes a USB keyboard's own consumer keys on
in the same form (seen with a Logitech receiver: usage 0x223), so
volume keys on such a keyboard need no driver of ours.

Apple's aluminium USB keyboard (05AC:0220) is different: with the stock
driver its mute, volume down and volume up keys arrive as plain F10, F11
and F12, with or without Fn. Only its eject key comes as a consumer key.
The tooltype or argument `FKEYS` makes `MediaKeys` take these three keys
when no qualifier is held, from every keyboard. Programs then don't see
them any more, except together with Shift, Ctrl, Alt or Amiga. It is off
unless you ask for it:

```
Run >NIL: SYS:Utilities/Commodities/MediaKeys FKEYS
```

### AUTOLIGHT

On a PowerBook5,7 the tooltype or argument `AUTOLIGHT` (1.13) lets the
display follow the light in the room and lights the keyboard in the dark:

```
Run >NIL: SYS:Utilities/Commodities/MediaKeys AUTOLIGHT
```

It looks at the two light sensors once a second, takes the brighter one (a
hand may lie on the other) and moves the level slowly: about a quarter of
full brightness when it is very dark, two thirds in the evening with a desk
lamp, full in daylight. What you change with the brightness keys is added
to that from then on and kept in `MediaKeys.autolight`. The keyboard's
light comes on when it gets dark and goes off in lamp light, at the level
last set by the keys. Without the sensors nothing happens. The code is in
`autolight.h`; tried on one PowerBook5,7 only.

### Power Mac G5

**Use version 1.12 or later on a G5, not an older one.** The registers
behind the brightness and keyboard light keys belong to other chips there
(the graphics card and the system controller). 1.12 recognises a G5 by its
processor and leaves those keys alone. The volume keys use `g5.audio`, the
G5 variant of the sound driver, from the same repository as
`macmini.audio`. Tried on a PowerMac11,2.

`keywatch [seconds]` lists every key event input.device hands out, with
class, code and qualifiers: the way to find out what a keyboard's
special keys send.

Copy `MediaKeys` and `MediaKeys.info` to `SYS:Utilities/Commodities/`
and start it from `S:User-Startup`, so the keys work as soon as the
system is up rather than only after Workbench has started everything
in WBStartup:

```
If EXISTS SYS:Utilities/Commodities/MediaKeys
  Run >NIL: SYS:Utilities/Commodities/MediaKeys
EndIf
```

It needs no Workbench. (From WBStartup it works too, only later.) The icon is computed by `mkicon`, which
runs on the Amiga (`mkicon SYS:Utilities/Commodities/MediaKeys`). It works with any keyboard driver that sends these
consumer keys. Started from a Shell with `VERBOSE`, it logs what it
does to `RAM:MediaKeys.log`.

## PowerSave

`PowerSave` switches the backlight of a PowerBook G4's own display off
when nobody has touched the keyboard or mouse for a while. AmigaOS's
screen blanker has settings for that, but on the PowerBook5,7 they did
nothing to the built-in panel: it stayed fully lit.

Copy `PowerSave` to `SYS:Utilities/Commodities/` and add this to
`S:User-Startup`:

```
If EXISTS SYS:Utilities/Commodities/PowerSave
  Run >NIL: SYS:Utilities/Commodities/PowerSave IDLE=15
EndIf
```

| Argument | Meaning |
|---|---|
| `IDLE=<minutes>` | how long to wait; 0 = never. Without it, the environment variable `PowerSave.idle` counts, else 10 minutes |
| `NOW` | switch off at once, to try it |
| `NOLID` | don't watch the lid |

A key, a click or a mouse move switches the light on again. The key or
click does nothing else: programs see only a press of the Shift key,
which also ends a screen blanker that is on. Exchange can switch
`PowerSave` off, and the display then stays on. Starting it a second time
ends the first copy.

Since 0.3 closing the lid switches the light off too, within a second, and
opening it switches it on again. The PowerBook keeps running with the lid
closed. The lid's switch comes from the PMU (`pmu_switches.h`).

It works together with the screen blanker: set `IDLE` to more minutes than
the blanker waits. `PowerSave` can't see that a film is playing, so start
it with a long time, or switch it off, if you watch any.

**Tested** on one 17" PowerBook G4 (PowerBook5,7): the display goes dark,
one key brings back the light and the Workbench, and the lid works. Not tested on other
PowerBooks. It needs a Radeon with a built-in panel; without one it says so
and ends. Only the backlight goes off, the computer does not sleep.

It clears bit 19 (`LVDS_BLON`) of the Radeon's `LVDS_GEN_CNTL` register and
sets it again; the brightness level stays as it is.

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

A new build of the driver only takes over after a reboot: the copy in
memory stays loaded across `USBCtrl RESTART`.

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

After a cold boot the keyboard is in the HID boot protocol (AmigaOS's
boot keyboard driver has it first), and its reports then have no Fn
byte. The driver asks for the report protocol (`SET_PROTOCOL` 1) when
it starts.

`kbprobe` is the tool these facts were found with. It lists the
interfaces and their owners, prints the report descriptors, and with
`WATCH=<seconds> TRACE` prints the key events, the input handler chain
and the keyboard's USB transfers on the running system (through the USB
stack's I/O trace hook), while the normal driver keeps working.
`INJECT=<usage>` sends a consumer key the way a driver would.

## Sources

Everything here was worked out from the keyboard's own descriptors and
from its reports traced on a running AmigaOS system, and written
against the public AmigaOS 4 SDK (headers, the `usbfd`, `usbsys`,
`usbresource` and `input.device` autodocs, and the layout of the SDK's
function-driver example). No other operating system's driver for this
keyboard was read or used.

## License

GPL-2.0-or-later, see `LICENSE`.
