idf_component_register(
    SRCS "main.c" "board.c" "config.c" "wifi_ap.c" "dhcps.c" "metrics.c" "web.c"
         "iperf3.c" "lcd.c" "ui.c" "led.c" "console_cmds.c"
    INCLUDE_DIRS "."
    EMBED_TXTFILES "web_index.html"
    PRIV_REQUIRES esp_driver_usb_serial_jtag esp_wifi esp_netif esp_event nvs_flash esp_http_server console
                  esp_driver_spi esp_driver_gpio esp_driver_ledc esp_driver_tsens
                  esp_timer lwip esp_app_format esp_system freertos log heap)
