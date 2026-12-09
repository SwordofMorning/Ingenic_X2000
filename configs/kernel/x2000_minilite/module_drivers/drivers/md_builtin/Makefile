# SPDX-License-Identifier: GPL-2.0
#
# Composite built-in targets preserving exact KBUILD_MODNAME ("utils",
# "rmem_manager", "soc_rotator", "soc_fb_layer_mixer", "soc_fb",
# "lcd_sy049wdm01") and strict fs_initcall_sync link order:
#   utils -> rmem_manager -> soc_rotator -> soc_fb_layer_mixer -> soc_fb -> lcd_sy049wdm01
#

ccflags-y += \
	-I$(srctree)/$(src)/src \
	-I$(srctree)/$(src)/src/include \
	-I$(srctree)/$(src)/src/soc/x2000_510 \
	-DMD_CHOICE_SOC_X2000_510=1 \
	-DMD_SOC_X2000_BASE=1 \
	-DMD_SOC_X2000_510=1 \
	-DMD_UTILS_LOG=1 \
	-DMD_UTILS_STRING=1 \
	-DMD_UTILS_GPIO=1 \
	-DMD_UTILS_I2C=1 \
	-DMD_UTILS_SPI=1 \
	-DMD_UTILS_CLOCK=1 \
	-DMD_UTILS_RING_MEM=1 \
	-Wno-declaration-after-statement

obj-$(CONFIG_MD_BUILTIN_UTILS)              += utils.o
obj-$(CONFIG_MD_BUILTIN_RMEM_MANAGER)       += rmem_manager.o
obj-$(CONFIG_MD_BUILTIN_SOC_ROTATOR)        += soc_rotator.o
obj-$(CONFIG_MD_BUILTIN_SOC_FB_LAYER_MIXER) += soc_fb_layer_mixer.o
obj-$(CONFIG_MD_BUILTIN_SOC_FB)             += soc_fb.o
obj-$(CONFIG_MD_BUILTIN_LCD_SY049WDM01)     += lcd_sy049wdm01.o

utils-y := \
	src/drivers/utils/assert.o \
	src/drivers/utils/utils_license.o \
	src/drivers/utils/pmu_parse.o \
	src/drivers/utils/utils_log.o \
	src/drivers/utils/gpio.o \
	src/drivers/utils/i2c.o \
	src/drivers/utils/spi.o \
	src/drivers/utils/clock.o \
	src/drivers/utils/string.o \
	src/drivers/utils/str_to_words.o \
	src/drivers/utils/str_to_long.o \
	src/drivers/utils/ring_mem.o

rmem_manager-y := \
	src/drivers/rmem_manager/rmem_manager_data.o

soc_rotator-y := \
	src/soc/x2000_510/rotator/rotator.o

soc_fb_layer_mixer-y := \
	src/soc/x2000_510/fb_layer_mixer/fb_layer_mixer.o \
	src/soc/x2000_510/fb_layer_mixer/dpu_hal.o

soc_fb-y := \
	src/soc/x2000_510/fb/jzfb.o

lcd_sy049wdm01-y := \
	src/devices/lcd/x2000/lcd_sy049wdm01/lcd_sy049wdm01_data.o
