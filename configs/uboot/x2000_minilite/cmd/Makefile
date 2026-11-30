# SPDX-License-Identifier: GPL-2.0+
#
# Mini-Lite X2000H custom U-Boot 2013.07 commands (ab_boot, mini_bios)
#

include $(TOPDIR)/config.mk

LIB	:= $(obj)libcmd.o

ifndef CONFIG_SPL_BUILD
COBJS-$(CONFIG_CMD_AB_BOOT) += ab_boot.o
COBJS-$(CONFIG_CMD_MINI_BIOS) += mini_bios.o usb_composite_glue.o
endif

COBJS	:= $(sort $(COBJS-y))
SRCS	:= $(COBJS:.o=.c)
OBJS	:= $(addprefix $(obj),$(COBJS))

all:	$(LIB)

$(LIB):	$(obj).depend $(OBJS)
	$(call cmd_link_o_target, $(OBJS))

#########################################################################

# defines $(obj).depend target
include $(SRCTREE)/rules.mk

sinclude $(obj).depend

#########################################################################
