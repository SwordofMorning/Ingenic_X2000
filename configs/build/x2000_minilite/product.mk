package_name-$(APP_libutils2) = libutils2
include tools/package_common.mk

package_name-$(APP_libhardware2) = libhardware2
include tools/package_common.mk

package_name-$(APP_lib2d) = lib2d
include tools/package_common.mk

package_name-$(APP_wireless_aic8800d80) = wireless/aicsemi/aic8800d80
include tools/package_common.mk

package_name-$(APP_wireless_atbm603x) = wireless/altobeam/atbm603x
include tools/package_common.mk

package_name-$(APP_wireless_bcm) = wireless/bcm
include tools/package_common.mk

package_name-$(APP_wireless_esp32) = wireless/espressif/esp32
include tools/package_common.mk

package_name-$(APP_wireless_esp8089) = wireless/espressif/esp8089
include tools/package_common.mk

package_name-$(APP_wireless_hi3861l) = wireless/hisilicon/hi3861l
include tools/package_common.mk

package_name-$(APP_wireless_ssv6x5x) = wireless/icommsemi/ssv6x5x
include tools/package_common.mk

package_name-$(APP_wireless_luat) = wireless/luat
include tools/package_common.mk

package_name-$(APP_wireless_quectel_4G) = wireless/quectel/4G
include tools/package_common.mk

package_name-$(APP_wireless_fcs950uab) = wireless/quectel/fcs950uab
include tools/package_common.mk

package_name-$(APP_wireless_realtek) = wireless/realtek
include tools/package_common.mk

package_name-$(APP_wireless_realtek_rtl8733bs) = wireless/realtek/rtl8733bs
include tools/package_common.mk

package_name-$(APP_libimpf) = libimpf
include tools/package_common.mk

package_name-$(APP_libisp) = libisp
include tools/package_common.mk

# Build third_party/speexdsp BEFORE libmedia (libmedia links -lspeexdsp and
# includes <speex/speex_echo.h> installed to FS_STAGING_DIR by speexdsp).
package_name-$(APP_speexdsp) = third_party/speexdsp
include tools/package_common.mk

package_name-$(APP_libmedia) = libmedia
include tools/package_common.mk

package_name-$(APP_FaceApp) = demos/faceapp
include tools/package_common.mk

package_name-$(APP_EVOL) = demos/evol/porting
include tools/package_common.mk

package_name-$(APP_ILOCKAPP) = demos/ilockapp
include tools/package_common.mk

package_name-$(APP_SCANCODE) = demos/scancode
include tools/package_common.mk

package_name-$(APP_H264_MULTI_DECODE_DISPLAY) = demos/multi_decode_display
include tools/package_common.mk

package_name-$(APP_test_shell) = factory_test
include tools/package_common.mk

package_name-$(APP_INGENIC_ALG) = demos/ingenic_alg_lib
include tools/package_common.mk

package_name-$(APP_TUYAIPC) = demos/tuya
include tools/package_common.mk

package_name-$(APP_usb_mtp) = third_party/usb_mtp
include tools/package_common.mk

package_name-$(APP_iniparser) = third_party/libiniparser
include tools/package_common.mk

package_name-$(APP_alsa_aeq) = third_party/alsa_aeq
include tools/package_common.mk

package_name-$(APP_lvgl) = third_party/lvgl
include tools/package_common.mk

package_name-$(APP_hping3) = third_party/hping3
include tools/package_common.mk

package_name-$(APP_awtk) = third_party/awtk
include tools/package_common.mk
