#-------------------------------------------------------
# Built-in (=y) in xImage via module_drivers/drivers/md_builtin;
# kept as a no-op stub so MD_X2000_510_CAMERA_VIC select & package_depends
# stay satisfied without building duplicate rmem_manager.ko or stale Module.symvers.
package_name = rmem_manager
package_depends = utils
package_module_src =
package_make_hook =
package_init_hook = rmem_manager_builtin_stub_cleanup
package_finalize_hook =
package_clean_hook =
#-------------------------------------------------------

define rmem_manager_builtin_stub_cleanup
	$(Q)rm -f drivers/rmem_manager/Module.symvers drivers/rmem_manager/rmem_manager.ko output/rmem_manager.ko output/rmem_manager.sh
endef
