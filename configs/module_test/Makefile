# Top-level dispatcher Makefile for standalone X2000 Mini-Lite module_test CLIs.
#
# Each tool lives in its own subdirectory configs/module_test/<tool>/ with a
# Makefile producing <tool>/<tool> (or defining an install target).
#
# build.sh syncs configs/module_test/ into build/<product>/module_test/ and
# builds/installs stripped binaries into:
#   $(DESTDIR)/usr/bin/<tool>      (mode 0755)
#   $(DESTDIR)/root/test/<tool> -> ../../usr/bin/<tool>
#
# Note: CFLAGS/CXXFLAGS/LDFLAGS are exported in the environment rather than
# forced on the child make command line so sub-Makefiles that append (-I...,
# -lrt, -lm, etc.) or set tool-specific flags are never clobbered.

SDK_ROOT      ?= $(abspath ..)
ifeq ($(strip $(SYSROOT)),)
  ifneq ($(wildcard $(SDK_ROOT)/buildroot/buildroot/output/staging/usr/include),)
    SYSROOT   := $(SDK_ROOT)/buildroot/buildroot/output/staging
  else ifneq ($(wildcard $(abspath ../..)/build/x2000_minilite/buildroot/buildroot/output/staging/usr/include),)
    SYSROOT   := $(abspath ../..)/build/x2000_minilite/buildroot/buildroot/output/staging
  else
    SYSROOT   := $(SDK_ROOT)/buildroot/buildroot/output/staging
  endif
endif
ifeq ($(strip $(DESTDIR)),)
  ifneq ($(wildcard $(SDK_ROOT)/buildroot/buildroot/output/target/usr),)
    DESTDIR   := $(SDK_ROOT)/buildroot/buildroot/output/target
  else ifneq ($(wildcard $(abspath ../..)/build/x2000_minilite/buildroot/buildroot/output/target/usr),)
    DESTDIR   := $(abspath ../..)/build/x2000_minilite/buildroot/buildroot/output/target
  else
    DESTDIR   := $(SDK_ROOT)/buildroot/buildroot/output/target
  endif
endif
TARGET_DIR    ?= $(DESTDIR)

CROSS_COMPILE ?= mips-linux-gnu-
HOSTCC        ?= gcc
ifeq ($(origin CC),default)
CC            := $(CROSS_COMPILE)gcc
endif
ifeq ($(origin CXX),default)
CXX           := $(CROSS_COMPILE)g++
endif
ifeq ($(origin AR),default)
AR            := $(CROSS_COMPILE)ar
endif
CC            ?= $(CROSS_COMPILE)gcc
CXX           ?= $(CROSS_COMPILE)g++
AR            ?= $(CROSS_COMPILE)ar
STRIP         ?= $(CROSS_COMPILE)strip

CFLAGS   ?= -EL -march=mips32r5 -mabi=32 -mnan=2008 -mfp64 -mmsa -D_FILE_OFFSET_BITS=64 -O2 -Wall
CXXFLAGS ?= $(CFLAGS)
LDFLAGS  ?=

ifneq ($(strip $(SYSROOT)),)
  ifneq ($(wildcard $(SYSROOT)/usr/include),)
    ifeq (,$(findstring --sysroot,$(CFLAGS)))
      CFLAGS   += --sysroot=$(SYSROOT) -I$(SYSROOT)/usr/include
    endif
    ifeq (,$(findstring --sysroot,$(CXXFLAGS)))
      CXXFLAGS += --sysroot=$(SYSROOT) -I$(SYSROOT)/usr/include
    endif
    ifeq (,$(findstring --sysroot,$(LDFLAGS)))
      LDFLAGS  += --sysroot=$(SYSROOT) -L$(SYSROOT)/usr/lib -L$(SYSROOT)/lib -Wl,-rpath-link,$(SYSROOT)/usr/lib -Wl,-rpath-link,$(SYSROOT)/lib
    endif
  endif
endif

# Auto-discover all tool subdirectories containing a Makefile unless overridden.
SUBDIRS ?= $(sort $(patsubst %/Makefile,%,$(wildcard */Makefile)))

export SDK_ROOT SYSROOT DESTDIR TARGET_DIR CROSS_COMPILE HOSTCC CC CXX AR STRIP CFLAGS CXXFLAGS LDFLAGS

.PHONY: all install clean list

all:
	@if [ -z "$(SUBDIRS)" ]; then \
		echo "  [module_test] no tool subdirectories found, nothing to build"; \
	else \
		for dir in $(SUBDIRS); do \
			if [ ! -f "$$dir/Makefile" ]; then \
				echo "ERROR: module_test subdir '$$dir' missing Makefile" >&2; \
				exit 1; \
			fi; \
			echo "  [module_test] building $$dir"; \
			$(MAKE) -C "$$dir" \
				SDK_ROOT="$(SDK_ROOT)" \
				SYSROOT="$(SYSROOT)" \
				CROSS_COMPILE="$(CROSS_COMPILE)" \
				HOSTCC="$(HOSTCC)" \
				CC="$(CC)" \
				CXX="$(CXX)" \
				AR="$(AR)" \
				STRIP="$(STRIP)" || exit $$?; \
		done; \
	fi

install: all
	@if [ -z "$(SUBDIRS)" ]; then \
		echo "  [module_test] no tool subdirectories found, nothing to install"; \
	else \
		mkdir -p "$(DESTDIR)/usr/bin" "$(DESTDIR)/root/test" || exit $$?; \
		for dir in $(SUBDIRS); do \
			tool="$$(basename "$$dir")"; \
			if [ -x "$$dir/$$tool" ]; then \
				cp -f "$$dir/$$tool" "$(DESTDIR)/usr/bin/$$tool" || exit $$?; \
				chmod 0755 "$(DESTDIR)/usr/bin/$$tool" || exit $$?; \
				if [ -n "$(STRIP)" ]; then \
					"$(STRIP)" -s "$(DESTDIR)/usr/bin/$$tool" 2>/dev/null || true; \
				fi; \
				ln -snf "../../usr/bin/$$tool" "$(DESTDIR)/root/test/$$tool" || exit $$?; \
				echo "  [module_test] installed /usr/bin/$$tool (+ /root/test/$$tool)"; \
			elif $(MAKE) -C "$$dir" -n install >/dev/null 2>&1; then \
				$(MAKE) -C "$$dir" \
					DESTDIR="$(DESTDIR)" \
					TARGET_DIR="$(DESTDIR)" \
					SDK_ROOT="$(SDK_ROOT)" \
					SYSROOT="$(SYSROOT)" \
					CROSS_COMPILE="$(CROSS_COMPILE)" \
					HOSTCC="$(HOSTCC)" \
					CC="$(CC)" \
					CXX="$(CXX)" \
					AR="$(AR)" \
					STRIP="$(STRIP)" \
					install || exit $$?; \
				if [ -x "$(DESTDIR)/usr/bin/$$tool" ]; then \
					ln -snf "../../usr/bin/$$tool" "$(DESTDIR)/root/test/$$tool" || exit $$?; \
				fi; \
			else \
				echo "ERROR: module_test '$$dir' did not produce executable $$dir/$$tool" >&2; \
				exit 1; \
			fi; \
		done; \
	fi

clean:
	@if [ -z "$(SUBDIRS)" ]; then \
		echo "  [module_test] no tool subdirectories found, nothing to clean"; \
	else \
		for dir in $(SUBDIRS); do \
			if [ -f "$$dir/Makefile" ]; then \
				echo "  [module_test] cleaning $$dir"; \
				$(MAKE) -C "$$dir" clean || exit $$?; \
			fi; \
		done; \
	fi

list:
	@echo "$(SUBDIRS)"
