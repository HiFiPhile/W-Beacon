#include <string.h>
#include "wifi_ap.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "dhcps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lwip/inet.h"

#define TAG "wifi_ap"
#define EVLOG_LEN 48

typedef struct {
    bool     used;
    uint8_t  mac[6];
    uint8_t  aid;
    int64_t  t_conn_us;
    uint32_t ip;
    char     hostname[WB_HOSTNAME_LEN];
} sta_slot_t;

static esp_netif_t *s_netif;
static SemaphoreHandle_t s_lock;
static sta_slot_t s_sta[WB_MAX_CLIENTS];
static wb_event_t s_evlog[EVLOG_LEN];
static int s_ev_head, s_ev_count;
static bool s_running;
static bool s_started;          /* esp_wifi_start() succeeded at least once */
static uint32_t s_assoc_total, s_disassoc_total, s_restarts;
static uint32_t s_cur_ip;
static int s_cur_gw = -1;      /* DHCP router/DNS offer currently configured */
static SemaphoreHandle_t s_apply_lock;

static uint32_t uptime_s(void) { return (uint32_t)(esp_timer_get_time() / 1000000); }

static void evlog_add(uint8_t type, const uint8_t *mac, uint8_t aid, uint16_t reason, uint32_t ip)
{
    wb_event_t *e = &s_evlog[s_ev_head];
    memset(e, 0, sizeof(*e));
    e->t_s = uptime_s();
    e->type = type;
    e->aid = aid;
    e->reason = reason;
    e->ip = ip;
    if (mac) memcpy(e->mac, mac, 6);
    s_ev_head = (s_ev_head + 1) % EVLOG_LEN;
    if (s_ev_count < EVLOG_LEN) s_ev_count++;
}

static sta_slot_t *slot_find(const uint8_t *mac)
{
    for (int i = 0; i < WB_MAX_CLIENTS; i++) {
        if (s_sta[i].used && memcmp(s_sta[i].mac, mac, 6) == 0) return &s_sta[i];
    }
    return NULL;
}

static sta_slot_t *slot_alloc(const uint8_t *mac)
{
    sta_slot_t *s = slot_find(mac);
    if (s) return s;
    for (int i = 0; i < WB_MAX_CLIENTS; i++) {
        if (!s_sta[i].used) {
            memset(&s_sta[i], 0, sizeof(s_sta[i]));
            s_sta[i].used = true;
            memcpy(s_sta[i].mac, mac, 6);
            return &s_sta[i];
        }
    }
    return NULL;
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    switch (id) {
    case WIFI_EVENT_AP_START:
        s_running = true;
        evlog_add(WB_EV_AP_START, NULL, 0, 0, 0);
        break;
    case WIFI_EVENT_AP_STOP:
        s_running = false;
        memset(s_sta, 0, sizeof(s_sta));
        evlog_add(WB_EV_AP_STOP, NULL, 0, 0, 0);
        break;
    case WIFI_EVENT_AP_STACONNECTED: {
        wifi_event_ap_staconnected_t *e = data;
        sta_slot_t *s = slot_alloc(e->mac);
        if (s) {
            s->aid = e->aid;
            s->t_conn_us = esp_timer_get_time();
            s->ip = 0;
            s->hostname[0] = 0;
        }
        s_assoc_total++;
        evlog_add(WB_EV_CONNECT, e->mac, e->aid, 0, 0);
        ESP_LOGI(TAG, "STA " MACSTR " joined, AID=%d", MAC2STR(e->mac), e->aid);
        break;
    }
    case WIFI_EVENT_AP_STADISCONNECTED: {
        wifi_event_ap_stadisconnected_t *e = data;
        sta_slot_t *s = slot_find(e->mac);
        uint32_t ip = s ? s->ip : 0;
        if (s) s->used = false;
        s_disassoc_total++;
        evlog_add(WB_EV_DISCONNECT, e->mac, e->aid, e->reason, ip);
        ESP_LOGI(TAG, "STA " MACSTR " left, AID=%d reason=%d (%s)", MAC2STR(e->mac), e->aid,
                 e->reason, wifi_reason_str(e->reason));
        break;
    }
    default:
        break;
    }
    xSemaphoreGive(s_lock);
}

/* called by our DHCP server when a lease is bound */
static void on_lease(const uint8_t mac[6], uint32_t ip, const char *hostname)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    sta_slot_t *s = slot_find(mac);
    if (s) {
        s->ip = ip;                                    /* 0: released / declined */
        if (ip) strlcpy(s->hostname, hostname, sizeof(s->hostname));
    }
    if (ip) evlog_add(WB_EV_IP, mac, s ? s->aid : 0, 0, ip);
    xSemaphoreGive(s_lock);
    esp_ip4_addr_t a = { .addr = ip };
    if (ip) ESP_LOGI(TAG, "lease " IPSTR " -> " MACSTR " %s", IP2STR(&a), MAC2STR(mac), hostname);
    else ESP_LOGI(TAG, "lease of " MACSTR " released", MAC2STR(mac));
}

esp_err_t wifi_ap_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_apply_lock = xSemaphoreCreateMutex();
    configASSERT(s_lock && s_apply_lock);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    /* AP netif without the ESP-IDF DHCP server (it always advertises a DNS server) */
    esp_netif_inherent_config_t base = ESP_NETIF_INHERENT_DEFAULT_WIFI_AP();
    base.flags = (esp_netif_flags_t)(base.flags & ~ESP_NETIF_DHCP_SERVER);
    s_netif = esp_netif_create_wifi(WIFI_IF_AP, &base);
    ESP_ERROR_CHECK(esp_wifi_set_default_wifi_ap_handlers());
    if (wb_dhcps_start(on_lease) != ESP_OK)            /* keep booting: the console must stay usable */
        ESP_LOGE(TAG, "DHCP server failed to start; clients need static addresses");

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));
    esp_netif_ip_info_t ipi;
    esp_netif_get_ip_info(s_netif, &ipi);
    s_cur_ip = ipi.ip.addr;
    return ESP_OK;
}

static esp_err_t set_dhcp(uint32_t ip, bool gateway)
{
    esp_netif_ip_info_t ipi = { 0 };
    ipi.ip.addr = ip;
    ipi.gw.addr = ip;
    ipi.netmask.addr = htonl(0xFFFFFF00);
    esp_err_t err = esp_netif_set_ip_info(s_netif, &ipi);
    if (err != ESP_OK) return err;
    wb_dhcps_configure(ip, gateway);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_cur_ip = ip;
    s_cur_gw = gateway;
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

#define TRY(step, call) do { esp_err_t _e = (call); if (_e != ESP_OK) { if (errstep) *errstep = step; \
        ESP_LOGE(TAG, "%s failed: %s", step, esp_err_to_name(_e)); return _e; } } while (0)

static esp_err_t ap_apply_locked(const wb_config_t *c, const char **errstep);

esp_err_t wifi_ap_apply(const wb_config_t *c, const char **errstep)
{
    xSemaphoreTake(s_apply_lock, portMAX_DELAY);
    esp_err_t e = ap_apply_locked(c, errstep);
    xSemaphoreGive(s_apply_lock);
    return e;
}

static esp_err_t ap_apply_locked(const wb_config_t *c, const char **errstep)
{
    wifi_config_t wc = { 0 };
    size_t sl = strlen(c->ssid);
    memcpy(wc.ap.ssid, c->ssid, sl);
    wc.ap.ssid_len = sl;
    wc.ap.channel = c->channel;
    wc.ap.ssid_hidden = c->hidden;
    wc.ap.max_connection = c->max_conn;
    wc.ap.beacon_interval = c->beacon;
    wc.ap.dtim_period = c->dtim;

    switch (config_effective_auth(c)) {
    case WB_AUTH_OPEN:
        wc.ap.authmode = WIFI_AUTH_OPEN;
        break;
    case WB_AUTH_WPA3:
        wc.ap.authmode = WIFI_AUTH_WPA3_PSK;
        wc.ap.pairwise_cipher = WIFI_CIPHER_TYPE_CCMP;
        wc.ap.pmf_cfg.capable = true;
        wc.ap.pmf_cfg.required = true;
        wc.ap.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
        break;
    case WB_AUTH_WPA2WPA3:
        wc.ap.authmode = WIFI_AUTH_WPA2_WPA3_PSK;
        wc.ap.pairwise_cipher = WIFI_CIPHER_TYPE_CCMP;
        wc.ap.pmf_cfg.capable = true;
        wc.ap.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
        break;
    case WB_AUTH_WPAWPA2:
        wc.ap.authmode = WIFI_AUTH_WPA_WPA2_PSK;
        wc.ap.pairwise_cipher = WIFI_CIPHER_TYPE_TKIP_CCMP;
        break;
    case WB_AUTH_WPA2:
    default:
        wc.ap.authmode = WIFI_AUTH_WPA2_PSK;
        wc.ap.pairwise_cipher = WIFI_CIPHER_TYPE_CCMP;
        wc.ap.pmf_cfg.capable = true;
        break;
    }
    if (wc.ap.authmode != WIFI_AUTH_OPEN) {
        memcpy(wc.ap.password, c->psk, strnlen(c->psk, 64));
    }

    uint8_t proto = WIFI_PROTOCOL_11B;
    if (c->proto >= WB_PROTO_BG) proto |= WIFI_PROTOCOL_11G;
    if (c->proto >= WB_PROTO_BGN) proto |= WIFI_PROTOCOL_11N;
    wifi_bandwidth_t bw = (c->bw40 && c->proto == WB_PROTO_BGN) ? WIFI_BW40 : WIFI_BW20;

    /* always stop first: s_running is event-driven and may lag behind */
    esp_err_t se = esp_wifi_stop();
    if (se == ESP_OK && s_started) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_restarts++;
        xSemaphoreGive(s_lock);
    }
    else if (se != ESP_ERR_WIFI_NOT_STARTED) TRY("wifi_stop", se);
    TRY("set_country", esp_wifi_set_country_code(c->country, true));
    TRY("set_protocol", esp_wifi_set_protocol(WIFI_IF_AP, proto));
    TRY("set_bandwidth", esp_wifi_set_bandwidth(WIFI_IF_AP, bw));
    TRY("set_config", esp_wifi_set_config(WIFI_IF_AP, &wc));
    if (c->ip != s_cur_ip || (int)c->gateway != s_cur_gw) TRY("set_dhcp", set_dhcp(c->ip, c->gateway));
    TRY("wifi_start", esp_wifi_start());
    s_started = true;
    TRY("set_tx_power", esp_wifi_set_max_tx_power((int8_t)c->power_q));

    int8_t pw = 0;
    esp_wifi_get_max_tx_power(&pw);
    ESP_LOGI(TAG, "AP '%s' ch%d %s %s %.2fdBm (req %.2f)", c->ssid, c->channel,
             bw == WIFI_BW40 ? "HT40" : "HT20", config_auth_name(config_effective_auth(c)),
             pw / 4.0, c->power_q / 4.0);
    return ESP_OK;
}

static const char *phy_str(const wifi_sta_info_t *s)
{
    if (s->phy_lr) return "LR";
    if (s->phy_11n) return "n";
    if (s->phy_11g) return "g";
    if (s->phy_11b) return "b";
    return "?";
}

int wifi_ap_get_clients(wb_client_t *out, int max)
{
    wifi_sta_list_t list;
    if (esp_wifi_ap_get_sta_list(&list) != ESP_OK) return 0;
    int n = 0;
    int64_t now = esp_timer_get_time();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < list.num && n < max; i++) {
        wb_client_t *c = &out[n++];
        memset(c, 0, sizeof(*c));
        memcpy(c->mac, list.sta[i].mac, 6);
        c->rssi = list.sta[i].rssi;
        c->phy = phy_str(&list.sta[i]);
        sta_slot_t *s = slot_find(c->mac);
        if (s) {
            c->aid = s->aid;
            c->ip = s->ip;
            strlcpy(c->hostname, s->hostname, sizeof(c->hostname));
            c->connected_s = (uint32_t)((now - s->t_conn_us) / 1000000);
        }
    }
    xSemaphoreGive(s_lock);

    /* the lease table is authoritative; the cached IP and ARP cover static clients */
    for (int i = 0; i < n; i++) {
        uint32_t ip;
        esp_netif_pair_mac_ip_t p = { 0 };
        memcpy(p.mac, out[i].mac, 6);
        if (wb_dhcps_lookup(out[i].mac, &ip)) {
            out[i].ip = ip;
        } else if (esp_netif_arp_get_client_by_mac(s_netif, &p) == ESP_OK && p.ip.addr) {
            out[i].ip = p.ip.addr;          /* static-IP clients */
        } else {
            out[i].ip = 0;
        }
    }
    return n;
}

void wifi_ap_get_info(wb_ap_info_t *o)
{
    memset(o, 0, sizeof(*o));
    esp_wifi_get_mac(WIFI_IF_AP, o->bssid);
    wifi_second_chan_t sc = WIFI_SECOND_CHAN_NONE;
    esp_wifi_get_channel(&o->channel, &sc);
    o->second = (int)sc;
    int8_t pw = 0;
    if (esp_wifi_get_max_tx_power(&pw) == ESP_OK) o->tx_power_dbm = pw / 4.0f;
    wifi_sta_list_t list;
    if (esp_wifi_ap_get_sta_list(&list) == ESP_OK) o->clients = list.num;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    o->running = s_running;
    o->ip = s_cur_ip;
    o->assoc_total = s_assoc_total;
    o->disassoc_total = s_disassoc_total;
    o->restarts = s_restarts;
    xSemaphoreGive(s_lock);
}

int wifi_ap_get_events(wb_event_t *out, int max)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int n = s_ev_count < max ? s_ev_count : max;
    for (int i = 0; i < n; i++) {
        int idx = (s_ev_head - 1 - i + EVLOG_LEN) % EVLOG_LEN;
        out[i] = s_evlog[idx];
    }
    xSemaphoreGive(s_lock);
    return n;
}

bool wifi_ap_find_by_ip(uint32_t ip, wb_client_t *out)
{
    wb_client_t list[WB_MAX_CLIENTS];
    int n = wifi_ap_get_clients(list, WB_MAX_CLIENTS), hits = 0;
    for (int i = 0; i < n; i++) {
        if (list[i].ip == ip) { *out = list[i]; hits++; }
    }
    return hits == 1;                          /* ambiguous (stale lease vs. static IP): unknown */
}

int wifi_ap_is_associated(const uint8_t mac[6])
{
    uint16_t aid = 0;
    esp_err_t e = esp_wifi_ap_get_sta_aid(mac, &aid);
    if (e == ESP_OK) return aid != 0;
    return e == ESP_ERR_NOT_FOUND ? 0 : -1;
}

esp_err_t wifi_ap_kick(const uint8_t mac[6])
{
    uint16_t aid = 0;
    esp_err_t err = esp_wifi_ap_get_sta_aid(mac, &aid);
    if (err != ESP_OK) return err;
    if (aid == 0) return ESP_ERR_NOT_FOUND;
    return esp_wifi_deauth_sta(aid);
}

const char *wifi_reason_str(uint16_t r)
{
    switch (r) {
    case 1:   return "unspecified";
    case 2:   return "auth expired";
    case 3:   return "deauth (STA leaving)";
    case 4:   return "inactivity";
    case 5:   return "AP full";
    case 6:   return "class2 from non-auth";
    case 7:   return "class3 from non-assoc";
    case 8:   return "disassoc (STA leaving)";
    case 13:  return "invalid IE";
    case 14:  return "MIC failure";
    case 15:  return "4-way handshake timeout";
    case 16:  return "group key timeout";
    case 17:  return "IE mismatch";
    case 23:  return "802.1X auth failed";
    case 24:  return "cipher rejected";
    case 34:  return "too many lost frames";
    case 200: return "beacon timeout";
    case 202: return "auth fail";
    case 203: return "assoc fail";
    case 204: return "handshake timeout";
    case 205: return "connection fail";
    case 209: return "SA query timeout";
    default:  return "other";
    }
}

const char *wifi_event_name(uint8_t t)
{
    switch (t) {
    case WB_EV_CONNECT:    return "connect";
    case WB_EV_DISCONNECT: return "disconnect";
    case WB_EV_IP:         return "dhcp";
    case WB_EV_AP_START:   return "ap_start";
    case WB_EV_AP_STOP:    return "ap_stop";
    default:               return "?";
    }
}
