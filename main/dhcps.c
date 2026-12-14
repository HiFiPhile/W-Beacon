/*
 * Minimal RFC 2131 DHCP server for the SoftAP.
 *  - never sends a DNS server option; router option only when enabled
 *  - authoritative for its /24 (like dnsmasq --dhcp-authoritative): a client that
 *    asks for a free pool address it held before a beacon reboot gets it back
 *  - echoes the client identifier (RFC 6842); leases are keyed by MAC
 *  - relayed requests (giaddr != 0) are ignored: the beacon is the only L2 segment
 */
#include <string.h>
#include <errno.h>
#include "dhcps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_netif_ip_addr.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"

#define TAG "dhcps"

#define POOL_FIRST    2           /* .2 .. .33, skipping the server address */
#define POOL_SIZE     32
#define LEASE_S       7200
#define OFFER_HOLD_S  30
#define DECLINE_S     600
#define BOOTP_LEN     236
#define PKT_MAX       576
#define RX_BUF        1500

enum { DHCPDISCOVER = 1, DHCPOFFER, DHCPREQUEST, DHCPDECLINE, DHCPACK, DHCPNAK, DHCPRELEASE, DHCPINFORM };
enum { OPT_PAD = 0, OPT_MASK = 1, OPT_ROUTER = 3, OPT_HOSTNAME = 12, OPT_BCAST = 28, OPT_REQ_IP = 50,
       OPT_LEASE = 51, OPT_OVERLOAD = 52, OPT_MSGTYPE = 53, OPT_SERVER_ID = 54, OPT_RENEW = 58,
       OPT_REBIND = 59, OPT_CLIENT_ID = 61, OPT_END = 255 };

typedef enum { L_FREE = 0, L_OFFERED, L_BOUND, L_DECLINED } lstate_t;

typedef struct {
    lstate_t state;
    uint8_t  mac[6];             /* last holder (kept while FREE for re-grant); zero when declined */
    uint32_t ip;                 /* lwIP byte order; 0 = never used */
    int64_t  expires_us;
} lease_t;

typedef struct {                 /* configuration captured once per request */
    uint32_t server;
    bool     router;
} snap_t;

/* slot index == pool index, so each address has exactly one record */
static lease_t s_leases[POOL_SIZE];
static SemaphoreHandle_t s_lock;
static uint32_t s_server;        /* lwIP byte order */
static bool s_router;
static wb_dhcps_lease_cb_t s_cb;
static int s_sock = -1;

static int64_t now_us(void) { return esp_timer_get_time(); }

static uint32_t pool_ip(uint32_t server, int idx)
{
    uint32_t net = ntohl(server) & 0xFFFFFF00;
    uint32_t srv = ntohl(server) & 0xFF;
    uint32_t host = POOL_FIRST + idx;
    if (srv >= POOL_FIRST && host >= srv) host++;          /* skip the server address if inside the pool */
    return htonl(net | host);
}

static int pool_index(uint32_t ip)
{
    for (int i = 0; i < POOL_SIZE; i++) if (pool_ip(s_server, i) == ip) return i;
    return -1;
}

static bool same_subnet(uint32_t a, uint32_t b) { return (ntohl(a) & 0xFFFFFF00) == (ntohl(b) & 0xFFFFFF00); }

static void expire(int64_t now)
{
    for (int i = 0; i < POOL_SIZE; i++) {
        lease_t *l = &s_leases[i];
        if (l->state != L_FREE && l->expires_us < now) {
            if (l->state == L_DECLINED) memset(l, 0, sizeof(*l));
            else l->state = L_FREE;          /* keep mac+ip: the same client gets it back */
        }
    }
}

static lease_t *find_mac(const uint8_t *mac)
{
    for (int i = 0; i < POOL_SIZE; i++)
        if (s_leases[i].state != L_DECLINED && s_leases[i].ip && !memcmp(s_leases[i].mac, mac, 6)) return &s_leases[i];
    return NULL;
}

static lease_t *rec(uint32_t ip)
{
    int i = pool_index(ip);
    return i < 0 ? NULL : &s_leases[i];
}

/* may `ip` be given to mac right now? */
static bool available(uint32_t ip, const uint8_t *mac)
{
    lease_t *l = rec(ip);
    if (!l || l->state == L_DECLINED) return false;
    if (l->state == L_FREE) return true;
    return !memcmp(l->mac, mac, 6);
}

static lease_t *take(uint32_t ip, const uint8_t *mac)
{
    lease_t *old = find_mac(mac);
    if (old && old->ip != ip) {                         /* one record per client */
        old->state = L_FREE;
        memset(old->mac, 0, 6);
    }
    lease_t *l = rec(ip);
    if (memcmp(l->mac, mac, 6)) l->state = L_FREE;
    memcpy(l->mac, mac, 6);
    l->ip = ip;
    return l;
}

/* address for a DISCOVER */
static lease_t *choose(const uint8_t *mac, uint32_t want)
{
    lease_t *l = find_mac(mac);
    if (l) return l;                                    /* same address as before */
    if (want && available(want, mac)) return take(want, mac);
    for (int i = 0; i < POOL_SIZE; i++)                 /* never-used address first */
        if (s_leases[i].state == L_FREE && !s_leases[i].ip) return take(pool_ip(s_server, i), mac);
    for (int i = 0; i < POOL_SIZE; i++)                 /* then any free one */
        if (s_leases[i].state == L_FREE) return take(pool_ip(s_server, i), mac);
    return NULL;
}

/* ------------------------------------------------------------------------ */

typedef struct {
    bool ok;                     /* options area well formed and terminated */
    int  type;
    bool has_req, has_sid;
    uint32_t req_ip, sid;
    const uint8_t *cid;
    int  cid_len;
    char host[32];
} opts_t;

static void parse_opts(const uint8_t *o, int len, opts_t *r)
{
    memset(r, 0, sizeof(*r));
    int i = 0;
    while (i < len) {
        uint8_t c = o[i];
        if (c == OPT_PAD) { i++; continue; }
        if (c == OPT_END) { r->ok = true; return; }
        if (i + 1 >= len) return;
        uint8_t l = o[i + 1];
        if (i + 2 + l > len) return;                    /* truncated option: reject message */
        const uint8_t *v = &o[i + 2];
        switch (c) {
        case OPT_MSGTYPE:   if (l == 1) r->type = v[0]; break;
        case OPT_REQ_IP:    if (l == 4) { memcpy(&r->req_ip, v, 4); r->has_req = true; } break;
        case OPT_SERVER_ID: if (l == 4) { memcpy(&r->sid, v, 4); r->has_sid = true; } break;
        case OPT_CLIENT_ID: if (l >= 1) { r->cid = v; r->cid_len = l; } break;
        case OPT_HOSTNAME: {
            int k = l < (int)sizeof(r->host) - 1 ? l : (int)sizeof(r->host) - 1;
            memcpy(r->host, v, k);
            r->host[k] = 0;
            break;
        }
        case OPT_OVERLOAD: return;                      /* options in sname/file: unsupported */
        }
        i += 2 + l;
    }
}

static uint8_t *opt_put(uint8_t *p, uint8_t code, const void *v, uint8_t len)
{
    *p++ = code;
    *p++ = len;
    memcpy(p, v, len);
    return p + len;
}

static bool reply(const snap_t *cfg, const uint8_t *req, const opts_t *o, uint8_t rtype, uint32_t yiaddr)
{
    uint8_t pkt[PKT_MAX];
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 2;                                  /* BOOTREPLY */
    pkt[1] = 1;
    pkt[2] = 6;
    memcpy(&pkt[4], &req[4], 4);                 /* xid */
    memcpy(&pkt[10], &req[10], 2);               /* flags */
    if (o->type == DHCPINFORM) memcpy(&pkt[12], &req[12], 4);
    memcpy(&pkt[16], &yiaddr, 4);
    memcpy(&pkt[28], &req[28], 16);              /* chaddr */
    uint8_t *p = &pkt[BOOTP_LEN];
    *p++ = 99; *p++ = 130; *p++ = 83; *p++ = 99;
    p = opt_put(p, OPT_MSGTYPE, &rtype, 1);
    p = opt_put(p, OPT_SERVER_ID, &cfg->server, 4);
    if (o->cid) p = opt_put(p, OPT_CLIENT_ID, o->cid, o->cid_len);   /* <= 255 + header fits PKT_MAX */
    if (rtype != DHCPNAK) {
        uint32_t mask = htonl(0xFFFFFF00), bcast = cfg->server | htonl(0xFF);
        p = opt_put(p, OPT_MASK, &mask, 4);
        p = opt_put(p, OPT_BCAST, &bcast, 4);
        if (o->type != DHCPINFORM) {             /* RFC 2131 4.3.5: no lease times for INFORM */
            uint32_t lease = htonl(LEASE_S), t1 = htonl(LEASE_S / 2), t2 = htonl(LEASE_S * 7 / 8);
            p = opt_put(p, OPT_LEASE, &lease, 4);
            p = opt_put(p, OPT_RENEW, &t1, 4);
            p = opt_put(p, OPT_REBIND, &t2, 4);
        }
        if (cfg->router) p = opt_put(p, OPT_ROUTER, &cfg->server, 4);
        /* deliberately no DNS server option: the beacon has no uplink */
    }
    *p++ = OPT_END;
    int len = p - pkt;
    if (len < 300) len = 300;

    /* RFC 2131 4.1: NAK broadcast; configured clients (ciaddr) unicast; otherwise
     * broadcast (the permitted fallback, sockets cannot unicast before ARP exists) */
    uint32_t ciaddr;
    memcpy(&ciaddr, &req[12], 4);
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(68), .sin_addr.s_addr = htonl(INADDR_BROADCAST) };
    if (rtype != DHCPNAK && ciaddr) to.sin_addr.s_addr = ciaddr;
    if (sendto(s_sock, pkt, len, 0, (struct sockaddr *)&to, sizeof(to)) < 0) {
        ESP_LOGW(TAG, "send failed: %d", errno);
        return false;
    }
    return true;
}

static void handle(const uint8_t *b, int n)
{
    if (n < BOOTP_LEN + 4 || b[0] != 1 || b[1] != 1 || b[2] != 6) return;
    if (b[BOOTP_LEN] != 99 || b[BOOTP_LEN + 1] != 130 || b[BOOTP_LEN + 2] != 83 || b[BOOTP_LEN + 3] != 99) return;
    uint32_t giaddr, ciaddr;
    memcpy(&giaddr, &b[24], 4);
    memcpy(&ciaddr, &b[12], 4);
    if (giaddr) return;                                 /* relayed: out of scope */
    opts_t o;
    parse_opts(&b[BOOTP_LEN + 4], n - BOOTP_LEN - 4, &o);
    if (!o.ok || !o.type) return;
    const uint8_t *mac = &b[28];

    xSemaphoreTake(s_lock, portMAX_DELAY);
    snap_t cfg = { .server = s_server, .router = s_router };
    int64_t now = now_us();
    expire(now);
    uint8_t rtype = 0;
    uint32_t yi = 0;
    lease_t *l = NULL;
    bool bind = false, unbind = false;
    lease_t prev = { 0 };                              /* restored if the ACK cannot be sent */

    switch (o.type) {
    case DHCPDISCOVER:
        l = choose(mac, o.has_req ? o.req_ip : 0);
        if (l) {
            if (l->state != L_BOUND) {
                l->state = L_OFFERED;
                l->expires_us = now + OFFER_HOLD_S * 1000000LL;
            }
            rtype = DHCPOFFER;
            yi = l->ip;
        } else {
            ESP_LOGW(TAG, "address pool exhausted");
        }
        break;

    case DHCPREQUEST:
        if (o.has_sid) {
            /* SELECTING: must match the offer we made; ciaddr must be 0 and option 50 present */
            if (ciaddr || !o.has_req) break;
            if (o.sid != cfg.server) {                  /* client chose another server */
                if ((l = find_mac(mac)) && l->state == L_OFFERED) l->state = L_FREE;
                break;
            }
            l = find_mac(mac);
            if (o.has_req && l && l->ip == o.req_ip && (l->state == L_OFFERED || l->state == L_BOUND)) {
                prev = *l;
                bind = true;
            } else {
                rtype = DHCPNAK;
            }
        } else {
            /* INIT-REBOOT (option 50, ciaddr 0) or RENEWING/REBINDING (ciaddr, no option 50) */
            if (o.has_req == (ciaddr != 0)) break;     /* contradictory or empty: ignore */
            uint32_t want = o.has_req ? o.req_ip : ciaddr;
            if (!same_subnet(want, cfg.server)) { rtype = DHCPNAK; break; }   /* moved to our network */
            lease_t *cur = find_mac(mac);
            if (cur && cur->state == L_BOUND && cur->ip != want) { rtype = DHCPNAK; break; }  /* wrong address */
            if (available(want, mac)) {                 /* ours, or free: authoritative re-grant */
                lease_t *old = find_mac(mac);
                if (old && old->ip == want) prev = *old; else { prev = *rec(want); prev.state = L_FREE; }
                l = take(want, mac);
                bind = true;
            } else {
                rtype = DHCPNAK;                        /* another client's, declined, or outside the pool */
            }
        }
        if (bind) {
            l->state = L_BOUND;
            l->expires_us = now + LEASE_S * 1000000LL;
            rtype = DHCPACK;
            yi = l->ip;
        }
        break;

    case DHCPDECLINE:
        /* address conflict: quarantine the address itself, independent of the client */
        if (o.has_sid && o.sid == cfg.server && o.has_req && (l = rec(o.req_ip)) && !memcmp(l->mac, mac, 6)) {
            memset(l, 0, sizeof(*l));
            l->state = L_DECLINED;
            l->ip = o.req_ip;
            l->expires_us = now + DECLINE_S * 1000000LL;
            unbind = true;
            esp_ip4_addr_t a = { .addr = o.req_ip };
            ESP_LOGW(TAG, "address " IPSTR " declined (conflict)", IP2STR(&a));
        }
        break;

    case DHCPRELEASE:
        if (o.has_sid && o.sid == cfg.server && ciaddr && (l = rec(ciaddr)) && !memcmp(l->mac, mac, 6) &&
            l->state == L_BOUND) {
            l->state = L_FREE;                          /* keep mac+ip for a later re-grant */
            unbind = true;
        }
        break;

    case DHCPINFORM:
        if (ciaddr && same_subnet(ciaddr, cfg.server)) rtype = DHCPACK;
        break;
    }
    xSemaphoreGive(s_lock);

    bool sent = rtype && reply(&cfg, b, &o, rtype, o.type == DHCPINFORM ? 0 : yi);
    if (bind && !sent) {                               /* not delivered: do not publish the binding */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        lease_t *r = rec(yi);
        if (r && cfg.server == s_server && !memcmp(r->mac, mac, 6)) *r = prev;
        xSemaphoreGive(s_lock);
        bind = false;
    }
    if (s_cb && bind) s_cb(mac, yi, o.host);
    if (s_cb && unbind) s_cb(mac, 0, "");
}

static void wb_dhcps_task(void *arg)
{
    static uint8_t buf[RX_BUF + 1];
    for (;;) {
        int n = recv(s_sock, buf, sizeof(buf), 0);
        if (n < 0) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
        if (n > RX_BUF) continue;                       /* truncated datagram */
        handle(buf, n);
    }
}

void wb_dhcps_configure(uint32_t server_ip, bool offer_router)
{
    if (!s_lock) return;                               /* server failed to start */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!same_subnet(server_ip, s_server)) {
        memset(s_leases, 0, sizeof(s_leases));          /* new subnet: old leases are meaningless */
        s_server = server_ip;
    } else if (server_ip != s_server) {
        /* same /24: keep leases; the pool shifts around the new server address */
        lease_t old[POOL_SIZE];
        memcpy(old, s_leases, sizeof(old));
        memset(s_leases, 0, sizeof(s_leases));
        s_server = server_ip;
        for (int i = 0; i < POOL_SIZE; i++) {
            if (!old[i].ip || old[i].ip == server_ip) continue;
            int k = pool_index(old[i].ip);
            if (k >= 0) s_leases[k] = old[i];
        }
    }
    s_router = offer_router;
    xSemaphoreGive(s_lock);
}

bool wb_dhcps_lookup(const uint8_t mac[6], uint32_t *ip)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    expire(now_us());
    lease_t *l = find_mac(mac);
    bool ok = l && l->state == L_BOUND;
    if (ok) *ip = l->ip;
    xSemaphoreGive(s_lock);
    return ok;
}

esp_err_t wb_dhcps_start(wb_dhcps_lease_cb_t cb)
{
    s_cb = cb;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;
    /* bind synchronously so a failure reaches the caller */
    s_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_sock < 0) { vSemaphoreDelete(s_lock); s_lock = NULL; return ESP_FAIL; }
    int one = 1;
    setsockopt(s_sock, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
    setsockopt(s_sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(67), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(s_sock, (struct sockaddr *)&a, sizeof(a)) < 0) {
        ESP_LOGE(TAG, "cannot bind UDP 67: %d", errno);
        close(s_sock);
        s_sock = -1;
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
        return ESP_FAIL;
    }
    if (xTaskCreate(wb_dhcps_task, "dhcps", 3072, NULL, 4, NULL) != pdPASS) {
        close(s_sock);
        s_sock = -1;
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "DHCP server running");
    return ESP_OK;
}
