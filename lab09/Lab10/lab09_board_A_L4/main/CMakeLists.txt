set(srcs "main.c"
        "board.c")

# Lab 9, Level 4: esp_driver_tsens is needed for driver/temperature_sensor.h.
# Once PRIV_REQUIRES is given, main no longer gets every component implicitly,
# so the other components the code uses are listed too.
idf_component_register(SRCS "${srcs}"
                    INCLUDE_DIRS  "."
                    PRIV_REQUIRES esp_driver_tsens esp_timer bt nvs_flash example_init)
