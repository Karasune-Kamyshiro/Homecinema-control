idf_component_register(
    SRCS main.c usb.c ble.c netz.c konfig.c tasten.c web.c schlaf.c esp_hid_gap.c
    INCLUDE_DIRS "."
    EMBED_TXTFILES index.html fb.html
    EMBED_FILES icon192.png icon512.png
    REQUIRES esp_tinyusb bt esp_hid nvs_flash esp_wifi esp_netif esp_event esp_http_client
             esp_http_server esp-tls json mbedtls lwip esp_timer app_update mdns esp_system)
