idf_component_register(SRCS "onewire_example_main.c"
                       INCLUDE_DIRS "."
                       EMBED_FILES "index.html"
                       REQUIRES esp_wifi esp_event esp_netif nvs_flash esp_http_server esp_timer
                                espressif__onewire_bus espressif__ds18b20)
