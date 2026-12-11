# Makefile for vio_test (X2000H Mini-Lite DVP Camera Capture, Private-Data Parser & DSI/UVC Output Tool)

SDK_ROOT      ?= $(abspath ../..)
ifeq ($(strip $(SYSROOT)),)
  ifneq ($(wildcard $(SDK_ROOT)/buildroot/buildroot/output/staging/usr/include),)
    SYSROOT   := $(SDK_ROOT)/buildroot/buildroot/output/staging
  else ifneq ($(wildcard $(abspath ../../..)/build/x2000_minilite/buildroot/buildroot/output/staging/usr/include),)
    SYSROOT   := $(abspath ../../..)/build/x2000_minilite/buildroot/buildroot/output/staging
  endif
endif

CROSS_COMPILE ?= mips-linux-gnu-
ifeq ($(origin CC),default)
CC            := $(CROSS_COMPILE)gcc
endif
STRIP         ?= $(CROSS_COMPILE)strip

BASE_CFLAGS   := -EL -march=mips32r5 -mabi=32 -mnan=2008 -mfp64 -mmsa -D_FILE_OFFSET_BITS=64 -O2 -Wall -Wextra
CFLAGS        ?= $(BASE_CFLAGS)
EXTRA_CFLAGS  ?=
LDFLAGS       ?=
LDLIBS        := -lpthread -lm -lrt

SYSROOT_CFLAGS  :=
SYSROOT_LDFLAGS :=
ifneq ($(strip $(SYSROOT)),)
  ifneq ($(wildcard $(SYSROOT)/usr/include),)
    ifeq (,$(findstring --sysroot,$(CFLAGS)))
      SYSROOT_CFLAGS  += --sysroot=$(SYSROOT) -I$(SYSROOT)/usr/include
    endif
    ifeq (,$(findstring --sysroot,$(LDFLAGS)))
      SYSROOT_LDFLAGS += --sysroot=$(SYSROOT) -L$(SYSROOT)/usr/lib -L$(SYSROOT)/lib
    endif
    SYSROOT_LDFLAGS += -Wl,-rpath-link,$(SYSROOT)/usr/lib -Wl,-rpath-link,$(SYSROOT)/lib
  endif
endif

ALL_CFLAGS    := $(CFLAGS) $(SYSROOT_CFLAGS) $(EXTRA_CFLAGS) -Wall -Wextra -I.
ALL_LDFLAGS   := $(LDFLAGS) $(SYSROOT_LDFLAGS)

TARGET        := vio_test
SRCS          := vio_test.c dvp_param.c dsi_render.c
OBJS          := $(SRCS:.c=.o)

INSTALL_ROOT  := $(or $(DESTDIR),$(TARGET_DIR))
BINDIR        ?= /usr/bin

.PHONY: all clean install

all: $(TARGET)

dvp_param.o: dvp_param.c dvp_param.h
	$(CC) $(ALL_CFLAGS) -c -o $@ $<

dsi_render.o: dsi_render.c dsi_render.h dvp_param.h
	$(CC) $(ALL_CFLAGS) -c -o $@ $<

vio_test.o: vio_test.c dvp_param.h dsi_render.h
	$(CC) $(ALL_CFLAGS) -c -o $@ $<

$(TARGET): $(OBJS)
	$(CC) $(ALL_CFLAGS) -o $@ $(OBJS) $(ALL_LDFLAGS) $(LDLIBS)

install: $(TARGET)
	install -d "$(INSTALL_ROOT)$(BINDIR)"
	install -m 0755 $(TARGET) "$(INSTALL_ROOT)$(BINDIR)/$(TARGET)"
	@if [ -n "$(STRIP)" ]; then \
		"$(STRIP)" -s "$(INSTALL_ROOT)$(BINDIR)/$(TARGET)" 2>/dev/null || true; \
	fi
	@if [ -n "$(INSTALL_ROOT)" ]; then \
		install -d "$(INSTALL_ROOT)/root/test"; \
		ln -snf "../../usr/bin/$(TARGET)" "$(INSTALL_ROOT)/root/test/$(TARGET)"; \
	fi

clean:
	rm -f $(TARGET) $(OBJS)
