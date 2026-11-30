CROSS_COMPILE = /home/robin/work/Linux/tools/toolchains/mips-gcc720-glibc229/bin/mips-linux-gnu-

LDFLAGS := -lpthread

default: all

all: wifi_test bt_test

wifi_test: wifi_test.o
	$(CROSS_COMPILE)gcc $+ -o $@

bt_test: bt_test.o
	$(CROSS_COMPILE)gcc $+ $(LDFLAGS) -o $@

%.o: %.c
	$(CROSS_COMPILE)gcc -c $+ -o $@

install:
	$(Q)cp bt_test $(FS_TARGET_DIR)/usr/bin/
	@echo "  installed ble_app"

clean:
	$(Q)rm -f $(FS_TARGET_DIR)/usr/bin/bt_test
	@echo "  removed ble_app"
