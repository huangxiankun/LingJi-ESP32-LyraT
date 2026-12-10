set(COMPONENT_SRCS "main.c" "upload_queue.c" "wifi_sta.c" "ainote_api.c" "mini_json.c" "app_config.c" "web_config.c")
set(COMPONENT_ADD_INCLUDEDIRS ".")

register_component(PRIV_REQUIRES json esp_http_server nvs_flash esp_wifi esp_netif)
