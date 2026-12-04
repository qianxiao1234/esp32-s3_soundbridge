idf_component_register(
    SRCS "src/miplay_sdk.c" "src/miplay_mdns.c" "src/miplay_ctrl.c" "src/miplay_crypto.c" "src/miplay_rtsp.c"
    INCLUDE_DIRS "include"
    REQUIRES mdns esp_netif lwip nvs_flash esp_wifi mbedtls
)
