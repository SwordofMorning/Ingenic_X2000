#-------------------------------------------------------
package_name = lcd_sy049wdm01
package_depends = utils soc_fb
package_module_src = devices/lcd/x2000/lcd_sy049wdm01
package_make_hook =
package_init_hook =
package_finalize_hook = lcd_sy049wdm01_finalize_hook
package_clean_hook =
#-------------------------------------------------------

lcd_sy049wdm01_init_file = output/lcd_sy049wdm01.sh

define lcd_sy049wdm01_finalize_hook
	$(Q)cp devices/lcd/x2000/lcd_sy049wdm01/lcd_sy049wdm01.ko output/
	$(Q)echo -n 'insmod lcd_sy049wdm01.ko' > $(lcd_sy049wdm01_init_file)
	$(Q)echo -n ' default_mode=$(or $(MD_X2000_SY049WDM01_DEFAULT_MODE),960p50)' >> $(lcd_sy049wdm01_init_file)
	$(Q)echo >> $(lcd_sy049wdm01_init_file)
endef
