#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include "metrics.h"
#include "config.h"
#include "board.h"
#include "wifi_ap.h"
#include "iperf3.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_mac.h"
#include "esp_app_desc.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/temperature_sensor.h"
#include "lwip/inet.h"
#include "lwip/stats.h"

#define TAG "metrics"

static temperature_sensor_handle_t s_tsens;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static float s_cpu[2];
static float s_temp = -273.0f;

/* lwIP STAT_COUNTERs are 16-bit; accumulate wrap-aware deltas every second */
enum { NS_IP_RX, NS_IP_TX, NS_IP_DROP, NS_TCP_RX, NS_TCP_TX, NS_TCP_DROP, NS_TCP_ERR,
       NS_UDP_RX, NS_UDP_TX, NS_UDP_DROP, NS_COUNT };
static const char *const s_ns_names[NS_COUNT] = { "ip_rx", "ip_tx", "ip_drop", "tcp_rx", "tcp_tx", "tcp_drop",
                                                  "tcp_err", "udp_rx", "udp_tx", "udp_drop" };
static uint64_t s_ns_acc[NS_COUNT];

static void net_sample(void)
{
#if LWIP_STATS && IP_STATS && TCP_STATS && UDP_STATS
    static STAT_COUNTER prev[NS_COUNT];
    STAT_COUNTER cur[NS_COUNT] = {
        lwip_stats.ip.recv, lwip_stats.ip.xmit, lwip_stats.ip.drop,
        lwip_stats.tcp.recv, lwip_stats.tcp.xmit, lwip_stats.tcp.drop, lwip_stats.tcp.err,
        lwip_stats.udp.recv, lwip_stats.udp.xmit, lwip_stats.udp.drop,
    };
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < NS_COUNT; i++) {
        s_ns_acc[i] += (STAT_COUNTER)(cur[i] - prev[i]);
        prev[i] = cur[i];
    }
    portEXIT_CRITICAL(&s_mux);
#endif
}

static void sampler_task(void *arg)
{
    uint32_t prev_idle[2] = { ulTaskGetIdleRunTimeCounterForCore(0), ulTaskGetIdleRunTimeCounterForCore(1) };
    int64_t prev_t = esp_timer_get_time();
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        int64_t t = esp_timer_get_time();
        uint32_t idle[2] = { ulTaskGetIdleRunTimeCounterForCore(0), ulTaskGetIdleRunTimeCounterForCore(1) };
        float dt = (float)(t - prev_t);
        float cpu[2];
        for (int c = 0; c < 2; c++) {
            float busy = 100.0f - (uint32_t)(idle[c] - prev_idle[c]) * 100.0f / dt;
            cpu[c] = busy < 0 ? 0 : (busy > 100 ? 100 : busy);
            prev_idle[c] = idle[c];
        }
        prev_t = t;
        float temp = s_temp;
        if (s_tsens) temperature_sensor_get_celsius(s_tsens, &temp);
        net_sample();
        portENTER_CRITICAL(&s_mux);
        s_cpu[0] = cpu[0];
        s_cpu[1] = cpu[1];
        s_temp = temp;
        portEXIT_CRITICAL(&s_mux);
    }
}

void metrics_init(void)
{
    temperature_sensor_config_t tc = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
    if (temperature_sensor_install(&tc, &s_tsens) == ESP_OK) {
        temperature_sensor_enable(s_tsens);
    } else {
        s_tsens = NULL;
        ESP_LOGW(TAG, "temperature sensor unavailable");
    }
    xTaskCreate(sampler_task, "metrics", 3072, NULL, 3, NULL);
}

void metrics_get(wb_sys_t *o)
{
    portENTER_CRITICAL(&s_mux);
    o->cpu[0] = s_cpu[0];
    o->cpu[1] = s_cpu[1];
    o->temp_c = s_temp;
    portEXIT_CRITICAL(&s_mux);
    o->heap_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    o->heap_min = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    o->heap_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    o->psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    o->psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    o->uptime_s = (uint32_t)(esp_timer_get_time() / 1000000);
}

float metrics_cpu_avg(void)
{
    wb_sys_t s;
    metrics_get(&s);
    return (s.cpu[0] + s.cpu[1]) / 2;
}

const char *metrics_reset_reason(void)
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON:   return "poweron";
    case ESP_RST_EXT:       return "external";
    case ESP_RST_SW:        return "software";
    case ESP_RST_PANIC:     return "panic";
    case ESP_RST_INT_WDT:   return "int_wdt";
    case ESP_RST_TASK_WDT:  return "task_wdt";
    case ESP_RST_WDT:       return "wdt";
    case ESP_RST_DEEPSLEEP: return "deepsleep";
    case ESP_RST_BROWNOUT:  return "brownout";
    case ESP_RST_USB:       return "usb";
    default:                return "other";
    }
}

static void mac_str(const uint8_t *m, char *out)
{
    sprintf(out, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
}

static void ip_str(uint32_t ip, char *out, size_t len)
{
    struct in_addr a = { .s_addr = ip };
    inet_ntoa_r(a, out, len);
}

/* ------------------------------------------------------------------------ */

cJSON *metrics_json_device(void)
{
    wb_sys_t s;
    metrics_get(&s);
    char mac[18];
    uint8_t m[6];
    esp_read_mac(m, ESP_MAC_WIFI_SOFTAP);
    mac_str(m, mac);

    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "name", "W-Beacon");
    cJSON_AddStringToObject(d, "fw", WB_FW_VERSION);
    cJSON_AddStringToObject(d, "idf", esp_get_idf_version());
    cJSON_AddStringToObject(d, "build", esp_app_get_description()->date);
    wb_config_t cfg;
    config_snapshot(&cfg);
    cJSON_AddStringToObject(d, "board", board_get(cfg.board)->name);
    cJSON_AddStringToObject(d, "mac", mac);
    cJSON_AddNumberToObject(d, "uptime_s", s.uptime_s);
    cJSON_AddStringToObject(d, "reset_reason", metrics_reset_reason());
    cJSON_AddNumberToObject(d, "heap_free", s.heap_free);
    cJSON_AddNumberToObject(d, "heap_min", s.heap_min);
    cJSON_AddNumberToObject(d, "heap_largest", s.heap_largest);
    cJSON_AddNumberToObject(d, "psram_free", s.psram_free);
    cJSON_AddNumberToObject(d, "psram_total", s.psram_total);
    cJSON *cpu = cJSON_AddArrayToObject(d, "cpu_pct");
    cJSON_AddItemToArray(cpu, cJSON_CreateNumber((int)(s.cpu[0] * 10) / 10.0));
    cJSON_AddItemToArray(cpu, cJSON_CreateNumber((int)(s.cpu[1] * 10) / 10.0));
    cJSON_AddNumberToObject(d, "temp_c", (int)(s.temp_c * 10) / 10.0);
    return d;
}

cJSON *metrics_json_ap(void)
{
    wb_ap_info_t ai;
    wifi_ap_get_info(&ai);
    wb_config_t cfg;
    config_snapshot(&cfg);
    char buf[24];
    cJSON *a = cJSON_CreateObject();
    cJSON_AddBoolToObject(a, "running", ai.running);
    cJSON_AddStringToObject(a, "ssid", cfg.ssid);
    cJSON_AddStringToObject(a, "auth", config_auth_name(config_effective_auth(&cfg)));
    cJSON_AddNumberToObject(a, "channel", ai.channel);
    cJSON_AddStringToObject(a, "second", ai.second == 1 ? "above" : (ai.second == 2 ? "below" : "none"));
    cJSON_AddNumberToObject(a, "bw_mhz", cfg.bw40 ? 40 : 20);
    cJSON_AddStringToObject(a, "proto", config_proto_name(cfg.proto));
    cJSON_AddNumberToObject(a, "tx_power_dbm", ai.tx_power_dbm);
    cJSON_AddNumberToObject(a, "tx_power_cfg_dbm", cfg.power_q / 4.0);
    cJSON_AddBoolToObject(a, "hidden", cfg.hidden);
    cJSON_AddNumberToObject(a, "max_conn", cfg.max_conn);
    cJSON_AddNumberToObject(a, "beacon_tu", cfg.beacon);
    cJSON_AddNumberToObject(a, "dtim", cfg.dtim);
    cJSON_AddStringToObject(a, "country", cfg.country);
    cJSON_AddBoolToObject(a, "dhcp_gateway", cfg.gateway);
    mac_str(ai.bssid, buf);
    cJSON_AddStringToObject(a, "bssid", buf);
    ip_str(ai.ip, buf, sizeof(buf));
    cJSON_AddStringToObject(a, "ip", buf);
    cJSON_AddNumberToObject(a, "clients", ai.clients);
    cJSON_AddNumberToObject(a, "assoc_total", ai.assoc_total);
    cJSON_AddNumberToObject(a, "disassoc_total", ai.disassoc_total);
    cJSON_AddNumberToObject(a, "restarts", ai.restarts);
    return a;
}

static cJSON *client_json(const wb_client_t *c)
{
    char buf[24];
    cJSON *o = cJSON_CreateObject();
    mac_str(c->mac, buf);
    cJSON_AddStringToObject(o, "mac", buf);
    cJSON_AddNumberToObject(o, "aid", c->aid);
    if (c->ip) { ip_str(c->ip, buf, sizeof(buf)); cJSON_AddStringToObject(o, "ip", buf); }
    else cJSON_AddNullToObject(o, "ip");
    cJSON_AddStringToObject(o, "hostname", c->hostname);
    cJSON_AddNumberToObject(o, "rssi", c->rssi);
    cJSON_AddStringToObject(o, "phy", c->phy);
    cJSON_AddNumberToObject(o, "connected_s", c->connected_s);
    return o;
}

cJSON *metrics_json_clients(void)
{
    wb_client_t list[WB_MAX_CLIENTS];
    int n = wifi_ap_get_clients(list, WB_MAX_CLIENTS);
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < n; i++) cJSON_AddItemToArray(arr, client_json(&list[i]));
    return arr;
}

cJSON *metrics_json_client_by_ip(uint32_t ip)
{
    wb_client_t c;
    if (!wifi_ap_find_by_ip(ip, &c)) return NULL;
    return client_json(&c);
}

cJSON *metrics_json_events(void)
{
    wb_event_t *ev = malloc(48 * sizeof(*ev));
    if (!ev) return NULL;                       /* caller reports the failure */
    int n = wifi_ap_get_events(ev, 48);
    cJSON *arr = cJSON_CreateArray();
    char buf[24];
    for (int i = 0; i < n; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "t_s", ev[i].t_s);
        cJSON_AddStringToObject(o, "event", wifi_event_name(ev[i].type));
        if (ev[i].type <= WB_EV_IP) {
            mac_str(ev[i].mac, buf);
            cJSON_AddStringToObject(o, "mac", buf);
            cJSON_AddNumberToObject(o, "aid", ev[i].aid);
        }
        if (ev[i].ip) { ip_str(ev[i].ip, buf, sizeof(buf)); cJSON_AddStringToObject(o, "ip", buf); }
        if (ev[i].type == WB_EV_DISCONNECT) {
            cJSON_AddNumberToObject(o, "reason", ev[i].reason);
            cJSON_AddStringToObject(o, "reason_str", wifi_reason_str(ev[i].reason));
        }
        cJSON_AddItemToArray(arr, o);
    }
    free(ev);
    return arr;
}

static cJSON *result_json(const iperf3_result_t *r)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "peer", r->peer);
    cJSON_AddStringToObject(o, "proto", r->udp ? "udp" : "tcp");
    cJSON_AddStringToObject(o, "mode", r->bidir ? "bidir" : (r->reverse ? "reverse" : "normal"));
    cJSON_AddNumberToObject(o, "streams", r->streams);
    cJSON_AddNumberToObject(o, "secs", (int)(r->secs * 100) / 100.0);
    cJSON_AddNumberToObject(o, "rx_bytes", (double)r->rx_bytes);
    cJSON_AddNumberToObject(o, "tx_bytes", (double)r->tx_bytes);
    cJSON_AddNumberToObject(o, "rx_mbps", (int)(r->rx_mbps * 100) / 100.0);
    cJSON_AddNumberToObject(o, "tx_mbps", (int)(r->tx_mbps * 100) / 100.0);
    if (r->udp && r->rx_packets) {
        cJSON *u = cJSON_AddObjectToObject(o, "udp_rx");     /* measured by the beacon */
        cJSON_AddNumberToObject(u, "jitter_ms", (int)(r->rx_jitter_ms * 1000) / 1000.0);
        cJSON_AddNumberToObject(u, "lost", (double)r->rx_lost);
        cJSON_AddNumberToObject(u, "packets", (double)r->rx_packets);
    }
    if (r->udp && r->tx_stats) {
        cJSON *u = cJSON_AddObjectToObject(o, "udp_tx");     /* reported by the client */
        cJSON_AddNumberToObject(u, "jitter_ms", (int)(r->tx_jitter_ms * 1000) / 1000.0);
        cJSON_AddNumberToObject(u, "lost", (double)r->tx_lost);
        cJSON_AddNumberToObject(u, "packets", (double)r->tx_packets);
    }
    return o;
}

cJSON *metrics_json_iperf(void)
{
    iperf3_status_t st;
    iperf3_get_status(&st);
    cJSON *o = cJSON_CreateObject();
    wb_config_t cfg;
    config_snapshot(&cfg);
    cJSON_AddBoolToObject(o, "enabled", cfg.iperf_en);
    cJSON_AddNumberToObject(o, "port", cfg.iperf_port);
    if (st.state != IPF_OFF) cJSON_AddNumberToObject(o, "listening_port", st.port);
    else cJSON_AddNullToObject(o, "listening_port");
    cJSON_AddStringToObject(o, "state", iperf3_state_name(st.state));
    if (st.state >= IPF_SETUP) {
        cJSON_AddStringToObject(o, "peer", st.peer);
        cJSON_AddStringToObject(o, "proto", st.udp ? "udp" : "tcp");
        cJSON_AddStringToObject(o, "mode", st.bidir ? "bidir" : (st.reverse ? "reverse" : "normal"));
        cJSON_AddNumberToObject(o, "streams", st.streams);
        cJSON_AddNumberToObject(o, "duration_s", st.duration_s);
        cJSON_AddNumberToObject(o, "elapsed_s", (int)(st.elapsed_s * 10) / 10.0);
        cJSON_AddNumberToObject(o, "rx_mbps", (int)(st.rx_mbps * 100) / 100.0);
        cJSON_AddNumberToObject(o, "tx_mbps", (int)(st.tx_mbps * 100) / 100.0);
        cJSON_AddNumberToObject(o, "rx_bytes", (double)st.rx_bytes);
        cJSON_AddNumberToObject(o, "tx_bytes", (double)st.tx_bytes);
    }
    cJSON_AddNumberToObject(o, "tests_done", st.tests_done);
    cJSON_AddNumberToObject(o, "tests_failed", st.tests_failed);
    if (st.last.valid) cJSON_AddItemToObject(o, "last", result_json(&st.last));
    else cJSON_AddNullToObject(o, "last");
    return o;
}

static cJSON *net_json(void)
{
    cJSON *o = cJSON_CreateObject();
    uint64_t v[NS_COUNT];
    portENTER_CRITICAL(&s_mux);
    memcpy(v, s_ns_acc, sizeof(v));
    portEXIT_CRITICAL(&s_mux);
    for (int i = 0; i < NS_COUNT; i++) cJSON_AddNumberToObject(o, s_ns_names[i], (double)v[i]);
    return o;
}

cJSON *metrics_json_status(void)
{
    cJSON *j = cJSON_CreateObject();
    cJSON_AddItemToObject(j, "device", metrics_json_device());
    cJSON_AddItemToObject(j, "ap", metrics_json_ap());
    cJSON_AddItemToObject(j, "clients", metrics_json_clients());
    cJSON_AddItemToObject(j, "iperf", metrics_json_iperf());
    cJSON_AddItemToObject(j, "net", net_json());
    return j;
}

/* ------------------------------------------------------------------------ */

typedef struct { char *buf; size_t len, cap; bool err; } sbuf_t;

static void sb_printf(sbuf_t *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sb_printf(sbuf_t *s, const char *fmt, ...)
{
    va_list ap;
    for (;;) {
        va_start(ap, fmt);
        int n = vsnprintf(s->buf + s->len, s->cap - s->len, fmt, ap);
        va_end(ap);
        if (n < 0 || s->err) { s->err = true; return; }
        if (s->len + n < s->cap) { s->len += n; return; }
        size_t nc = s->cap * 2 + n;
        char *nb = realloc(s->buf, nc);
        if (!nb) { s->err = true; return; }
        s->buf = nb;
        s->cap = nc;
    }
}

/* Prometheus label value escaping: backslash, double quote, newline */
static void prom_escape(const char *in, char *out, size_t len)
{
    size_t o = 0;
    for (; *in && o + 3 < len; in++) {
        if (*in == '\\' || *in == '"') { out[o++] = '\\'; out[o++] = *in; }
        else if (*in == '\n') { out[o++] = '\\'; out[o++] = 'n'; }
        else out[o++] = *in;
    }
    out[o] = 0;
}

char *metrics_prometheus(void)
{
    sbuf_t s = { .buf = malloc(2048), .cap = 2048 };
    if (!s.buf) return NULL;
    s.buf[0] = 0;
    wb_sys_t sys;
    metrics_get(&sys);
    wb_ap_info_t ai;
    wifi_ap_get_info(&ai);
    iperf3_status_t ip;
    iperf3_get_status(&ip);

    sb_printf(&s, "# TYPE wbeacon_uptime_seconds counter\nwbeacon_uptime_seconds %lu\n", (unsigned long)sys.uptime_s);
    sb_printf(&s, "# TYPE wbeacon_heap_free_bytes gauge\nwbeacon_heap_free_bytes %lu\n", (unsigned long)sys.heap_free);
    sb_printf(&s, "# TYPE wbeacon_heap_min_free_bytes gauge\nwbeacon_heap_min_free_bytes %lu\n", (unsigned long)sys.heap_min);
    sb_printf(&s, "# TYPE wbeacon_psram_free_bytes gauge\nwbeacon_psram_free_bytes %lu\n", (unsigned long)sys.psram_free);
    sb_printf(&s, "# TYPE wbeacon_cpu_usage_percent gauge\n");
    sb_printf(&s, "wbeacon_cpu_usage_percent{core=\"0\"} %.1f\nwbeacon_cpu_usage_percent{core=\"1\"} %.1f\n", sys.cpu[0], sys.cpu[1]);
    sb_printf(&s, "# TYPE wbeacon_temperature_celsius gauge\nwbeacon_temperature_celsius %.1f\n", sys.temp_c);
    wb_config_t cfg;
    config_snapshot(&cfg);
    char ssid_esc[3 * 32 + 1];
    prom_escape(cfg.ssid, ssid_esc, sizeof(ssid_esc));
    sb_printf(&s, "# TYPE wbeacon_ap_info gauge\nwbeacon_ap_info{ssid=\"%s\",channel=\"%d\",auth=\"%s\"} 1\n",
              ssid_esc, ai.channel, config_auth_name(config_effective_auth(&cfg)));
    sb_printf(&s, "# TYPE wbeacon_ap_tx_power_dbm gauge\nwbeacon_ap_tx_power_dbm %.2f\n", ai.tx_power_dbm);
    sb_printf(&s, "# TYPE wbeacon_ap_clients gauge\nwbeacon_ap_clients %d\n", ai.clients);
    sb_printf(&s, "# TYPE wbeacon_ap_assoc_total counter\nwbeacon_ap_assoc_total %lu\n", (unsigned long)ai.assoc_total);
    sb_printf(&s, "# TYPE wbeacon_ap_disassoc_total counter\nwbeacon_ap_disassoc_total %lu\n", (unsigned long)ai.disassoc_total);

    wb_client_t list[WB_MAX_CLIENTS];
    int n = wifi_ap_get_clients(list, WB_MAX_CLIENTS);
    sb_printf(&s, "# TYPE wbeacon_client_rssi_dbm gauge\n");
    for (int i = 0; i < n; i++) {
        char mac[18], ips[16];
        mac_str(list[i].mac, mac);
        ip_str(list[i].ip, ips, sizeof(ips));
        sb_printf(&s, "wbeacon_client_rssi_dbm{mac=\"%s\",ip=\"%s\",phy=\"%s\"} %d\n", mac, ips, list[i].phy, list[i].rssi);
    }
    sb_printf(&s, "# TYPE wbeacon_client_connected_seconds gauge\n");
    for (int i = 0; i < n; i++) {
        char mac[18];
        mac_str(list[i].mac, mac);
        sb_printf(&s, "wbeacon_client_connected_seconds{mac=\"%s\"} %lu\n", mac, (unsigned long)list[i].connected_s);
    }
    sb_printf(&s, "# TYPE wbeacon_iperf_running gauge\nwbeacon_iperf_running %d\n", ip.state == IPF_RUNNING);
    sb_printf(&s, "# TYPE wbeacon_iperf_rx_mbps gauge\nwbeacon_iperf_rx_mbps %.2f\n", ip.state == IPF_RUNNING ? ip.rx_mbps : 0);
    sb_printf(&s, "# TYPE wbeacon_iperf_tx_mbps gauge\nwbeacon_iperf_tx_mbps %.2f\n", ip.state == IPF_RUNNING ? ip.tx_mbps : 0);
    sb_printf(&s, "# TYPE wbeacon_iperf_tests_total counter\nwbeacon_iperf_tests_total %lu\n", (unsigned long)ip.tests_done);
    if (ip.last.valid) {
        sb_printf(&s, "# TYPE wbeacon_iperf_last_mbps gauge\n");
        sb_printf(&s, "wbeacon_iperf_last_mbps{dir=\"rx\"} %.2f\nwbeacon_iperf_last_mbps{dir=\"tx\"} %.2f\n",
                  ip.last.rx_mbps, ip.last.tx_mbps);
    }
    if (s.err) { free(s.buf); return NULL; }
    return s.buf;
}
