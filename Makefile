# hybridlink - ST-Link/V2-1 compatible firmware (bootloader + application)
# SPDX-License-Identifier: MIT

BOARD   ?= jolt_connect
PORT    ?= stm32f1
CROSS   ?= arm-none-eabi-
LIBC_SPECS ?= /usr/arm-none-eabi/lib/picolibc.specs
LIBC_INC   ?= /usr/arm-none-eabi/include
CC      := $(CROSS)gcc
OBJCOPY := $(CROSS)objcopy
SIZE    := $(CROSS)size
BUILD   ?= build

TUSB    := lib/tinyusb/src
PORTDIR := port/$(PORT)

include $(PORTDIR)/port.mk

CFLAGS  += --specs=$(LIBC_SPECS) -isystem $(LIBC_INC) $(PORT_CFLAGS) -Os -g3 -std=gnu11 -Wall -Wextra -Wno-unused-parameter \
           -ffunction-sections -fdata-sections -fno-common \
           -Icommon -Iboards/$(BOARD) -I$(PORTDIR) -I$(PORTDIR)/include -I$(TUSB)
LDFLAGS += $(PORT_CFLAGS) -nostartfiles --specs=$(LIBC_SPECS) \
           -Wl,--gc-sections -L$(PORTDIR) $(if $(PORT_LIBDIR),-L$(PORT_LIBDIR))

TUSB_SRC := $(TUSB)/tusb.c $(TUSB)/common/tusb_fifo.c $(TUSB)/device/usbd.c \
            $(PORT_TUSB_SRC)
COMMON_SRC := common/usb_serial.c $(PORT_SRC)

ST_COMPAT ?= 1
# 1: DFU upload reads back any application, also ST's firmware installed
# through the ST protocol (for your own builds; the default only reads back
# hybridlink images)
DFU_UPLOAD_ANY ?= 0
RVSWD_RAW ?= 0
# WCH ?= 1 builds the WCH-Link / CH32 RISC-V mode (app/wch*.c, rvswd*.c,
# rvdm.c); it is kept out of the default build to save flash. RVSWD_RAW needs
# WCH=1.
WCH ?= 0
WCH_SRC := app/wch.c app/wch_usb.c app/wch_flash.c \
           app/rvswd.c app/rvswd_raw.c app/rvdm.c
BOOT_SRC := $(wildcard bootloader/*.c) $(COMMON_SRC) $(TUSB_SRC) $(TUSB)/class/dfu/dfu_device.c
APP_SRC  := $(wildcard app/*.c) $(COMMON_SRC) $(TUSB_SRC) $(TUSB)/class/cdc/cdc_device.c
ifeq ($(WCH),0)
APP_SRC := $(filter-out $(WCH_SRC),$(APP_SRC))
endif

BOOT_OBJ := $(patsubst %.c,$(BUILD)/bootloader/%.o,$(BOOT_SRC))
APP_OBJ  := $(patsubst %.c,$(BUILD)/app/%.o,$(APP_SRC))

all: $(BUILD)/bootloader.bin $(BUILD)/app.bin $(BUILD)/hybridlink-full.bin \
     $(BUILD)/hybridlink-daplink.bin \
     $(if $(PORT_INSTALLER_SRC),$(BUILD)/installer.bin)

$(BUILD)/bootloader/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Ibootloader -DST_COMPAT=$(ST_COMPAT) -DDFU_UPLOAD_ANY=$(DFU_UPLOAD_ANY) -MMD -c $< -o $@

$(BUILD)/app/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Iapp -DRVSWD_RAW=$(RVSWD_RAW) -DWCH=$(WCH) -MMD -c $< -o $@

# bootloader installer: an application that embeds bootloader.bin
INST_OBJ := $(patsubst %,$(BUILD)/installer/%.o,$(basename $(PORT_INSTALLER_SRC)))

$(BUILD)/installer/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -MMD -c $< -o $@

$(BUILD)/installer/%.o: %.S $(BUILD)/bootloader.bin
	@mkdir -p $(dir $@)
	$(CC) $(PORT_CFLAGS) -DBOOT_IMAGE='"$(BUILD)/bootloader.bin"' -c $< -o $@

$(BUILD)/installer.elf: $(INST_OBJ)
	$(CC) $(LDFLAGS) -T$(PORT_APP_LD) -Wl,-Map=$(BUILD)/installer.map $^ -o $@
	$(SIZE) $@

$(BUILD)/bootloader.elf: $(BOOT_OBJ)
	$(CC) $(LDFLAGS) -T$(PORT_BOOT_LD) -Wl,-Map=$(BUILD)/bootloader.map $^ -o $@
	$(SIZE) $@

$(BUILD)/app.elf: $(APP_OBJ)
	$(CC) $(LDFLAGS) -T$(PORT_APP_LD) -Wl,-Map=$(BUILD)/app.map $^ -o $@
	$(SIZE) $@

%.bin: %.elf
	$(OBJCOPY) -O binary $< $@

# bootloader padded to 16 KiB followed by the application, for SWD flashing
$(BUILD)/hybridlink-full.bin: $(BUILD)/bootloader.bin $(BUILD)/app.bin
	python3 tools/mkimage.py $^ $@

# the bootloader as a bootloader update for probes running DAPLink (drag and
# drop); the probe then waits in DFU for the application
$(BUILD)/hybridlink-daplink.bin: $(BUILD)/bootloader.bin
	python3 tools/mkdaplink.py $< $@

clean:
	rm -rf $(BUILD)

# the host tool and the images it installs: make install [PREFIX=~/.local]
PREFIX  ?= /usr/local
IMAGES  := app.bin bootloader.bin hybridlink-full.bin hybridlink-daplink.bin \
           $(if $(PORT_INSTALLER_SRC),installer.bin)

install: all
	install -d $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(PREFIX)/share/hybridlink
	install -m 755 tools/hybridlink $(DESTDIR)$(PREFIX)/bin/hybridlink
	install -m 644 $(addprefix $(BUILD)/,$(IMAGES)) $(DESTDIR)$(PREFIX)/share/hybridlink

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/hybridlink
	rm -rf $(DESTDIR)$(PREFIX)/share/hybridlink

# release archives: build/hybridlink-<version>.tar.gz and .zip, laid out like
# an installation (bin/hybridlink, share/hybridlink/*.bin) plus the docs
VERSION := $(shell sed -n 's/^\#define HYBRIDLINK_VERSION *"\([^"]*\)".*/\1/p' common/usb_ids.h)
DIST    := hybridlink-$(VERSION)

dist: all
	rm -rf $(BUILD)/dist && mkdir -p $(BUILD)/dist
	$(MAKE) --no-print-directory install BUILD=$(BUILD) PREFIX= DESTDIR=$(BUILD)/dist/$(DIST)
	cp README.md LICENSE $(BUILD)/dist/$(DIST)/
	tar -C $(BUILD)/dist -czf $(BUILD)/$(DIST).tar.gz $(DIST)
	cd $(BUILD)/dist && python3 -m zipfile -c ../$(DIST).zip $(DIST)
	rm -rf $(BUILD)/web && python3 web/serve.py --export $(BUILD)/web/hybridlink --fw $(BUILD)
	tar -C $(BUILD)/web -czf $(BUILD)/hybridlink-web-$(VERSION).tar.gz hybridlink
	@echo "$(BUILD)/$(DIST).tar.gz $(BUILD)/$(DIST).zip $(BUILD)/hybridlink-web-$(VERSION).tar.gz"

-include $(BOOT_OBJ:.o=.d) $(APP_OBJ:.o=.d) $(INST_OBJ:.o=.d)

.PHONY: all clean install uninstall dist
