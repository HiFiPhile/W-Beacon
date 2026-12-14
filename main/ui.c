#include <stdio.h>
#include <string.h>
#include "ui.h"
#include "lcd.h"
#include "led.h"
#include "board.h"
#include "wifi_ap.h"
#include "iperf3.h"
#include "metrics.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"

#define TAG "ui"
#define TICK_MS    20
#define REDRAW_MS  250
#define LONG_MS    1000

enum { PAGE_MAIN = 0, PAGE_CLIENTS, PAGE_IPERF, PAGE_SYSTEM, PAGE_COUNT };

static const board_t *s_board;
static volatile bool s_reconf;
static int s_page;
static bool s_screen_on = true;
static wb_config_t s_cfg;          /* snapshot of g_cfg, refreshed every tick */

#define ROW(n) (18 + (n) * 9)

void ui_request_reconfigure(void) { s_reconf = true; }

static void ip_to_str(uint32_t ip, char *out, size_t n)
{
    struct in_addr a = { .s_addr = ip };
    inet_ntoa_r(a, out, n);
}

static void fmt_uptime(uint32_t s, char *out, size_t n)
{
    uint32_t d = s / 86400, h = (s / 3600) % 24, m = (s / 60) % 60;
    if (d) snprintf(out, n, "%lud%02luh%02lum", (unsigned long)d, (unsigned long)h, (unsigned long)m);
    else snprintf(out, n, "%02lu:%02lu:%02lu", (unsigned long)h, (unsigned long)m, (unsigned long)(s % 60));
}

static uint16_t rssi_color(int r)
{
    return r > -60 ? C_GREEN : (r > -75 ? C_YELLOW : C_RED);
}

static void header(const char *title, uint16_t bg, const char *right)
{
    fb_rect(0, 0, LCD_W, 16, bg);
    fb_text(2, 4, title, C_WHITE, bg, 1);
    if (right) fb_text(LCD_W - 2 - (int)strlen(right) * 6, 4, right, C_WHITE, bg, 1);
}

static void page_dots(void)
{
    for (int i = 0; i < PAGE_COUNT; i++) {
        fb_rect(LCD_W - 4 - (PAGE_COUNT - 1 - i) * 5, LCD_H - 3, 3, 2, i == s_page ? C_WHITE : C_DGREY);
    }
}

static void draw_main(void)
{
    wb_ap_info_t ai;
    wifi_ap_get_info(&ai);
    iperf3_status_t ip;
    iperf3_get_status(&ip);
    wb_sys_t sys;
    metrics_get(&sys);
    wb_auth_t auth = config_effective_auth(&s_cfg);
    char buf[40];

    uint16_t hbg = auth == WB_AUTH_OPEN ? C_ORANGE : C_BLUE;
    if (!ai.running) hbg = C_RED;
    fb_rect(0, 0, LCD_W, 17, hbg);
    if (strlen(s_cfg.ssid) <= 13) fb_text(2, 1, s_cfg.ssid, C_WHITE, hbg, 2);
    else fb_text(2, 5, s_cfg.ssid, C_WHITE, hbg, 1);

    fb_textf(0, ROW(0), C_CYAN, C_BLACK, 1, "CH%-2d %s %4.1fdBm %s", ai.channel ? ai.channel : s_cfg.channel,
             s_cfg.bw40 ? "HT40" : "HT20", ai.tx_power_dbm, ((const char *[]){ "B", "BG", "BGN" })[s_cfg.proto % 3]);
    if (auth == WB_AUTH_OPEN) fb_text(0, ROW(1), "OPEN (no password)", C_ORANGE, C_BLACK, 1);
    else {
        int x = fb_textf(0, ROW(1), C_GREY, C_BLACK, 1, "%s ", config_auth_name(auth));
        fb_text(x, ROW(1), s_cfg.psk, C_WHITE, C_BLACK, 1);
    }
    ip_to_str(ai.ip, buf, sizeof(buf));
    int x = fb_text(0, ROW(2), "IP ", C_GREY, C_BLACK, 1);
    fb_text(x, ROW(2), buf, C_WHITE, C_BLACK, 1);
    x = fb_text(0, ROW(3), "Clients ", C_GREY, C_BLACK, 1);
    fb_textf(x, ROW(3), ai.clients ? C_GREEN : C_WHITE, C_BLACK, 1, "%d/%d", ai.clients, s_cfg.max_conn);

    if (ip.state == IPF_RUNNING) {
        fb_textf(0, ROW(4), C_YELLOW, C_BLACK, 1, "iperf R%.1f T%.1f Mbps", ip.rx_mbps, ip.tx_mbps);
    } else if (ip.state == IPF_OFF) {
        fb_text(0, ROW(4), "iperf3 off", C_GREY, C_BLACK, 1);
    } else if (ip.last.valid) {
        fb_textf(0, ROW(4), C_GREY, C_BLACK, 1, "iperf last %.1f Mbps",
                 ip.last.rx_mbps > ip.last.tx_mbps ? ip.last.rx_mbps : ip.last.tx_mbps);
    } else {
        fb_textf(0, ROW(4), C_GREY, C_BLACK, 1, "iperf3 :%u %s", ip.port, iperf3_state_name(ip.state));
    }
    fmt_uptime(sys.uptime_s, buf, sizeof(buf));
    fb_textf(0, ROW(5), C_GREY, C_BLACK, 1, "UP %s %2.0fC %2.0f%%", buf, sys.temp_c, (sys.cpu[0] + sys.cpu[1]) / 2);
    page_dots();
}

static void draw_clients(void)
{
    static wb_client_t list[WB_MAX_CLIENTS];
    static int scroll;
    int n = wifi_ap_get_clients(list, WB_MAX_CLIENTS);
    char right[12];
    snprintf(right, sizeof(right), "%d/%d", n, s_cfg.max_conn);
    header("Clients", C_DGREY, right);
    if (n == 0) {
        fb_text(0, ROW(0), "No clients connected", C_GREY, C_BLACK, 1);
        fb_text(0, ROW(2), "Join:", C_GREY, C_BLACK, 1);
        fb_text(0, ROW(3), s_cfg.ssid, C_WHITE, C_BLACK, 1);
        page_dots();
        return;
    }
    const int rows = 7;
    int start = 0;
    if (n > rows) {
        start = (scroll / 12) % n;     /* rotate every ~3 s */
        scroll++;
    }
    for (int r = 0; r < rows && r < n; r++) {
        const wb_client_t *c = &list[(start + r) % n];
        int y = 17 + r * 9;
        char ip[16] = "-";
        if (c->ip) ip_to_str(c->ip, ip, sizeof(ip));
        int x = fb_textf(0, y, C_WHITE, C_BLACK, 1, "%02x%02x%02x", c->mac[3], c->mac[4], c->mac[5]);
        x = fb_textf(x, y, rssi_color(c->rssi), C_BLACK, 1, "%4d", c->rssi);
        fb_textf(x, y, C_CYAN, C_BLACK, 1, " %s", ip);
    }
}

static void draw_iperf(void)
{
    iperf3_status_t st;
    iperf3_get_status(&st);
    char right[12];
    if (st.state != IPF_OFF) snprintf(right, sizeof(right), ":%u", st.port);
    else right[0] = 0;
    header("iperf3", st.state == IPF_RUNNING ? C_MAGENTA : C_DGREY, right);

    if (st.state == IPF_RUNNING || st.state == IPF_SETUP || st.state == IPF_RESULTS) {
        const char *mode = st.bidir ? "BIDIR" : (st.reverse ? "TX" : "RX");
        fb_textf(0, ROW(0), C_GREY, C_BLACK, 1, "%s %s x%d %s", st.udp ? "UDP" : "TCP", mode, st.streams, st.peer);
        if (st.bidir) {
            fb_textf(0, ROW(1), C_YELLOW, C_BLACK, 2, "R%5.1f", st.rx_mbps);
            fb_textf(0, ROW(3), C_YELLOW, C_BLACK, 2, "T%5.1f", st.tx_mbps);
            fb_text(78, ROW(3) + 8, "Mbps", C_GREY, C_BLACK, 1);
        } else {
            float v = st.reverse ? st.tx_mbps : st.rx_mbps;
            int x = fb_textf(0, ROW(1) + 2, C_YELLOW, C_BLACK, 2, "%.1f", v);
            fb_text(x + 4, ROW(1) + 10, "Mbps", C_GREY, C_BLACK, 1);
        }
        if (st.duration_s > 0) {
            float p = st.elapsed_s / st.duration_s;
            if (p > 1) p = 1;
            fb_rect(0, ROW(5) + 2, LCD_W, 5, C_DGREY);
            fb_rect(0, ROW(5) + 2, (int)(LCD_W * p), 5, C_MAGENTA);
        }
        fb_textf(0, ROW(6) - 2, C_GREY, C_BLACK, 1, "%s %.0f/%ds", iperf3_state_name(st.state), st.elapsed_s, st.duration_s);
        return;
    }
    if (st.state == IPF_OFF) {
        if (s_cfg.iperf_en) {
            fb_text(0, ROW(0), "Server NOT listening", C_RED, C_BLACK, 1);
            fb_textf(0, ROW(1), C_GREY, C_BLACK, 1, "port %u unavailable", s_cfg.iperf_port);
        } else {
            fb_text(0, ROW(0), "Server disabled", C_GREY, C_BLACK, 1);
            fb_text(0, ROW(1), "set iperf 1 + apply", C_GREY, C_BLACK, 1);
        }
    } else if (st.last.valid) {
        const iperf3_result_t *l = &st.last;
        fb_textf(0, ROW(0), C_GREY, C_BLACK, 1, "Last %s %s x%d %.0fs", l->udp ? "UDP" : "TCP",
                 l->bidir ? "BIDIR" : (l->reverse ? "TX" : "RX"), l->streams, l->secs);
        float v = l->bidir ? l->rx_mbps : (l->reverse ? l->tx_mbps : l->rx_mbps);
        int x = fb_textf(0, ROW(1) + 2, C_GREEN, C_BLACK, 2, "%.1f", v);
        fb_text(x + 4, ROW(1) + 10, "Mbps", C_GREY, C_BLACK, 1);
        if (l->bidir) fb_textf(0, ROW(3) + 2, C_GREEN, C_BLACK, 1, "TX %.1f Mbps", l->tx_mbps);
        else if (l->udp && !l->reverse && l->rx_packets)
            fb_textf(0, ROW(3) + 2, C_GREY, C_BLACK, 1, "jit %.2fms loss %.1f%%", l->rx_jitter_ms,
                     100.0 * l->rx_lost / l->rx_packets);
        else if (l->udp && l->reverse && l->tx_stats && l->tx_packets)
            fb_textf(0, ROW(3) + 2, C_GREY, C_BLACK, 1, "jit %.2fms loss %.1f%%", l->tx_jitter_ms,
                     100.0 * l->tx_lost / l->tx_packets);
        fb_textf(0, ROW(4) + 2, C_GREY, C_BLACK, 1, "peer %s", l->peer);
    } else {
        fb_text(0, ROW(0), "Waiting for client", C_WHITE, C_BLACK, 1);
        char ip[16];
        ip_to_str(s_cfg.ip, ip, sizeof(ip));
        fb_text(0, ROW(2), "iperf3 -c", C_GREY, C_BLACK, 1);
        fb_text(0, ROW(3), ip, C_CYAN, C_BLACK, 1);
    }
    fb_textf(0, ROW(5) + 2, C_GREY, C_BLACK, 1, "tests %lu ok %lu fail", (unsigned long)st.tests_done,
             (unsigned long)st.tests_failed);
    page_dots();
}

static void draw_system(void)
{
    wb_sys_t s;
    metrics_get(&s);
    wb_ap_info_t ai;
    wifi_ap_get_info(&ai);
    char buf[24];
    header("System", C_DGREY, "v" WB_FW_VERSION);
    fb_textf(0, ROW(0) - 1, C_WHITE, C_BLACK, 1, "Heap %luK min %luK", (unsigned long)(s.heap_free / 1024),
             (unsigned long)(s.heap_min / 1024));
    fb_textf(0, ROW(1) - 1, C_WHITE, C_BLACK, 1, "CPU %2.0f%% %2.0f%%  %.1fC", s.cpu[0], s.cpu[1], s.temp_c);
    fmt_uptime(s.uptime_s, buf, sizeof(buf));
    fb_textf(0, ROW(2) - 1, C_WHITE, C_BLACK, 1, "UP %s rst %s", buf, metrics_reset_reason());
    fb_textf(0, ROW(3) - 1, C_GREY, C_BLACK, 1, MACSTR, MAC2STR(ai.bssid));
    fb_textf(0, ROW(4) - 1, C_GREY, C_BLACK, 1, "Assoc %lu Disc %lu", (unsigned long)ai.assoc_total,
             (unsigned long)ai.disassoc_total);
    fb_textf(0, ROW(5) - 1, C_GREY, C_BLACK, 1, "%s %s", board_get(s_cfg.board)->name, s_cfg.country);
    fb_text(0, ROW(6) - 1, "http://AP-IP/", C_DGREY, C_BLACK, 1);
    page_dots();
}

static void update_led(void)
{
    if (!s_cfg.led_en) { led_set(0, 0, 0); return; }
    static uint32_t n;
    n++;
    iperf3_status_t st;
    iperf3_get_status(&st);
    wb_ap_info_t ai;
    wifi_ap_get_info(&ai);
    if (st.state == IPF_RUNNING) led_set((n & 1) ? 255 : 40, 0, (n & 1) ? 255 : 40);  /* magenta blink */
    else if (!ai.running) led_set(255, 0, 0);
    else if (ai.clients) led_set(0, 255, 0);
    else led_set(0, 0, 255);
}

static void ui_task(void *arg)
{
    int64_t last_draw = 0;
    int64_t press_t = 0;
    bool pressed = false, long_done = false;
    iperf3_state_t prev_ipf = IPF_OFF;

    for (;;) {
        int64_t now = esp_timer_get_time();
        bool force = false;

        /* consume the request before the snapshot so a change arriving now is not lost */
        bool reconf = s_reconf;
        if (reconf) s_reconf = false;
        config_snapshot(&s_cfg);
        if (reconf) {
            lcd_reconfigure(&s_cfg);
            if (!s_screen_on) lcd_power(false);      /* keep a switched-off screen off */
            force = true;
        }

        /* button: short press = next page, long press = screen on/off */
        if (s_board->button >= 0) {
            bool down = gpio_get_level(s_board->button) == 0;
            if (down && !pressed) { pressed = true; long_done = false; press_t = now; }
            else if (down && pressed && !long_done && now - press_t > LONG_MS * 1000) {
                long_done = true;
                s_screen_on = !s_screen_on;
                lcd_power(s_screen_on);
                force = true;
            } else if (!down && pressed) {
                pressed = false;
                if (!long_done && now - press_t > 30000) {
                    if (!s_screen_on) { s_screen_on = true; lcd_power(true); }
                    else s_page = (s_page + 1) % PAGE_COUNT;
                    force = true;
                }
            }
        }

        /* jump to the iperf page when a test starts */
        iperf3_status_t st;
        iperf3_get_status(&st);
        if (st.state == IPF_RUNNING && prev_ipf != IPF_RUNNING) { s_page = PAGE_IPERF; force = true; }
        prev_ipf = st.state;

        if (force || now - last_draw >= REDRAW_MS * 1000) {
            last_draw = now;
            update_led();
            if (s_screen_on) {
                fb_clear(C_BLACK);
                switch (s_page) {
                case PAGE_MAIN:    draw_main(); break;
                case PAGE_CLIENTS: draw_clients(); break;
                case PAGE_IPERF:   draw_iperf(); break;
                case PAGE_SYSTEM:  draw_system(); break;
                }
                lcd_flush();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(TICK_MS));
    }
}

void ui_start(void)
{
    config_snapshot(&s_cfg);
    s_board = board_get(s_cfg.board);
    if (s_board->button >= 0) {
        gpio_config_t io = { .pin_bit_mask = 1ULL << s_board->button, .mode = GPIO_MODE_INPUT,
                             .pull_up_en = GPIO_PULLUP_ENABLE };
        gpio_config(&io);
    }
    led_init(s_board);
    if (!lcd_init(s_board, &s_cfg)) return;      /* headless: no framebuffer memory */
    BaseType_t ok = xTaskCreatePinnedToCore(ui_task, "ui", 4096, NULL, 2, NULL, 0);
    configASSERT(ok == pdPASS);
}
