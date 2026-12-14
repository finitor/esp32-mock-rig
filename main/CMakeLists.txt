idf_component_register(SRCS "main.c" "health.c" "status_led.c" "storage.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES cat_civ cat_yaesu rig_ic705 rig_g90 rig_ft991a audio_dsp audio_engine mock_ctl ui usb_composite clips
                                     web_console wifi_net link coord esp_psram esp_driver_rmt esp_timer nvs_flash esp_partition)
