idf_component_register(SRCS "main.c" "yami_net.c" "yami_audio.c" "yami_camera.c" "yami_ws.c" "yami_nvs.c"
    PRIV_REQUIRES app_display app_hello esp_iris esp_mosaico_app_recovery
        esp_mosaico_gsp_bundle esp_mosaico_gsp_iris mosaico_module_interact mosaico_module_camera mosaico_module_mgr
        esp-mosaico-bsp esp_codec_dev esp-sr esp_driver_jpeg esp_driver_i2c
        esp_wifi esp_netif esp_event esp_http_client esp-tls esp_timer nvs_flash log)
