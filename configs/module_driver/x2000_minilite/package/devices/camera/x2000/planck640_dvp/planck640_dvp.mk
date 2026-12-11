#-------------------------------------------------------
package_name = sensor_planck640_dvp
package_depends = utils soc_camera
package_module_src = devices/camera/x2000/planck640_dvp
package_make_hook =
package_init_hook =
package_finalize_hook = sensor_planck640_dvp_finalize_hook
package_clean_hook =
#-------------------------------------------------------

shell_sensor_init_file_planck640_dvp = output/sensor_planck640_dvp.sh

define sensor_planck640_dvp_finalize_hook
	$(if $(MD_X2000_SENSOR_PLANCK640_DVP), $(Q)cp devices/camera/x2000/planck640_dvp/sensor_planck640_dvp.ko output/)
	$(if $(MD_X2000_SENSOR_PLANCK640_DVP), $(Q)echo -n 'insmod sensor_planck640_dvp.ko' > $(shell_sensor_init_file_planck640_dvp))
	$(if $(MD_X2000_SENSOR_PLANCK640_DVP), $(Q)echo -n ' cam_bus_num=$(or $(MD_X2000_PLANCK640_DVP_CAM_BUSNUM),0)' >> $(shell_sensor_init_file_planck640_dvp))
	$(if $(MD_X2000_SENSOR_PLANCK640_DVP), $(Q)echo -n ' width=$(or $(MD_X2000_PLANCK640_DVP_WIDTH),640)' >> $(shell_sensor_init_file_planck640_dvp))
	$(if $(MD_X2000_SENSOR_PLANCK640_DVP), $(Q)echo -n ' height=$(or $(MD_X2000_PLANCK640_DVP_HEIGHT),516)' >> $(shell_sensor_init_file_planck640_dvp))
	$(if $(MD_X2000_SENSOR_PLANCK640_DVP), $(Q)echo -n ' dma_mode=$(or $(MD_X2000_PLANCK640_DVP_DMA_MODE),6)' >> $(shell_sensor_init_file_planck640_dvp))
	$(if $(MD_X2000_SENSOR_PLANCK640_DVP), $(Q)echo >> $(shell_sensor_init_file_planck640_dvp))
endef
