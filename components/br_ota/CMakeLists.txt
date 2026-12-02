idf_component_register(SRCS "src/br_ota.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES app_update esp_http_server esp_http_client esp_https_ota
                                     esp_partition esp_event esp_netif esp_timer mbedtls json
                       EMBED_TXTFILES "web/ota.html")
