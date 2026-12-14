/* USB (Serial/JTAG) configuration console */
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "console_cmds.h"
#include "config.h"
#include "board.h"
#include "wifi_ap.h"
#include "iperf3.h"
#include "metrics.h"
#include "ui.h"
#include "esp_console.h"
#include "sdkconfig.h"
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#endif
#include "esp_system.h"
#include "esp_mac.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"

#define TAG "console"
#define CONSOLE_MAX_ARGS 32       /* esp_console default max_cmdline_args (argv entries incl. NULL) */
#define CONSOLE_LINE_MAX 1024     /* line buffer; linenoise silently drops what does not fit */
#define CONSOLE_LINE_SAFE (CONSOLE_LINE_MAX - 80)  /* margin for quotes removed by argv splitting */

static void print_json(cJSON *j)
{
    if (!j) { printf("error: out of memory\n"); return; }
    char *s = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    if (s) {
        fputs(s, stdout);
        fputc('\n', stdout);
        cJSON_free(s);
    }
}

static void fmt_uptime(uint32_t s, char *out, size_t n)
{
    snprintf(out, n, "%lud %02lu:%02lu:%02lu", (unsigned long)(s / 86400), (unsigned long)(s / 3600 % 24),
             (unsigned long)(s / 60 % 60), (unsigned long)(s % 60));
}

static bool parse_mac(const char *s, uint8_t mac[6])
{
    unsigned v[6];
    if (sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6 &&
        sscanf(s, "%x-%x-%x-%x-%x-%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) return false;
    for (int i = 0; i < 6; i++) { if (v[i] > 255) return false; mac[i] = v[i]; }
    return true;
}

/* ------------------------------------------------------------------------ */

typedef struct { bool json; cJSON *obj; } show_ctx_t;

static void show_cb(const char *key, const char *help, void *arg)
{
    show_ctx_t *ctx = arg;
    char cur[72], stg[72];
    config_get(&g_cfg, key, cur, sizeof(cur));
    config_get(&g_staged, key, stg, sizeof(stg));
    if (ctx->json) {
        cJSON_AddStringToObject(ctx->obj, key, stg);
        return;
    }
    bool pending = strcmp(cur, stg) != 0;
    if (pending) printf("  %-11s = %-20s * pending: %s\n", key, cur, stg);
    else printf("  %-11s = %-20s   %s\n", key, cur, help);
}

static int cmd_show(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "-j") != 0) {
        char v[72];
        for (int i = 1; i < argc; i++) {
            if (!config_get(&g_staged, argv[i], v, sizeof(v))) { printf("error: unknown parameter '%s'\n", argv[i]); return 1; }
            printf("%s=%s\n", argv[i], v);
        }
        return 0;
    }
    show_ctx_t ctx = { .json = argc >= 2 };
    if (ctx.json) {
        ctx.obj = cJSON_CreateObject();
        config_foreach(show_cb, &ctx);
        print_json(ctx.obj);
        return 0;
    }
    printf("Configuration ('*' = changed with set, not yet applied):\n");
    config_foreach(show_cb, &ctx);
    if (config_diff(&g_cfg, &g_staged)) printf("Run 'apply' to activate and save, 'discard' to drop changes.\n");
    return 0;
}

static int cmd_set(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: set <key> <value> | set key=value [key=value ...]\n");
        return 1;
    }
    /* esp_console silently drops arguments beyond its limit, and linenoise characters beyond its
     * buffer: refuse a line that may have been cut, instead of staging a shorter valid prefix */
    if (argc >= CONSOLE_MAX_ARGS - 1) {
        printf("error: too many settings in one line (max %d); split into several 'set' commands\n",
               CONSOLE_MAX_ARGS - 3);
        return 1;
    }
    size_t len = 0;
    for (int i = 0; i < argc; i++) len += strlen(argv[i]) + 1;
    if (len >= CONSOLE_LINE_SAFE) {
        printf("error: line too long (max about %d characters); split into several 'set' commands\n",
               CONSOLE_LINE_SAFE);
        return 1;
    }
    char err[96];
    wb_config_t tmp = g_staged;
    if (argc == 3 && !strchr(argv[1], '=')) {
        if (config_set(&tmp, argv[1], argv[2], err, sizeof(err)) < 0) { printf("error: %s\n", err); return 1; }
    } else {
        for (int i = 1; i < argc; i++) {
            char *eq = strchr(argv[i], '=');
            if (!eq) { printf("error: expected key=value, got '%s'\n", argv[i]); return 1; }
            *eq = 0;
            if (config_set(&tmp, argv[i], eq + 1, err, sizeof(err)) < 0) { printf("error: %s\n", err); return 1; }
        }
    }
    g_staged = tmp;
    printf("ok (pending, run 'apply')\n");
    return 0;
}

/* wait until the iperf3 listener reflects (en, port); false on timeout */
static bool iperf_wait(bool en, uint16_t port, int ms)
{
    iperf3_status_t st;
    for (int t = 0; t < ms; t += 50) {
        iperf3_get_status(&st);
        if (en ? (st.state != IPF_OFF && st.port == port) : st.state == IPF_OFF) return true;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return false;
}

int console_apply(void)
{
    char err[96];
    if (!config_validate(&g_staged, err, sizeof(err))) {
        printf("error: %s\n", err);
        return 1;
    }
    uint32_t f = config_diff(&g_cfg, &g_staged);
    wb_ap_info_t ai;
    wifi_ap_get_info(&ai);
    if (!ai.running) f |= CFG_F_WIFI;          /* 'apply' also recovers a stopped AP */
    iperf3_status_t ist;
    iperf3_get_status(&ist);
    if (g_staged.iperf_en && (ist.state == IPF_OFF || ist.port != g_staged.iperf_port))
        f |= CFG_F_IPERF;                      /* ... and re-checks a listener that is not up */
    bool reboot = g_staged.board != g_boot_board;
    wb_config_t old = g_cfg;

    if (f & CFG_F_WIFI) {
        const char *step = "?";
        esp_err_t e = wifi_ap_apply(&g_staged, &step);
        if (e != ESP_OK) {
            printf("error: %s failed (%s); restoring previous AP settings\n", step, esp_err_to_name(e));
            const char *step2 = "?";
            esp_err_t e2 = wifi_ap_apply(&old, &step2);
            if (e2 != ESP_OK)
                printf("error: restore also failed at %s (%s): AP is DOWN, fix settings and apply again\n",
                       step2, esp_err_to_name(e2));
            return 1;
        }
    }
    if (f & CFG_F_IPERF) {
        /* confirm the listener before anything is saved (a running test step can take ~5 s) */
        iperf3_configure(g_staged.iperf_en, g_staged.iperf_port);
        if (!iperf_wait(g_staged.iperf_en, g_staged.iperf_port, 8000)) {
            iperf3_configure(old.iperf_en, old.iperf_port);
            bool back = iperf_wait(old.iperf_en, old.iperf_port, 8000);
            printf("error: iperf3 could not %s port %u; %s\n",
                   g_staged.iperf_en ? "listen on" : "stop on", g_staged.iperf_port,
                   back ? "previous setting restored" : "previous listener did NOT come back (see status)");
            if (f & CFG_F_WIFI) {
                const char *step2 = "?";
                if (wifi_ap_apply(&old, &step2) != ESP_OK) printf("error: AP restore failed at %s\n", step2);
            }
            return 1;
        }
    }
    esp_err_t se = config_save(&g_staged);
    if (se != ESP_OK) {
        /* runtime changes stay active, but the running config is not marked as saved */
        config_commit(&g_staged);
        if (f & (CFG_F_LCD | CFG_F_LED)) ui_request_reconfigure();
        printf("error: applied but NOT saved, NVS failed (%s)\n", esp_err_to_name(se));
        return 1;                              /* never reboot into a stale board setting */
    }
    config_commit(&g_staged);
    if (f & (CFG_F_LCD | CFG_F_LED)) ui_request_reconfigure();
    if (reboot) {
        printf("ok, board is %s: rebooting\n", board_get(g_staged.board)->name);
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(300));
        esp_restart();
    }
    if (f & CFG_F_WIFI) {
        wifi_ap_get_info(&ai);
        printf("ok, AP restarted: '%s' ch %d, tx power %.2f dBm (driver max)\n", g_cfg.ssid, ai.channel,
               ai.tx_power_dbm);
    } else if (f) {
        printf("ok, applied and saved\n");
    } else {
        printf("ok (no changes)\n");
    }
    return 0;
}

static int cmd_apply(int argc, char **argv) { return console_apply(); }

static int cmd_discard(int argc, char **argv)
{
    g_staged = g_cfg;
    printf("ok, pending changes dropped\n");
    return 0;
}

static int cmd_defaults(int argc, char **argv)
{
    uint8_t board = g_staged.board;
    config_defaults(&g_staged);
    g_staged.board = board;    /* keep hardware selection */
    printf("ok, defaults staged (board kept); run 'apply'\n");
    return 0;
}

static int cmd_factory(int argc, char **argv)
{
    esp_err_t e = config_erase();
    if (e != ESP_OK) { printf("error: erase failed (%s)\n", esp_err_to_name(e)); return 1; }
    printf("configuration erased, rebooting\n");
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
    return 0;
}

static int cmd_reboot(int argc, char **argv)
{
    printf("rebooting\n");
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
    return 0;
}

static int cmd_status(int argc, char **argv)
{
    if (argc >= 2) { print_json(metrics_json_status()); return 0; }
    wb_sys_t s;
    metrics_get(&s);
    wb_ap_info_t ai;
    wifi_ap_get_info(&ai);
    iperf3_status_t ip;
    iperf3_get_status(&ip);
    char up[24], ips[16];
    fmt_uptime(s.uptime_s, up, sizeof(up));
    struct in_addr a = { .s_addr = ai.ip };
    inet_ntoa_r(a, ips, sizeof(ips));

    printf("W-Beacon %s on %s, up %s, reset: %s\n", WB_FW_VERSION, board_get(g_cfg.board)->name, up, metrics_reset_reason());
    printf("AP      : '%s' %s, ch %d%s %s 802.11%s, %.2f dBm, %s, %s, %s\n", g_cfg.ssid,
           config_auth_name(config_effective_auth(&g_cfg)), ai.channel,
           ai.second == 1 ? "+" : (ai.second == 2 ? "-" : ""), g_cfg.bw40 ? "HT40" : "HT20",
           config_proto_name(g_cfg.proto), ai.tx_power_dbm, g_cfg.country, ips, ai.running ? "running" : "STOPPED");
    printf("BSSID   : " MACSTR "%s\n", MAC2STR(ai.bssid), g_cfg.hidden ? " (hidden SSID)" : "");
    printf("Clients : %d/%d (assoc %lu, disassoc %lu)\n", ai.clients, g_cfg.max_conn,
           (unsigned long)ai.assoc_total, (unsigned long)ai.disassoc_total);
    printf("CPU     : %.1f%% / %.1f%%, temp %.1f C\n", s.cpu[0], s.cpu[1], s.temp_c);
    printf("Heap    : internal %lu free, %lu min, %lu largest; PSRAM %lu/%lu free\n", (unsigned long)s.heap_free,
           (unsigned long)s.heap_min, (unsigned long)s.heap_largest, (unsigned long)s.psram_free,
           (unsigned long)s.psram_total);
    if (ip.state == IPF_OFF && g_cfg.iperf_en) printf("iperf3  : NOT LISTENING (port %u configured)", g_cfg.iperf_port);
    else if (ip.state == IPF_OFF) printf("iperf3  : disabled");
    else printf("iperf3  : %s on port %u", iperf3_state_name(ip.state), ip.port);
    printf(", %lu ok / %lu failed",
           (unsigned long)ip.tests_done, (unsigned long)ip.tests_failed);
    if (ip.state == IPF_RUNNING) printf(", now rx %.2f tx %.2f Mbps (%s)", ip.rx_mbps, ip.tx_mbps, ip.peer);
    printf("\n");
    if (ip.last.valid) {
        printf("  last  : %s %s x%d from %s, %.1f s, rx %.2f Mbps, tx %.2f Mbps", ip.last.udp ? "UDP" : "TCP",
               ip.last.bidir ? "bidir" : (ip.last.reverse ? "reverse" : "normal"), ip.last.streams, ip.last.peer,
               ip.last.secs, ip.last.rx_mbps, ip.last.tx_mbps);
        if (ip.last.udp && ip.last.rx_packets)
            printf(", rx jitter %.3f ms lost %llu/%llu", ip.last.rx_jitter_ms, (unsigned long long)ip.last.rx_lost,
                   (unsigned long long)ip.last.rx_packets);
        if (ip.last.udp && ip.last.tx_stats)
            printf(", tx jitter %.3f ms lost %llu/%llu (client side)", ip.last.tx_jitter_ms,
                   (unsigned long long)ip.last.tx_lost, (unsigned long long)ip.last.tx_packets);
        printf("\n");
    }
    return 0;
}

static int cmd_clients(int argc, char **argv)
{
    if (argc >= 2) { print_json(metrics_json_clients()); return 0; }
    static wb_client_t list[WB_MAX_CLIENTS];
    int n = wifi_ap_get_clients(list, WB_MAX_CLIENTS);
    printf("%d client(s)\n", n);
    if (!n) return 0;
    printf("  %-17s %-15s %4s %-3s %3s %10s  %s\n", "MAC", "IP", "RSSI", "PHY", "AID", "CONNECTED", "HOSTNAME");
    for (int i = 0; i < n; i++) {
        char ips[16] = "-", up[24];
        if (list[i].ip) { struct in_addr a = { .s_addr = list[i].ip }; inet_ntoa_r(a, ips, sizeof(ips)); }
        snprintf(up, sizeof(up), "%lus", (unsigned long)list[i].connected_s);
        printf("  " MACSTR " %-15s %4d %-3s %3d %10s  %s\n", MAC2STR(list[i].mac), ips, list[i].rssi,
               list[i].phy, list[i].aid, up, list[i].hostname);
    }
    return 0;
}

static int cmd_events(int argc, char **argv)
{
    if (argc >= 2) { print_json(metrics_json_events()); return 0; }
    static wb_event_t ev[48];
    int n = wifi_ap_get_events(ev, 48);
    if (n == 0) printf("(no events)\n");
    for (int i = n - 1; i >= 0; i--) {
        printf("  %8lus %-10s", (unsigned long)ev[i].t_s, wifi_event_name(ev[i].type));
        if (ev[i].type <= WB_EV_IP) printf(" " MACSTR " aid %d", MAC2STR(ev[i].mac), ev[i].aid);
        if (ev[i].ip) { struct in_addr a = { .s_addr = ev[i].ip }; printf(" %s", inet_ntoa(a)); }
        if (ev[i].type == WB_EV_DISCONNECT) printf(" reason %d (%s)", ev[i].reason, wifi_reason_str(ev[i].reason));
        printf("\n");
    }
    return 0;
}

static int cmd_kick(int argc, char **argv)
{
    uint8_t mac[6];
    if (argc != 2 || !parse_mac(argv[1], mac)) { printf("usage: kick <aa:bb:cc:dd:ee:ff>\n"); return 1; }
    esp_err_t e = wifi_ap_kick(mac);
    printf(e == ESP_OK ? "ok\n" : "error: %s\n", esp_err_to_name(e));
    return e == ESP_OK ? 0 : 1;
}

static int cmd_json(int argc, char **argv)
{
    const char *what = argc >= 2 ? argv[1] : "status";
    if (!strcmp(what, "status")) print_json(metrics_json_status());
    else if (!strcmp(what, "clients")) print_json(metrics_json_clients());
    else if (!strcmp(what, "events")) print_json(metrics_json_events());
    else if (!strcmp(what, "device")) print_json(metrics_json_device());
    else if (!strcmp(what, "ap")) print_json(metrics_json_ap());
    else if (!strcmp(what, "iperf")) print_json(metrics_json_iperf());
    else if (!strcmp(what, "config")) { char *a[] = { "show", "-j" }; return cmd_show(2, a); }
    else { printf("usage: json [status|clients|events|device|ap|iperf|config]\n"); return 1; }
    return 0;
}

static int cmd_version(int argc, char **argv)
{
    printf("W-Beacon %s, ESP-IDF %s, board %s\n", WB_FW_VERSION, esp_get_idf_version(), board_get(g_cfg.board)->name);
    return 0;
}

static int cmd_log(int argc, char **argv)
{
    static const char *names[] = { "none", "error", "warn", "info", "debug", "verbose" };
    if (argc < 2) { printf("usage: log <none|error|warn|info|debug> [tag]\n"); return 1; }
    for (int i = 0; i < 6; i++) {
        if (!strcasecmp(argv[1], names[i])) {
            esp_log_level_set(argc >= 3 ? argv[2] : "*", (esp_log_level_t)i);
            printf("ok\n");
            return 0;
        }
    }
    printf("error: unknown level\n");
    return 1;
}

static void param_help_cb(const char *key, const char *help, void *arg)
{
    printf("    %-11s %s\n", key, help);
}

static int cmd_params(int argc, char **argv)
{
    printf("Parameters for 'set' (aliases: ch=channel, txpower=power, password=psk):\n");
    config_foreach(param_help_cb, NULL);
    printf("Example: set ssid=LabAP psk=12345678 ch=11 power=8.5\n         apply\n");
    return 0;
}

void console_start(void)
{
    esp_console_repl_t *repl = NULL;
    esp_console_repl_config_t rc = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    rc.prompt = "wbeacon>";
    rc.max_cmdline_length = CONSOLE_LINE_MAX;
    rc.task_stack_size = 6144;

    const esp_console_cmd_t cmds[] = {
        { .command = "show",     .help = "Show configuration (show <key> | show -j for JSON)", .func = cmd_show },
        { .command = "set",      .help = "Stage a change: set <key> <value> | set k=v [k=v ...]", .func = cmd_set },
        { .command = "params",   .help = "List configurable parameters", .func = cmd_params },
        { .command = "apply",    .help = "Apply staged changes and save to flash", .func = cmd_apply },
        { .command = "save",     .help = "Same as apply", .func = cmd_apply },
        { .command = "discard",  .help = "Drop staged changes", .func = cmd_discard },
        { .command = "defaults", .help = "Stage factory defaults (keeps board); then apply", .func = cmd_defaults },
        { .command = "factory",  .help = "Erase stored configuration and reboot", .func = cmd_factory },
        { .command = "status",   .help = "Device / AP / iperf summary (status -j for JSON)", .func = cmd_status },
        { .command = "clients",  .help = "List associated stations (clients -j for JSON)", .func = cmd_clients },
        { .command = "events",   .help = "Connect / disconnect log (events -j for JSON)", .func = cmd_events },
        { .command = "kick",     .help = "Deauthenticate a station: kick <mac>", .func = cmd_kick },
        { .command = "json",     .help = "Print JSON: json [status|clients|events|device|ap|iperf|config]", .func = cmd_json },
        { .command = "log",      .help = "Set log level: log <level> [tag]", .func = cmd_log },
        { .command = "version",  .help = "Firmware version", .func = cmd_version },
        { .command = "reboot",   .help = "Restart the device", .func = cmd_reboot },
    };
    ESP_ERROR_CHECK(esp_console_new_repl_stdio(&rc, &repl));
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    /* The REPL installs the USB-Serial/JTAG driver with a 256-byte RX ring buffer; a pasted line
     * longer than that loses its tail (and the CR, merging it with the next line) while the
     * console is still echoing. Reinstall it with room for a full console line. */
    usb_serial_jtag_vfs_use_nonblocking();
    usb_serial_jtag_driver_uninstall();
    usb_serial_jtag_driver_config_t uj = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    uj.rx_buffer_size = 2 * CONSOLE_LINE_MAX;
    if (usb_serial_jtag_driver_install(&uj) != ESP_OK) {
        uj.rx_buffer_size = 256;                               /* fall back to the default */
        ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&uj));
    }
    usb_serial_jtag_vfs_use_driver();
#endif
    esp_console_register_help_command();
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) ESP_ERROR_CHECK(esp_console_cmd_register(&cmds[i]));
    ESP_ERROR_CHECK(esp_console_start_repl(repl));
}
