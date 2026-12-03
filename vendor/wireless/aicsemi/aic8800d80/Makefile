
# 检查 .config.in include/config.h 是否有更新
make_sure_config_update:=$(shell tools/check_config.sh $(config_in) 2> /dev/null)

sinclude .config.in

# make V=1 可以看见Makefile运转的细节
ifneq ($(V),1)
Q = @
MAKE_ARG = --no-print-directory
else
Q =
MAKE_ARG =
endif

all:
	@echo "fix make warning" > /dev/null
	$(MAKE) -C aicrf_test -e all > /dev/null
	@ln -sf $(FS_TARGET_DIR)/tmp $(FS_TARGET_DIR)/var/lib/bluetooth

clean:
	@echo "fix make warning" > /dev/null
	$(MAKE) -C aicrf_test -e clean > /dev/null
	@rm -f $(FS_TARGET_DIR)/var/lib/bluetooth

ifeq ($(MD_BT_AIC_BOOT_UP),y)
	$(Q)cp bin/S53bt_aic_download_firmware $(FS_TARGET_DIR)/etc/init.d/
else
define INSTALL_AIC_BOOT_UP
	$(Q)rm -f $(FS_TARGET_DIR)/etc/init.d/S53bt_aic_download_firmware
endef
endif


ifeq ($(APP_wireless_aic8800d80),y)
define INSTALL_AIC_PACKAGE
	$(Q)cp bin/bt_enable_aic.sh $(FS_TARGET_DIR)/usr/bin/
	$(INSTALL_AIC_BOOT_UP)
endef
endif

ifeq ($(MD_WIFI_AIC_BOOT_UP),y)
define INSTALL_AIC_BOOT_UP
	$(Q)cp bin/S54wifi_aic_up $(FS_TARGET_DIR)/etc/init.d/
endef
else
define INSTALL_AIC_BOOT_UP
	$(Q)rm -f $(FS_TARGET_DIR)/etc/init.d/S54wifi_aic_up
endef
endif


ifeq ($(APP_wireless_realtek),y)
define INSTALL_AIC_PACKAGE
	$(INSTALL_AIC_BOOT_UP)
endef
endif

clean_install:
	$(if $(FS_TARGET_DIR),,$(error must set FS_TARGET_DIR))
	$(Q)rm -rf $(FS_TARGET_DIR)/lib/firmware/aic_fw
	$(Q)rm -rf $(FS_TARGET_DIR)/lib/firmware/aic_usb_fw
	$(Q)rm -f $(FS_TARGET_DIR)/usr/bin/wifi_up.sh
	$(Q)rm -f $(FS_TARGET_DIR)/usr/bin/wifi_down.sh
	$(Q)rm -f $(FS_TARGET_DIR)/usr/bin/get_burn_partition_macaddr.sh
	$(Q)rm -f $(FS_TARGET_DIR)/usr/bin/bt_enable_aic.sh
	$(Q)rm -f $(FS_TARGET_DIR)/etc/init.d/S53bt_aic_download_firmware
	$(Q)rm -f $(FS_TARGET_DIR)/etc/init.d/S54wifi_aic_up
	$(Q)rm -f $(FS_TARGET_DIR)/etc/init.d/S52wifi_aic_init_config
	$(Q)echo "  removed wifi_*.sh lib/firmware/aic_fw/ "
	$(Q)echo "  removed wifi_*.sh lib/firmware/aic_usb_fw/ "
	$(Q)echo "  removed bt_enable_aic.sh S53bt_aic_download_firmware "
	$(MAKE) -C aicrf_test -e clean > /dev/null

install:
	$(if $(FS_TARGET_DIR),,$(error must set FS_TARGET_DIR))
	$(Q)mkdir -p $(FS_TARGET_DIR)/lib/firmware/
	$(Q)rm -rf $(FS_TARGET_DIR)/lib/firmware/aic_fw
	$(Q)rm -rf $(FS_TARGET_DIR)/lib/firmware/aic_usb_fw
	$(Q)cp -r firmware/aic_fw/ $(FS_TARGET_DIR)/lib/firmware/
	$(Q)cp -r firmware/aic_usb_fw/ $(FS_TARGET_DIR)/lib/firmware/
	$(Q)cp bin/S53bt_aic_download_firmware $(FS_TARGET_DIR)/etc/init.d/
	$(Q)cp bin/wifi_up.sh $(FS_TARGET_DIR)/usr/bin/
	$(Q)cp bin/wifi_down.sh $(FS_TARGET_DIR)/usr/bin/
	$(Q)cp bin/get_burn_partition_macaddr.sh $(FS_TARGET_DIR)/usr/bin/
	$(Q)cp bin/S52wifi_aic_init_config $(FS_TARGET_DIR)/etc/init.d/
	$(Q)echo "  installed wifi_*.sh lib/firmware/aic_fw/ "
	$(Q)echo "  installed wifi_*.sh lib/firmware/aic_usb_fw/ "
	$(MAKE) -C aicrf_test -e install > /dev/null
	$(INSTALL_AIC_BOOT_UP)
	$(INSTALL_AIC_PACKAGE)
	$(Q)sed -i "s/BT_UART_DEV_PATH/$(shell echo $(MD_BT_UART_DEV_PATH) | sed "s/\\//\\\\\//g")/g" $(FS_TARGET_DIR)/usr/bin/bt_enable_aic.sh
.PHONY: all clean install
