# pbkbd.usbfd - PowerBook G4 keyboard driver for AmigaOS 4.1, MediaKeys and kbprobe.
#   make CC=/opt/<toolchain>/bin/ppc-amigaos-gcc SDK=/path/to/SDK/Include/include_h
# SDK must be 54.x (usb/eventhooks.h and the usbresource hook calls).
CC    ?= ppc-amigaos-gcc
SDK   ?=
DEBUG ?= 0
INC   := $(if $(SDK),-I$(SDK))

all: pbkbd.usbfd pbtrack.usbfd kbprobe MediaKeys PowerSave Backlight lmu keywatch

pbkbd.usbfd: pbkbd.c
	$(CC) -O2 -Wall -std=gnu99 -ffreestanding -fno-builtin \
	    -fno-tree-loop-distribute-patterns -fno-strict-aliasing -mcpu=powerpc \
	    -Wno-deprecated-declarations -DPBKBD_DEBUG=$(DEBUG) $(INC) \
	    -nostartfiles -nostdlib -o $@ pbkbd.c -lgcc

pbtrack.usbfd: pbtrack.c
	$(CC) -O2 -Wall -std=gnu99 -ffreestanding -fno-builtin \
	    -fno-tree-loop-distribute-patterns -fno-strict-aliasing -mcpu=powerpc \
	    -Wno-deprecated-declarations $(INC) \
	    -nostartfiles -nostdlib -o $@ pbtrack.c -lgcc

kbprobe: kbprobe.c
	$(CC) -O2 -Wno-deprecated-declarations $(INC) -o $@ kbprobe.c

MediaKeys: mediakeys.c autolight.h
	$(CC) -O2 -Wall -std=gnu99 -Wno-deprecated-declarations $(INC) -o $@ mediakeys.c

PowerSave: powersave.c pmuio.h pmu_switches.h
	$(CC) -O2 -Wall -std=gnu99 -Wno-deprecated-declarations $(INC) -o $@ powersave.c

Backlight: backlight.c
	$(CC) -O2 -Wall -std=gnu99 -Wno-deprecated-declarations $(INC) -o $@ backlight.c

keywatch: keywatch.c
	$(CC) -O2 -Wall -std=gnu99 -Wno-deprecated-declarations $(INC) -o $@ keywatch.c

lmu: lmu.c
	$(CC) -O2 -Wall -std=gnu99 -Wno-deprecated-declarations $(INC) -o $@ lmu.c

# mkicon runs on the Amiga and writes MediaKeys.info (see README)
mkicon: mkicon.c
	$(CC) -O2 -Wall -std=gnu99 -Wno-deprecated-declarations $(INC) -o $@ mkicon.c

clean:
	rm -f pbkbd.usbfd pbtrack.usbfd kbprobe MediaKeys PowerSave Backlight lmu keywatch mkicon
