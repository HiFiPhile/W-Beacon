/*
 * W-Beacon: Wi-Fi AP test beacon for ESP32-S3 USB dongles
 *   - LilyGO T-Dongle-S3 and Pocket-Dongle-S3 (runtime selectable)
 *   - SoftAP with SSID / PSK / auth / channel / TX power ... configurable over USB console
 *   - HTTP dashboard + JSON / Prometheus metrics for connected clients
 *   - iperf3 server
 *   - status on the 0.96" LCD
 */
#include "nvs_flash.h"
#include "esp_log.h"
#include "config.h"
#include "wifi_ap.h"
#include "metrics.h"
#include "iperf3.h"
#include "web.h"
#include "ui.h"
#include "console_cmds.h"

#define TAG "main"

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    esp_log_level_set("wifi", ESP_LOG_WARN);
    esp_log_level_set("wifi_init", ESP_LOG_WARN);
    esp_log_level_set("phy_init", ESP_LOG_WARN);

    config_init();
    ESP_ERROR_CHECK(wifi_ap_init());

    const char *step = NULL;
    if (wifi_ap_apply(&g_cfg, &step) != ESP_OK) {
        ESP_LOGE(TAG, "stored AP settings rejected at %s, falling back to defaults", step);
        wb_config_t c;
        config_defaults(&c);
        c.board = g_cfg.board;
        config_commit(&c);
        g_staged = c;
        if (wifi_ap_apply(&g_cfg, &step) != ESP_OK) {
            /* keep going: the USB console below can still be used to fix things */
            ESP_LOGE(TAG, "AP could not be started (%s); use the console to reconfigure", step);
        }
    }

    metrics_init();
    iperf3_init();
    iperf3_configure(g_cfg.iperf_en, g_cfg.iperf_port);
    web_start();
    ui_start();
    console_start();
    ESP_LOGI(TAG, "W-Beacon %s ready. Type 'help' on this console.", WB_FW_VERSION);
}
