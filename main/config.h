#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#define WB_FW_VERSION "1.0.0"

typedef enum {
    WB_AUTH_AUTO = 0,   /* open if psk empty, otherwise WPA2 */
    WB_AUTH_OPEN,
    WB_AUTH_WPA2,
    WB_AUTH_WPA3,
    WB_AUTH_WPA2WPA3,
    WB_AUTH_WPAWPA2,
    WB_AUTH_COUNT
} wb_auth_t;

typedef enum { WB_PROTO_B = 0, WB_PROTO_BG, WB_PROTO_BGN, WB_PROTO_COUNT } wb_proto_t;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    /* Wi-Fi */
    char     ssid[33];
    char     psk[65];
    uint8_t  auth;          /* wb_auth_t */
    uint8_t  channel;       /* 1..14 */
    uint8_t  power_q;       /* max TX power, 0.25 dBm units (8..80) */
    uint8_t  bw40;          /* 0 = HT20, 1 = HT40 */
    uint8_t  proto;         /* wb_proto_t */
    uint8_t  hidden;
    uint8_t  max_conn;      /* 1..15 */
    uint8_t  dtim;          /* 1..10 */
    uint16_t beacon;        /* beacon interval, TU (100..60000) */
    char     country[4];
    uint32_t ip;            /* AP address, lwIP byte order (as esp_ip4_addr_t.addr) */
    /* services */
    uint8_t  iperf_en;
    uint16_t iperf_port;
    /* hardware / display */
    uint8_t  board;         /* board_id_t */
    uint8_t  lcd_flip;      /* rotate display 180 deg */
    uint8_t  lcd_invert;
    uint8_t  lcd_bgr;
    uint8_t  lcd_colofs;    /* panel offsets in native portrait orientation */
    uint8_t  lcd_rowofs;
    uint8_t  lcd_bright;    /* 0..100 (boards with PWM backlight) */
    uint8_t  led_en;        /* status RGB LED */
    uint8_t  gateway;       /* advertise the AP as default gateway via DHCP (never DNS) */
} wb_config_t;

/* Apply flags: which subsystems must be refreshed after a change */
#define CFG_F_WIFI   0x01
#define CFG_F_LCD    0x02
#define CFG_F_IPERF  0x04
#define CFG_F_REBOOT 0x08
#define CFG_F_IP     0x10
#define CFG_F_LED    0x20
#define CFG_F_DHCP   0x40

/* g_cfg is the running configuration. Other tasks must read it through
 * config_snapshot(); only the console task writes it, via config_commit(). */
extern wb_config_t g_cfg;
extern wb_config_t g_staged;   /* edits made with 'set', not yet applied (console task only) */
extern uint8_t g_boot_board;   /* board the hardware was initialised for */

void config_snapshot(wb_config_t *out);
void config_commit(const wb_config_t *c);

void config_init(void);
void config_defaults(wb_config_t *c);
esp_err_t config_save(const wb_config_t *c);
esp_err_t config_erase(void);

/* Set one parameter in *c. Returns 0 on success, -1 on error (message in err). */
int config_set(wb_config_t *c, const char *key, const char *val, char *err, size_t errlen);
/* Get the textual value of a parameter. Returns false if key is unknown. */
bool config_get(const wb_config_t *c, const char *key, char *out, size_t len);
/* Iterate all parameters */
typedef void (*config_iter_cb)(const char *key, const char *help, void *ctx);
void config_foreach(config_iter_cb cb, void *ctx);

bool config_validate(const wb_config_t *c, char *err, size_t errlen);
uint32_t config_diff(const wb_config_t *a, const wb_config_t *b);

wb_auth_t   config_effective_auth(const wb_config_t *c);
const char *config_auth_name(wb_auth_t a);
const char *config_proto_name(wb_proto_t p);
