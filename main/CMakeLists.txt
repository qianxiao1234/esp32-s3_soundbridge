idf_component_register(SRCS "main.c"
                            "net_wifi.c"
                            "ssdp.c"
                            "upnp_desc.c"
                            "upnp_srv.c"
                            "audio_pipe.c"
                            "usb_audio.c"
                            "miplay_audio.c"
                            "source_arbiter.c"
                            "st7735.c"
                            "lcd_ui.c"
                       INCLUDE_DIRS "."
                       REQUIRES esp_wifi nvs_flash esp_http_server esp_http_client
                                esp_driver_i2s esp_driver_gpio esp_driver_spi esp_timer app_update
                                esp_partition
                                minimp3 dr_flac minimp4 espressif__esp_audio_codec
                                usb_device_uac miplay_sdk)
