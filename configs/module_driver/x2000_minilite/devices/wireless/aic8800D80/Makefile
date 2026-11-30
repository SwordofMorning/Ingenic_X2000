PWD := $(shell pwd)

CONFIG_AIC8800_BTLPM_SUPPORT := n
CONFIG_AIC8800_WLAN_SUPPORT ?= m
CONFIG_AIC_WLAN_SUPPORT ?= m

CONFIG_AIC_FW_PATH ?= /lib/firmware/aic_fw
export CONFIG_AIC_FW_PATH

obj-$(CONFIG_AIC8800_BTLPM_SUPPORT) += aic8800_btlpm/
obj-$(CONFIG_AIC8800_WLAN_SUPPORT) += aic8800_fdrv/
obj-$(CONFIG_AIC_WLAN_SUPPORT) += aic8800_bsp/

# Platform support list
CONFIG_PLATFORM_ROCKCHIP ?= n
CONFIG_PLATFORM_ALLWINNER ?= n
CONFIG_PLATFORM_INGENIC_TXX ?= y
CONFIG_PLATFORM_AMLOGIC ?= n
CONFIG_PLATFORM_UBUNTU ?= n

ifeq ($(CONFIG_PLATFORM_INGENIC_TXX), y)
ccflags-$(CONFIG_PLATFORM_INGENIC_TXX) += -DCONFIG_INGENIC_TXX
ARCH ?= mips
CROSS_COMPILE ?= mips-linux-gnu-
endif

# MSC1 is handled by built-in sdhci-ingenic.c (exports ingenic_mmc_manual_detect/clk_ctrl);
# only out-of-tree utils.ko symbols (param_gpio_ops, gpio_to_str) are needed here.
KBUILD_EXTRA_SYMBOLS := $(DRIVERS_DIR)/drivers/utils/Module.symvers

EXTRA_CFLAGS += -I$(src)/include
EXTRA_CFLAGS += -I$(DRIVERS_DIR) -I$(DRIVERS_DIR)/include/
EXTRA_CFLAGS += -I$(SOC_DIR)/include/
EXTRA_CFLAGS += -include $(DRIVERS_DIR)/config.h

all: modules
modules:
	$(MAKE) -C $(KERNEL_DIR) M=$(PWD) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) modules

uninstall:
	rm -rfv $(MODDESTDIR)/aic8800_bsp.ko
	rm -rfv $(MODDESTDIR)/aic8800_fdrv.ko
	/sbin/depmod -a ${KERNEL_DIR}

clean:
	$(MAKE) -C aic8800_bsp clean
	$(MAKE) -C aic8800_fdrv clean
	rm -rf modules.order Module.symvers .tmp_versions/
