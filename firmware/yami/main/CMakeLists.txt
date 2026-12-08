idf_component_register(
    SRCS "main.c"
         "yami_net.c"
         "yami_audio.c"
         "yami_camera.c"
         "yami_ws.c"
         "yami_ws_codec.c"
         "yami_nvs.c"
         "yami_config.c"
         "yami_storage.c"
         "yami_local_engine.c"
         "yami_cloud_tc3_core.c"
         "yami_cloud_tc3.c"
         "yami_cloud_ai.c"
         "yami_voice_engine_server.c"
         "yami_voice_engine_pipeline.c"
         "yami_voice_engine_realtime.c"
         "yami_dingtalk_cmd.c"
         "yami_dingtalk.c"
         "yami_web.c"
         "yami_runtime.c"
    PRIV_REQUIRES app_display app_hello esp_iris esp_mosaico_app_recovery
        esp_mosaico_gsp_bundle esp_mosaico_gsp_iris mosaico_module_interact mosaico_module_camera mosaico_module_mgr
        esp-mosaico-bsp esp_codec_dev esp-sr esp_driver_jpeg esp_driver_i2c
        esp_wifi esp_netif esp_event esp_http_client esp_http_server esp-tls esp_timer nvs_flash log
        mbedtls lwip mdns joltwallet__littlefs
    EMBED_FILES "web_ui.html.gz")
