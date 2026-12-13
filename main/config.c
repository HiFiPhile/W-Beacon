#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <ctype.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "config.h"
#include "board.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_mac.h"
#include "esp_log.h"
#include "lwip/inet.h"
#include "sdkconfig.h"

#define TAG "config"
#define CFG_MAGIC   0x57424331u   /* "WBC1" */
#define CFG_VERSION 2
#define NVS_NS      "wbeacon"
#define NVS_KEY     "cfg"

wb_config_t g_cfg;
wb_config_t g_staged;
uint8_t g_boot_board;            /* board whose pins were initialised at boot */

/* layout history: v1 ended after led_en (136 bytes); v2 appended gateway */
#define CFG_V1_SIZE 136
_Static_assert(offsetof(wb_config_t, gateway) == CFG_V1_SIZE, "v1 layout must be a prefix of v2");
static portMUX_TYPE s_cfg_mux = portMUX_INITIALIZER_UNLOCKED;

void config_snapshot(wb_config_t *out)
{
    portENTER_CRITICAL(&s_cfg_mux);
    memcpy(out, &g_cfg, sizeof(*out));
    portEXIT_CRITICAL(&s_cfg_mux);
}

void config_commit(const wb_config_t *c)
{
    portENTER_CRITICAL(&s_cfg_mux);
    memcpy(&g_cfg, c, sizeof(g_cfg));
    portEXIT_CRITICAL(&s_cfg_mux);
}

/* ESP-IDF 6.1 esp_wifi_set_country_code() list */
static const char *const s_countries[] = {
    "01", "AT", "AU", "BE", "BG", "BR", "CA", "CH", "CN", "CY", "CZ", "DE", "DK", "EE", "ES", "FI",
    "FR", "GB", "GR", "HK", "HR", "HU", "IE", "IN", "IS", "IT", "JP", "KR", "LI", "LT", "LU", "LV",
    "MT", "MX", "NL", "NO", "NZ", "PL", "PT", "RO", "SE", "SI", "SK", "TW", "US", NULL
};

static bool country_known(const char *cc)
{
    for (int i = 0; s_countries[i]; i++) if (!strcmp(cc, s_countries[i])) return true;
    return false;
}

/* TCP/UDP ports used by other services on the beacon */
static bool port_reserved(unsigned p)
{
    return p == 80 || p == 67 || p == 68 || p == 53 || p == 32768;
}

static bool ip_usable(uint32_t lwip_addr)
{
    uint32_t h = ntohl(lwip_addr);
    uint8_t a = h >> 24, b = (h >> 16) & 0xFF, last = h & 0xFF;
    if (last == 0 || last == 255) return false;
    if (a == 0 || a == 127 || a >= 224) return false;     /* this-net, loopback, multicast/reserved */
    if (a == 169 && b == 254) return false;               /* link-local */
    return true;
}

static const char *const s_auth_names[WB_AUTH_COUNT] = {
    "auto", "open", "wpa2", "wpa3", "wpa2wpa3", "wpawpa2"
};
static const char *const s_auth_disp[WB_AUTH_COUNT] = {
    "AUTO", "OPEN", "WPA2", "WPA3", "WPA2/3", "WPA/2"
};
static const char *const s_proto_names[WB_PROTO_COUNT] = { "b", "bg", "bgn" };
static const char *const s_bw_names[] = { "20", "40", NULL };
static const char *const s_board_names[] = { "tdongle", "pocket", NULL };

/* ------------------------------------------------------------------------ */
/* Parameter table                                                          */
/* ------------------------------------------------------------------------ */

typedef enum { P_STR, P_U8, P_U16, P_ENUM, P_BOOL, P_IP, P_POWER } ptype_t;

typedef struct {
    const char *key;
    const char *alias;
    ptype_t type;
    size_t off;
    size_t size;
    int min, max;
    const char *const *names;   /* for P_ENUM, NULL terminated or count = max+1 */
    const char *help;
} param_t;

#define OFF(f)  offsetof(wb_config_t, f)
#define SZ(f)   sizeof(((wb_config_t *)0)->f)

static const param_t s_params[] = {
    { "ssid",       NULL,       P_STR,   OFF(ssid),       SZ(ssid),       1, 32, NULL,
      "Network name (1-32 chars, quote if it has spaces)" },
    { "psk",        "password", P_STR,   OFF(psk),        SZ(psk),        0, 64, NULL,
      "Passphrase 8-63 chars or 64 hex (ASCII); none = open" },
    { "auth",       NULL,       P_ENUM,  OFF(auth),       SZ(auth),       0, WB_AUTH_COUNT - 1, s_auth_names,
      "auto|open|wpa2|wpa3|wpa2wpa3|wpawpa2 (auto: open if no psk else wpa2)" },
    { "channel",    "ch",       P_U8,    OFF(channel),    SZ(channel),    1, 14, NULL,
      "Primary channel 1-14 (must be allowed by country)" },
    { "power",      "txpower",  P_POWER, OFF(power_q),    SZ(power_q),    8, 80, NULL,
      "Requested max TX power, dBm 2.0-20.0 (driver maps to its levels; see status)" },
    { "bw",         NULL,       P_ENUM,  OFF(bw40),       SZ(bw40),       0, 1, s_bw_names,
      "Bandwidth MHz: 20|40 (40 needs proto bgn)" },
    { "proto",      NULL,       P_ENUM,  OFF(proto),      SZ(proto),      0, WB_PROTO_COUNT - 1, s_proto_names,
      "PHY modes: b|bg|bgn" },
    { "hidden",     NULL,       P_BOOL,  OFF(hidden),     SZ(hidden),     0, 1, NULL,
      "Hide SSID in beacons: 0|1" },
    { "maxconn",    NULL,       P_U8,    OFF(max_conn),   SZ(max_conn),   1, 15, NULL,
      "Max associated stations 1-15" },
    { "beacon",     NULL,       P_U16,   OFF(beacon),     SZ(beacon),     100, 60000, NULL,
      "Beacon interval in TU, multiple of 100 (100-60000)" },
    { "dtim",       NULL,       P_U8,    OFF(dtim),       SZ(dtim),       1, 10, NULL,
      "DTIM period 1-10" },
    { "country",    NULL,       P_STR,   OFF(country),    SZ(country),    2, 2, NULL,
      "Country code, e.g. CN US JP DE 01" },
    { "ip",         NULL,       P_IP,    OFF(ip),         SZ(ip),         0, 0, NULL,
      "AP IPv4 address (/24, DHCP server on same subnet)" },
    { "iperf",      NULL,       P_BOOL,  OFF(iperf_en),   SZ(iperf_en),   0, 1, NULL,
      "iperf3 server enable 0|1" },
    { "iperf_port", NULL,       P_U16,   OFF(iperf_port), SZ(iperf_port), 1, 65535, NULL,
      "iperf3 server TCP/UDP port (not 53/67/68/80/32768)" },
    { "board",      NULL,       P_ENUM,  OFF(board),      SZ(board),      0, BOARD_COUNT - 1, s_board_names,
      "Hardware: tdongle|pocket (reboots on apply)" },
    { "lcd_flip",   NULL,       P_BOOL,  OFF(lcd_flip),   SZ(lcd_flip),   0, 1, NULL,
      "Rotate screen 180 degrees 0|1" },
    { "lcd_invert", NULL,       P_BOOL,  OFF(lcd_invert), SZ(lcd_invert), 0, 1, NULL,
      "Panel colour inversion 0|1 (IPS panels need 1)" },
    { "lcd_bgr",    NULL,       P_BOOL,  OFF(lcd_bgr),    SZ(lcd_bgr),    0, 1, NULL,
      "Panel BGR order 0|1 (swap if red/blue are exchanged)" },
    { "lcd_colofs", NULL,       P_U8,    OFF(lcd_colofs), SZ(lcd_colofs), 0, 52, NULL,
      "Panel column offset (portrait) 0-52, usually 26 or 24" },
    { "lcd_rowofs", NULL,       P_U8,    OFF(lcd_rowofs), SZ(lcd_rowofs), 0, 2, NULL,
      "Panel row offset (portrait) 0-2, usually 1 or 0" },
    { "lcd_bright", NULL,       P_U8,    OFF(lcd_bright), SZ(lcd_bright), 0, 100, NULL,
      "Backlight 0-100 % (T-Dongle only)" },
    { "led",        NULL,       P_BOOL,  OFF(led_en),     SZ(led_en),     0, 1, NULL,
      "Status RGB LED 0|1 (T-Dongle only)" },
    { "gateway",    NULL,       P_BOOL,  OFF(gateway),    SZ(gateway),    0, 1, NULL,
      "Offer the AP as default gateway in DHCP 0|1 (DNS is never offered)" },
};
#define NPARAMS (sizeof(s_params) / sizeof(s_params[0]))

static const param_t *find_param(const char *key)
{
    for (size_t i = 0; i < NPARAMS; i++) {
        if (strcasecmp(key, s_params[i].key) == 0) return &s_params[i];
        if (s_params[i].alias && strcasecmp(key, s_params[i].alias) == 0) return &s_params[i];
    }
    return NULL;
}

static bool parse_bool(const char *v, int *out)
{
    if (!strcasecmp(v, "1") || !strcasecmp(v, "on") || !strcasecmp(v, "yes") ||
        !strcasecmp(v, "true") || !strcasecmp(v, "y")) { *out = 1; return true; }
    if (!strcasecmp(v, "0") || !strcasecmp(v, "off") || !strcasecmp(v, "no") ||
        !strcasecmp(v, "false") || !strcasecmp(v, "n")) { *out = 0; return true; }
    return false;
}

static bool parse_long(const char *v, long *out)
{
    char *end;
    if (!*v) return false;
    long r = strtol(v, &end, 0);
    if (*end) return false;
    *out = r;
    return true;
}

/* "010.0.0.1" is octal in some parsers: refuse octets with leading zeros */
static bool has_leading_zero(const char *v)
{
    for (const char *p = v; *p; p++) {
        bool start = (p == v) || p[-1] == '.';
        if (start && p[0] == '0' && p[1] >= '0' && p[1] <= '9') return true;
    }
    return false;
}

int config_set(wb_config_t *c, const char *key, const char *val, char *err, size_t errlen)
{
    const param_t *p = find_param(key);
    if (!p) { snprintf(err, errlen, "unknown parameter '%s'", key); return -1; }
    uint8_t *field = (uint8_t *)c + p->off;
    long n;
    int b;

    switch (p->type) {
    case P_STR: {
        const char *v = val;
        if (p->off == OFF(psk)) {
            if (!*v) {
                snprintf(err, errlen, "empty psk: use 'none' for an open network (non-ASCII characters are not supported)");
                return -1;
            }
            if (!strcasecmp(v, "none")) v = "";     /* the only way to clear it */
        }
        size_t len = strlen(v);
        if ((int)len < p->min || (int)len > p->max) {
            snprintf(err, errlen, "%s length must be %d..%d", p->key, p->min, p->max);
            return -1;
        }
        if (p->off == OFF(country)) {
            char cc[3] = { (char)toupper((unsigned char)v[0]), (char)toupper((unsigned char)v[1]), 0 };
            memset(field, 0, p->size);
            memcpy(field, cc, 3);
            return 0;
        }
        memset(field, 0, p->size);
        memcpy(field, v, len);
        return 0;
    }
    case P_U8:
    case P_U16:
        if (!parse_long(val, &n) || n < p->min || n > p->max) {
            snprintf(err, errlen, "%s must be an integer %d..%d", p->key, p->min, p->max);
            return -1;
        }
        if (p->type == P_U8) *(uint8_t *)field = (uint8_t)n;
        else *(uint16_t *)field = (uint16_t)n;
        return 0;
    case P_BOOL:
        if (!parse_bool(val, &b)) { snprintf(err, errlen, "%s must be 0 or 1", p->key); return -1; }
        *(uint8_t *)field = (uint8_t)b;
        return 0;
    case P_ENUM:
        for (int i = 0; i <= p->max; i++) {
            if (p->names[i] && strcasecmp(val, p->names[i]) == 0) { *(uint8_t *)field = (uint8_t)i; return 0; }
        }
        {
            int o = snprintf(err, errlen, "%s must be one of:", p->key);
            for (int i = 0; i <= p->max && o < (int)errlen; i++) o += snprintf(err + o, errlen - o, " %s", p->names[i]);
        }
        return -1;
    case P_IP: {
        unsigned o[4];
        char tail;
        if (sscanf(val, "%3u.%3u.%3u.%3u%c", &o[0], &o[1], &o[2], &o[3], &tail) != 4 ||
            o[0] > 255 || o[1] > 255 || o[2] > 255 || o[3] > 255 || strspn(val, "0123456789.") != strlen(val) ||
            has_leading_zero(val)) {
            snprintf(err, errlen, "invalid IPv4 address (use a.b.c.d)");
            return -1;
        }
        struct in_addr a = { .s_addr = htonl((o[0] << 24) | (o[1] << 16) | (o[2] << 8) | o[3]) };
        if (!ip_usable(a.s_addr)) {
            snprintf(err, errlen, "unusable address for a /24 AP");
            return -1;
        }
        *(uint32_t *)field = a.s_addr;
        return 0;
    }
    case P_POWER: {
        char *end;
        double d = strtod(val, &end);
        if (end == val || *end || !isfinite(d) || d < p->min / 4.0 || d > p->max / 4.0) {
            snprintf(err, errlen, "power must be %.1f..%.1f dBm", p->min / 4.0, p->max / 4.0);
            return -1;
        }
        *(uint8_t *)field = (uint8_t)(d * 4.0 + 0.5);
        return 0;
    }
    }
    snprintf(err, errlen, "internal error");
    return -1;
}

bool config_get(const wb_config_t *c, const char *key, char *out, size_t len)
{
    const param_t *p = find_param(key);
    if (!p) return false;
    const uint8_t *field = (const uint8_t *)c + p->off;
    switch (p->type) {
    case P_STR:   snprintf(out, len, "%s", (const char *)field); break;
    case P_U8:    snprintf(out, len, "%u", *(const uint8_t *)field); break;
    case P_U16:   snprintf(out, len, "%u", *(const uint16_t *)field); break;
    case P_BOOL:  snprintf(out, len, "%u", *(const uint8_t *)field); break;
    case P_ENUM: {
        uint8_t v = *(const uint8_t *)field;
        snprintf(out, len, "%s", v <= p->max ? p->names[v] : "?");
        break;
    }
    case P_IP: {
        struct in_addr a = { .s_addr = *(const uint32_t *)field };
        snprintf(out, len, "%s", inet_ntoa(a));
        break;
    }
    case P_POWER: snprintf(out, len, "%.2f", *(const uint8_t *)field / 4.0); break;
    }
    return true;
}

void config_foreach(config_iter_cb cb, void *ctx)
{
    for (size_t i = 0; i < NPARAMS; i++) cb(s_params[i].key, s_params[i].help, ctx);
}

/* ------------------------------------------------------------------------ */

wb_auth_t config_effective_auth(const wb_config_t *c)
{
    if (c->auth == WB_AUTH_AUTO) return c->psk[0] ? WB_AUTH_WPA2 : WB_AUTH_OPEN;
    return (wb_auth_t)c->auth;
}

const char *config_auth_name(wb_auth_t a)
{
    return a < WB_AUTH_COUNT ? s_auth_disp[a] : "?";
}

const char *config_proto_name(wb_proto_t p)
{
    return p < WB_PROTO_COUNT ? s_proto_names[p] : "?";
}

bool config_validate(const wb_config_t *c, char *err, size_t errlen)
{
    size_t sl = strnlen(c->ssid, sizeof(c->ssid)), pl = strnlen(c->psk, sizeof(c->psk));
    if (sl < 1 || sl > 32) { snprintf(err, errlen, "ssid must be 1-32 chars"); return false; }
    if (pl > 64) { snprintf(err, errlen, "psk too long"); return false; }
    if (c->auth >= WB_AUTH_COUNT) { snprintf(err, errlen, "invalid auth"); return false; }
    wb_auth_t a = config_effective_auth(c);
    if (a != WB_AUTH_OPEN) {
        bool sae = (a == WB_AUTH_WPA3 || a == WB_AUTH_WPA2WPA3);
        if (pl == 64) {
            for (size_t i = 0; i < 64; i++) {
                if (!isxdigit((unsigned char)c->psk[i])) {
                    snprintf(err, errlen, "64-char psk must be hex"); return false;
                }
            }
            if (sae) { snprintf(err, errlen, "%s needs a passphrase, not a hex PSK", config_auth_name(a)); return false; }
        } else if (pl < 8 || pl > 63) {
            snprintf(err, errlen, "%s needs a psk of 8-63 chars (or set auth open)", config_auth_name(a));
            return false;
        }
    }
    if (c->proto >= WB_PROTO_COUNT) { snprintf(err, errlen, "invalid proto"); return false; }
    if (c->bw40 > 1) { snprintf(err, errlen, "invalid bw"); return false; }
    if (c->bw40 && c->proto != WB_PROTO_BGN) { snprintf(err, errlen, "bw 40 requires proto bgn"); return false; }
    if (strnlen(c->country, sizeof(c->country)) != 2 || !country_known(c->country)) {
        snprintf(err, errlen, "unsupported country code '%.3s'", c->country); return false;
    }
    int maxch = !strcmp(c->country, "JP") ? 14 : (!strcmp(c->country, "US") || !strcmp(c->country, "CA") ||
                                                   !strcmp(c->country, "MX") || !strcmp(c->country, "TW") ||
                                                   !strcmp(c->country, "01")) ? 11 : 13;
    if (c->channel < 1 || c->channel > maxch) {
        snprintf(err, errlen, "channel must be 1-%d for country %s", maxch, c->country); return false;
    }
    if (c->channel == 14 && c->proto != WB_PROTO_B) {
        snprintf(err, errlen, "channel 14 is 802.11b only (set proto b)"); return false;
    }
    if (c->power_q < 8 || c->power_q > 80) { snprintf(err, errlen, "power must be 2-20 dBm"); return false; }
    if (c->hidden > 1) { snprintf(err, errlen, "invalid hidden"); return false; }
    if (c->max_conn < 1 || c->max_conn > 15) { snprintf(err, errlen, "maxconn must be 1-15"); return false; }
    if (c->dtim < 1 || c->dtim > 10) { snprintf(err, errlen, "dtim must be 1-10"); return false; }
    if (c->beacon < 100 || c->beacon > 60000 || c->beacon % 100) {
        snprintf(err, errlen, "beacon must be a multiple of 100 TU (100-60000)"); return false;
    }
    if (!ip_usable(c->ip)) { snprintf(err, errlen, "unusable AP IP address"); return false; }
    if (c->iperf_en > 1 || c->iperf_port == 0 || port_reserved(c->iperf_port)) {
        snprintf(err, errlen, "iperf_port %u is reserved or invalid", c->iperf_port); return false;
    }
    if (c->board >= BOARD_COUNT) { snprintf(err, errlen, "invalid board"); return false; }
    if (c->lcd_flip > 1 || c->lcd_invert > 1 || c->lcd_bgr > 1 || c->lcd_colofs > 52 || c->lcd_rowofs > 2 ||
        c->lcd_bright > 100 || c->led_en > 1 || c->gateway > 1) {
        snprintf(err, errlen, "invalid display/LED/gateway setting"); return false;
    }
    return true;
}

uint32_t config_diff(const wb_config_t *a, const wb_config_t *b)
{
    uint32_t f = 0;
#define NE(x) (memcmp(&a->x, &b->x, sizeof(a->x)) != 0)
    if (NE(ssid) || NE(psk) || NE(auth) || NE(channel) || NE(power_q) || NE(bw40) ||
        NE(proto) || NE(hidden) || NE(max_conn) || NE(dtim) || NE(beacon) || NE(country)) f |= CFG_F_WIFI;
    if (NE(ip)) f |= CFG_F_IP | CFG_F_WIFI;
    if (NE(gateway)) f |= CFG_F_DHCP | CFG_F_WIFI;
    if (NE(iperf_en) || NE(iperf_port)) f |= CFG_F_IPERF;
    if (NE(board)) f |= CFG_F_REBOOT;
    if (NE(lcd_flip) || NE(lcd_invert) || NE(lcd_bgr) || NE(lcd_colofs) || NE(lcd_rowofs) || NE(lcd_bright))
        f |= CFG_F_LCD;
    if (NE(led_en)) f |= CFG_F_LED;
#undef NE
    return f;
}

void config_defaults(wb_config_t *c)
{
    memset(c, 0, sizeof(*c));
    c->magic = CFG_MAGIC;
    c->version = CFG_VERSION;
    c->size = sizeof(*c);

    if (strlen(CONFIG_WB_DEFAULT_SSID) > 0) {
        strlcpy(c->ssid, CONFIG_WB_DEFAULT_SSID, sizeof(c->ssid));
    } else {
        uint8_t mac[6] = { 0 };
        esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
        snprintf(c->ssid, sizeof(c->ssid), "W-Beacon-%02X%02X", mac[4], mac[5]);
    }
    strlcpy(c->psk, CONFIG_WB_DEFAULT_PSK, sizeof(c->psk));
    c->auth = WB_AUTH_AUTO;
    c->channel = CONFIG_WB_DEFAULT_CHANNEL;
    c->power_q = 80;            /* 20 dBm */
    c->bw40 = 0;
    c->proto = WB_PROTO_BGN;
    c->hidden = 0;
    c->max_conn = 10;
    c->dtim = 1;
    c->beacon = 100;
    strlcpy(c->country, CONFIG_WB_DEFAULT_COUNTRY, sizeof(c->country));
    c->ip = inet_addr("192.168.4.1");
    c->iperf_en = 1;
    c->iperf_port = 5201;
#if CONFIG_WB_BOARD_POCKET
    c->board = BOARD_POCKET;
#else
    c->board = BOARD_TDONGLE;
#endif
    c->lcd_flip = 0;
    c->lcd_invert = 1;
    c->lcd_bgr = 1;
    c->lcd_colofs = 26;
    c->lcd_rowofs = 1;
    c->lcd_bright = 100;
    c->led_en = 1;
    c->gateway = 0;

    /* never let a bad build-time default brick the device, and never silently open it */
    char e[80];
    if (!config_validate(c, e, sizeof(e))) {
        ESP_LOGE(TAG, "build defaults invalid (%s); repairing", e);
        wb_config_t t = *c;
        strlcpy(t.country, "01", sizeof(t.country));
        t.channel = 6;
        if (config_validate(&t, e, sizeof(e))) { *c = t; return; }    /* only country/channel were bad */
        t = *c;
        if (strlen(t.psk) > 0 || t.auth != WB_AUTH_OPEN) {            /* keep a protected network */
            strlcpy(t.psk, "wbeacon123", sizeof(t.psk));
            t.auth = WB_AUTH_AUTO;
        }
        strlcpy(t.country, "01", sizeof(t.country));
        t.channel = 6;
        *c = t;
    }
}

void config_init(void)
{
    bool migrated = false;
    wb_config_t c;
    config_defaults(&c);
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        wb_config_t tmp;
        size_t len = 0;
        esp_err_t err = nvs_get_blob(h, NVS_KEY, NULL, &len);
        if (err == ESP_OK && (len == CFG_V1_SIZE || len == sizeof(tmp))) {
            /* v1 is an exact prefix of v2: fields added later keep their defaults */
            tmp = c;
            err = nvs_get_blob(h, NVS_KEY, &tmp, &len);
            bool known = (tmp.version == 1 && len == CFG_V1_SIZE) || (tmp.version == CFG_VERSION && len == sizeof(tmp));
            if (err == ESP_OK && tmp.magic == CFG_MAGIC && known && tmp.size == len) {
                bool old_layout = tmp.version != CFG_VERSION;
                tmp.version = CFG_VERSION;
                tmp.size = sizeof(tmp);
                tmp.ssid[32] = 0;
                tmp.psk[64] = 0;
                tmp.country[3] = 0;
                char e[80];
                if (config_validate(&tmp, e, sizeof(e))) {
                    c = tmp;
                    migrated = old_layout;      /* persist only an accepted migration */
                    ESP_LOGI(TAG, "loaded configuration from NVS");
                } else {
                    /* keep at least the hardware selection */
                    if (tmp.board < BOARD_COUNT) c.board = tmp.board;
                    ESP_LOGW(TAG, "stored config invalid (%s), using defaults", e);
                }
            } else {
                ESP_LOGW(TAG, "stored config has wrong format, using defaults");
            }
        } else if (err == ESP_OK) {
            ESP_LOGW(TAG, "stored config has wrong size, using defaults");
        }
        nvs_close(h);
    }
    config_commit(&c);
    g_staged = c;
    g_boot_board = c.board;
    if (migrated) {
        esp_err_t e = config_save(&c);
        ESP_LOGI(TAG, "configuration migrated to v%d%s", CFG_VERSION, e == ESP_OK ? "" : " (save failed)");
    }
}

esp_err_t config_save(const wb_config_t *c)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(h, NVS_KEY, c, sizeof(*c));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t config_erase(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_erase_all(h);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}
