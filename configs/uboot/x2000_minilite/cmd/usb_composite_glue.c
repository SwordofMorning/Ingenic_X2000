/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * U-Boot 2013.07 USB composite framework unit for Mini-BIOS CDC-ACM gadget.
 * In U-Boot 2013.07, drivers/usb/gadget/composite.c is a header-style C unit
 * normally pulled in by g_serial.c; compiling it here lets x2000_mb_tsin01.h
 * omit dead CONFIG_CMD_USBSERIAL / CONFIG_USBSERIAL_FUNCTION (f_serial/g_serial).
 */

#include <common.h>
#include <errno.h>
#include <malloc.h>

#if defined(CONFIG_USB_GADGET) && !defined(CONFIG_USBSERIAL_FUNCTION) && \
    !defined(CONFIG_FASTBOOT_GADGET) && !defined(CONFIG_USBDOWNLOAD_GADGET) && \
    !defined(CONFIG_USB_JZ_BURNER_GADGET) && !defined(CONFIG_G_PRINTER_FUNCTION) && \
    !defined(CONFIG_USB_ETHER)
#include <linux/usb/composite.h>
#include "../drivers/usb/gadget/gadget_chips.h"
#include "../drivers/usb/gadget/composite.c"
#endif
