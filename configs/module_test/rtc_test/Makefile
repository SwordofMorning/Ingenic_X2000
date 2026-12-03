# Makefile for rtc_test (X2000H Mini-Lite RTC Manager, Auto-Sync & Self-Test)

CROSS_COMPILE ?= mips-linux-gnu-
ifeq ($(origin CC),default)
CC            := $(CROSS_COMPILE)gcc
endif
STRIP         ?= $(CROSS_COMPILE)strip

BASE_CFLAGS   := -EL -march=mips32r5 -mabi=32 -mnan=2008 -mfp64 -D_FILE_OFFSET_BITS=64 -O2 -Wall -Wextra
CFLAGS        ?= $(BASE_CFLAGS)
EXTRA_CFLAGS  ?=
LDFLAGS       ?=
LDLIBS        := -lrt

ALL_CFLAGS    := $(CFLAGS) $(EXTRA_CFLAGS) -Wall -Wextra

TARGET        := rtc_test

INSTALL_ROOT  := $(or $(DESTDIR),$(TARGET_DIR))
BINDIR        ?= /usr/bin

.PHONY: all clean install

all: $(TARGET)

$(TARGET): rtc_test.c
	$(CC) $(ALL_CFLAGS) -o $@ $< $(LDFLAGS) $(LDLIBS)

install: $(TARGET)
	install -d "$(INSTALL_ROOT)$(BINDIR)"
	install -m 0755 $(TARGET) "$(INSTALL_ROOT)$(BINDIR)/$(TARGET)"
	@if [ -n "$(STRIP)" ]; then \
		"$(STRIP)" -s "$(INSTALL_ROOT)$(BINDIR)/$(TARGET)" 2>/dev/null || true; \
	fi

clean:
	rm -f $(TARGET) *.o
