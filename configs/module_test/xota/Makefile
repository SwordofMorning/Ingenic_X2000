# Makefile for xota (X2000H Mini-Lite 3-Domain A/B OTA & Flasher)

CROSS_COMPILE ?= mips-linux-gnu-
ifeq ($(origin CC),default)
CC            := $(CROSS_COMPILE)gcc
endif
STRIP         ?= $(CROSS_COMPILE)strip
HOSTCC        ?= gcc

BASE_CFLAGS   := -EL -march=mips32r5 -mabi=32 -mnan=2008 -mfp64 -D_FILE_OFFSET_BITS=64 -O2 -Wall -Wextra
CFLAGS        ?= $(BASE_CFLAGS)
EXTRA_CFLAGS  ?=
LDFLAGS       ?=
LDLIBS        :=

ALL_CFLAGS    := $(CFLAGS) $(EXTRA_CFLAGS) -Wall -Wextra -std=gnu11 -Iinclude

TARGET        := xota
HOST_TOOL     := misc_gen

INSTALL_ROOT  := $(or $(DESTDIR),$(TARGET_DIR))
BINDIR        ?= /usr/bin

.PHONY: all clean install host-tools

all: $(TARGET)

$(TARGET): src/xota.c include/misc_info.h
	$(CC) $(ALL_CFLAGS) -o $@ src/xota.c $(LDFLAGS) $(LDLIBS)

host-tools: $(HOST_TOOL)

$(HOST_TOOL): src/misc_gen.c include/misc_info.h
	$(HOSTCC) -O2 -Wall -Wextra -std=gnu11 -Iinclude -o $@ src/misc_gen.c

install: $(TARGET)
	install -d "$(INSTALL_ROOT)$(BINDIR)"
	install -m 0755 $(TARGET) "$(INSTALL_ROOT)$(BINDIR)/$(TARGET)"
	@if [ -n "$(STRIP)" ]; then \
		"$(STRIP)" -s "$(INSTALL_ROOT)$(BINDIR)/$(TARGET)" 2>/dev/null || true; \
	fi

clean:
	rm -f $(TARGET) $(HOST_TOOL) *.o src/*.o
