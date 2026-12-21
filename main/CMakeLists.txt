idf_component_register(
    SRCS "main.c" "ir_core.c" "ir_store.c" "ir_sched.c" "wifi_mgr.c" "web_server.c" "ir_probe.c"
    INCLUDE_DIRS "."
    EMBED_TXTFILES "index.html"
    REQUIRES esp_wifi esp_netif nvs_flash esp_driver_rmt esp_driver_gpio esp_driver_uart
             esp_timer esp_http_server lwip esp_pm
)
