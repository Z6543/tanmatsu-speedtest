idf_build_get_property(idf_target IDF_TARGET)
if("${idf_target}" STREQUAL "esp32p4")
	list(APPEND extra_requires esp_driver_ppa)
endif()

idf_component_register(
	SRCS
		"main.c"
		"bsp_lvgl.c"
	PRIV_REQUIRES
		esp_lcd
		esp_timer
		esp_http_client
		esp_netif
		esp_event
		esp_psram
		fatfs
		lwip
		nvs_flash
		badge-bsp
		tanmatsu-wifi
		nicolaielectronics__wifi-manager
		zh4ck-w5500-ethernet
		${extra_requires}
	INCLUDE_DIRS
		"."
)

idf_component_get_property(lvgl_lib lvgl COMPONENT_LIB)
idf_component_get_property(libpng_lib espressif__libpng COMPONENT_LIB)
target_link_libraries(${lvgl_lib} PUBLIC ${libpng_lib})

# Suppress format warnings in wifi-manager (uses %x for EventBits_t which is
# unsigned long on RISC-V P4 but the format string expects unsigned int)
idf_build_set_property(COMPILE_OPTIONS "-Wno-error=format=" APPEND)
