#-------------------------------------------------------
# Built-in (=y) in xImage via module_drivers/drivers/md_builtin;
# kept as a no-op stub so camera/aic8800 package_depends stay satisfied
# without building duplicate utils.ko or stale Module.symvers.
package_name = utils
package_depends =
package_module_src =
package_make_hook =
package_init_hook = utils_builtin_stub_cleanup
package_finalize_hook =
package_clean_hook =
#-------------------------------------------------------

define utils_builtin_stub_cleanup
	$(Q)rm -f drivers/utils/Module.symvers drivers/utils/utils.ko output/utils.ko output/utils.sh
endef
