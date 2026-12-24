# The camera fitted to this board is an OV02C10, and Espressif's sensor
# package has no driver for it. This driver is carried here; it registers
# itself with the sensor package in the same way the package's own sensors do.
idf_component_register(SRCS "ov02c10.c"
                       INCLUDE_DIRS "include"
                       PRIV_INCLUDE_DIRS "private_include"
                       REQUIRES esp_cam_sensor esp_sccb_intf
                       PRIV_REQUIRES esp_driver_gpio)

# Without this the linker drops the driver, because nothing else refers to it.
if(CONFIG_CAMERA_SENSOR_MOTOR_DETECT_METHOD_DYNAMIC_LINK)
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-u ov02c10_detect")
endif()
