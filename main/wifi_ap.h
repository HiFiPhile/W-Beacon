#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "config.h"

#define WB_MAX_CLIENTS 15
#define WB_HOSTNAME_LEN 32

typedef struct {
    uint8_t  mac[6];
    uint8_t  aid;
    int8_t   rssi;
    const char *phy;        /* "b" "g" "n" "LR" */
    uint32_t ip;            /* lwIP byte order, 0 if not yet leased */
    char     hostname[WB_HOSTNAME_LEN];
    uint32_t connected_s;
} wb_client_t;

typedef struct {
    bool     running;
    uint8_t  bssid[6];
    uint8_t  channel;
    int      second;        /* 0 none, 1 above, 2 below */
    float    tx_power_dbm;  /* value actually set in the PHY */
    uint32_t ip;
    int      clients;
    uint32_t assoc_total;
    uint32_t disassoc_total;
    uint32_t restarts;
} wb_ap_info_t;

typedef enum { WB_EV_CONNECT = 0, WB_EV_DISCONNECT, WB_EV_IP, WB_EV_AP_START, WB_EV_AP_STOP } wb_ev_type_t;

typedef struct {
    uint32_t t_s;           /* uptime seconds */
    uint8_t  type;
    uint8_t  aid;
    uint16_t reason;
    uint8_t  mac[6];
    uint32_t ip;
} wb_event_t;

esp_err_t wifi_ap_init(void);
/* (Re)configure and restart the AP with *c. On failure *errstep names the failing call. */
esp_err_t wifi_ap_apply(const wb_config_t *c, const char **errstep);
int  wifi_ap_get_clients(wb_client_t *out, int max);
void wifi_ap_get_info(wb_ap_info_t *out);
int  wifi_ap_get_events(wb_event_t *out, int max);   /* newest first */
bool wifi_ap_find_by_ip(uint32_t ip, wb_client_t *out);
/* 1 associated, 0 confirmed not associated, -1 unknown (driver error) */
int  wifi_ap_is_associated(const uint8_t mac[6]);
esp_err_t wifi_ap_kick(const uint8_t mac[6]);
const char *wifi_reason_str(uint16_t reason);
const char *wifi_event_name(uint8_t type);
