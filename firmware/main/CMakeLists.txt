idf_component_register(
    SRCS "main.c" "ui.c" "sensors.c" "gps.c" "nfc.c" "lora.c" "leds.c"
         "inputs.c" "storage.c" "audio_test.c" "ui_compass.c" "ui_intro.c"
         "journey_port.c" "ui_journey.c" "update.c" "ui_cal.c" "c6_update.c" "logbuf.c" "ball_jpeg.c" "freeze_watch.c" "video.c" "access.c"
         "fonts/font_cinzel_56.c" "fonts/font_cinzel_bold_46.c"
         "fonts/font_cinzel_30.c" "fonts/font_inter_22.c" "fonts/font_inter_36.c"
    INCLUDE_DIRS "."
    REQUIRES esp_driver_gpio esp_driver_i2c esp_driver_spi esp_adc
             esp_driver_rmt fatfs app_update nvs_flash
             esp_timer liahona_radio journey minimp3 cjson
             esp_wifi esp_netif esp_event esp_http_client esp_https_ota mbedtls
             esp_hosted esp_app_format esp_system esp_driver_jpeg
)

# logbuf.c records a crash's reason and registers in the log ring before the
# normal panic handler runs (the ball has no USB console once it's assembled).
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")
