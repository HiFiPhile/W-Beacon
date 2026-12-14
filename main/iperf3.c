/*
 * Minimal iperf3-compatible server.
 *
 * Supports: TCP and UDP, normal / reverse (-R) / bidirectional (--bidir), parallel
 * streams (IPF_MAX_STREAMS in total, i.e. -P 8 or --bidir -P 4), -t / -n / -k
 * (client-terminated, as in upstream iperf3), -b pacing, -O omit,
 * --get-server-output, 32- and 64-bit UDP counters.
 * Not supported: authentication (--username), SCTP, UDP blocks > 1472 bytes.
 *
 * Protocol (iperf3 >= 3.1):
 *   ctrl TCP: client -> 37 byte cookie
 *             server -> PARAM_EXCHANGE, client -> JSON params (u32 BE length + text)
 *             server -> CREATE_STREAMS; client opens data streams
 *                       (TCP: connect + cookie; UDP: 4 byte hello, server replies)
 *             server -> TEST_START, TEST_RUNNING; data flows
 *             client -> TEST_END
 *             server -> EXCHANGE_RESULTS; client -> JSON results; server -> JSON results
 *             server -> DISPLAY_RESULTS; client -> IPERF_DONE
 *
 * Every blocking step has an absolute deadline and a running test is aborted when no
 * data moves for IDLE_TIMEOUT_US, so a vanished client can never wedge the server.
 */
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/time.h>
#include "iperf3.h"
#include "metrics.h"
#include "wifi_ap.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "cJSON.h"

#define TAG "iperf3"

#define COOKIE_SIZE      37
#define IPF_MAX_STREAMS  8
#define IPF_BUF_SIZE     (16 * 1024)
#define UDP_MAX_PAYLOAD  1472
#define JSON_MAX         (16 * 1024)
#define STEP_TIMEOUT_US  (5 * 1000000LL)       /* one control-channel step */
#define SETUP_TIMEOUT_US (10 * 1000000LL)      /* all streams connected */
#define IDLE_TIMEOUT_US  (10 * 1000000LL)      /* no receive / TCP-send progress while running */
#define MAX_TEST_US      (24 * 3600 * 1000000LL)
#define TX_MIN_HEAP      (64 * 1024)           /* pause transmitting below this */
#define DRAIN_US         (200 * 1000)
#define MAX_STREAMS_NO_PSRAM 4                 /* internal RAM alone cannot buffer more */

enum {
    TEST_START = 1, TEST_RUNNING = 2, TEST_END = 4,
    PARAM_EXCHANGE = 9, CREATE_STREAMS = 10, SERVER_TERMINATE = 11, CLIENT_TERMINATE = 12,
    EXCHANGE_RESULTS = 13, DISPLAY_RESULTS = 14, IPERF_START = 15, IPERF_DONE = 16,
    ACCESS_DENIED = -1, SERVER_ERROR = -2,
};

/* iperf3 i_errno values reported with SERVER_ERROR */
#define IE_DURATION   5
#define IE_NUMSTREAMS 6
#define IE_BLOCKSIZE  7
#define IE_OMIT       12
#define IE_UNIMP      13
#define IE_RECVPARAMS 114

#define UDP_CONNECT_MSG          0x36373839u
#define UDP_CONNECT_REPLY        0x39383736u
#define LEGACY_UDP_CONNECT_MSG   123456789u
#define LEGACY_UDP_CONNECT_REPLY 987654321u

typedef enum { PH_IDLE = 0, PH_CREATE, PH_RUN } phase_t;

typedef struct {
    int      fd;                /* TCP data socket, -1 for UDP or closed */
    int      id;
    bool     sender;            /* true: server transmits on this stream */
    bool     udp;
    struct sockaddr_in peer;    /* UDP peer address */
    uint64_t bytes, blocks;
    uint64_t omit_bytes, omit_packets, omit_errors;
    uint64_t packet_count;      /* UDP rx: highest sequence seen; tx: packets sent */
    uint64_t cnt_error, outoforder;
    double   jitter;            /* seconds */
    int64_t  prev_transit_us;
    bool     have_transit;
    /* receive statistics reported by the client for streams we send on */
    bool     peer_valid;
    double   peer_jitter;
    uint64_t peer_errors, peer_packets;
    bool     peer_sent_valid;   /* client's sent-packet count for streams we receive */
    uint64_t peer_sent;
} stream_t;

typedef struct {
    phase_t  phase;
    int      ctrl;
    char     cookie[COOKIE_SIZE];
    char     peer[16];
    struct in_addr peer_addr;
    bool     udp, reverse, bidir, udp64, server_output;
    int      parallel, duration, omit, blksize;
    int      client_len;         /* block size the client negotiated (its pacing unit) */
    int      client_burst;       /* blocks the client sends back-to-back per pacing interval (-b rate/N) */
    uint64_t rate;
    int      udp_fd;
    stream_t st[IPF_MAX_STREAMS];
    int      nst, expect;
    int64_t  t_phase, t_start, t_meas, t_end;
    int64_t  t_progress;         /* last data received from the client */
    bool     omitting;
    bool     stream_err;
    int64_t  t_station;          /* last check that the client is still associated */
    int64_t  t_txprog;           /* last successful local transmission */
    bool     have_mac;
    uint8_t  peer_mac[6];
    int64_t  t_sample;
    uint64_t sample_rx, sample_tx;
} test_t;

static test_t s_t;
static int s_listen = -1;
static uint16_t s_port;
static volatile uint32_t s_want;        /* (enable << 16) | port, written atomically */
static SemaphoreHandle_t s_lock;
static iperf3_status_t s_status;
static uint8_t *s_rxbuf;          /* IPF_BUF_SIZE each, in PSRAM when available */
static uint8_t *s_txbuf;
static int s_max_streams = IPF_MAX_STREAMS;

static int64_t now_us(void) { return esp_timer_get_time(); }

/* ------------------------------------------------------------------------ */
/* socket helpers (bounded by absolute deadlines)                           */
/* ------------------------------------------------------------------------ */

static bool set_nonblock(int fd, bool nb)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) return false;
    return fcntl(fd, F_SETFL, nb ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK)) == 0;
}

/* lwIP select() can return 0 early (stale per-thread semaphore signal), so 0 does not
 * mean the timeout expired: keep waiting until the absolute deadline. */
static bool wait_fd(int fd, bool write, int64_t deadline)
{
    for (;;) {
        int64_t rem = deadline - now_us();
        if (rem <= 0) return false;
        fd_set s;
        FD_ZERO(&s);
        FD_SET(fd, &s);
        struct timeval tv = { .tv_sec = rem / 1000000, .tv_usec = rem % 1000000 };
        int r = select(fd + 1, write ? NULL : &s, write ? &s : NULL, NULL, &tv);
        if (r > 0) return true;
        if (r < 0 && errno != EINTR) return false;
    }
}

static int read_full(int fd, void *buf, size_t len, int64_t deadline)
{
    uint8_t *p = buf;
    while (len) {
        if (!wait_fd(fd, false, deadline)) return -1;
        int n = recv(fd, p, len, MSG_DONTWAIT);
        if (n == 0) return -1;
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return -1;
        }
        p += n;
        len -= n;
    }
    return 0;
}

static int write_full(int fd, const void *buf, size_t len, int64_t deadline)
{
    const uint8_t *p = buf;
    while (len) {
        if (!wait_fd(fd, true, deadline)) return -1;
        int n = send(fd, p, len, MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOMEM) { vTaskDelay(1); continue; }
            return -1;
        }
        p += n;
        len -= n;
    }
    return 0;
}

static int send_state(int8_t st)
{
    return write_full(s_t.ctrl, &st, 1, now_us() + STEP_TIMEOUT_US);
}

static int json_write(int fd, cJSON *j)
{
    char *s = cJSON_PrintUnformatted(j);
    if (!s) return -1;
    uint32_t len = strlen(s);
    uint32_t be = htonl(len);
    int64_t dl = now_us() + STEP_TIMEOUT_US;
    int r = write_full(fd, &be, 4, dl);
    if (r == 0) r = write_full(fd, s, len, dl);
    cJSON_free(s);
    return r;
}

/* Reads one length-prefixed JSON message; NULL on error/timeout/oversize. */
static cJSON *json_read(int fd)
{
    int64_t dl = now_us() + STEP_TIMEOUT_US;
    uint32_t be;
    if (read_full(fd, &be, 4, dl) < 0) return NULL;
    uint32_t len = ntohl(be);
    if (len == 0 || len > JSON_MAX) return NULL;
    char *buf = malloc(len + 1);
    if (!buf) return NULL;                   /* caller tears the session down */
    cJSON *j = NULL;
    if (read_full(fd, buf, len, dl) == 0) {
        buf[len] = 0;
        j = cJSON_Parse(buf);                /* nesting bounded by CONFIG_CJSON_NESTING_LIMIT */
    }
    free(buf);
    return j;
}

static void send_error(int ierr)
{
    int8_t st = SERVER_ERROR;
    int32_t e[2] = { htonl(ierr), htonl(0) };
    int64_t dl = now_us() + 1000000;
    if (write_full(s_t.ctrl, &st, 1, dl) == 0) write_full(s_t.ctrl, e, sizeof(e), dl);
}

/* ------------------------------------------------------------------------ */
/* status                                                                   */
/* ------------------------------------------------------------------------ */

static void sum_bytes(uint64_t *rx, uint64_t *tx)
{
    *rx = *tx = 0;
    for (int i = 0; i < s_t.nst; i++) {
        if (s_t.st[i].sender) *tx += s_t.st[i].bytes;
        else *rx += s_t.st[i].bytes;
    }
}

static void status_update(iperf3_state_t st)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.state = st;
    s_status.port = s_port;
    if (st == IPF_IDLE || st == IPF_OFF) {
        s_status.peer[0] = 0;
        s_status.streams = 0;
        s_status.rx_mbps = s_status.tx_mbps = 0;
        s_status.elapsed_s = 0;
        s_status.rx_bytes = s_status.tx_bytes = 0;
    } else {
        strlcpy(s_status.peer, s_t.peer, sizeof(s_status.peer));
        s_status.udp = s_t.udp;
        s_status.reverse = s_t.reverse;
        s_status.bidir = s_t.bidir;
        s_status.streams = s_t.parallel;
        s_status.duration_s = s_t.duration;
    }
    xSemaphoreGive(s_lock);
}

static void status_sample(int64_t now)
{
    if (now - s_t.t_sample < 500000) return;
    uint64_t rx, tx;
    sum_bytes(&rx, &tx);
    float dt = (now - s_t.t_sample) / 1e6f;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.rx_mbps = (rx - s_t.sample_rx) * 8 / dt / 1e6f;
    s_status.tx_mbps = (tx - s_t.sample_tx) * 8 / dt / 1e6f;
    s_status.rx_bytes = rx;
    s_status.tx_bytes = tx;
    s_status.elapsed_s = (now - s_t.t_start) / 1e6f;
    xSemaphoreGive(s_lock);
    s_t.t_sample = now;
    s_t.sample_rx = rx;
    s_t.sample_tx = tx;
}

void iperf3_get_status(iperf3_status_t *out)
{
    if (!s_lock) { memset(out, 0, sizeof(*out)); return; }   /* disabled at boot (no memory) */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_status;
    xSemaphoreGive(s_lock);
}

const char *iperf3_state_name(iperf3_state_t s)
{
    switch (s) {
    case IPF_OFF:     return "off";
    case IPF_IDLE:    return "idle";
    case IPF_SETUP:   return "setup";
    case IPF_RUNNING: return "running";
    case IPF_RESULTS: return "results";
    }
    return "?";
}

/* ------------------------------------------------------------------------ */
/* test lifecycle                                                           */
/* ------------------------------------------------------------------------ */

static void test_cleanup(bool failed, const char *why)
{
    /* count first: a client may query the API the moment it sees the close */
    if (failed && s_t.phase != PH_IDLE) {
        ESP_LOGW(TAG, "test with %s aborted: %s", s_t.peer, why ? why : "?");
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.tests_failed++;
        xSemaphoreGive(s_lock);
    }
    for (int i = 0; i < s_t.nst; i++) {
        if (s_t.st[i].fd >= 0) close(s_t.st[i].fd);
    }
    if (s_t.udp_fd >= 0) close(s_t.udp_fd);
    if (s_t.ctrl >= 0) close(s_t.ctrl);
    memset(&s_t, 0, sizeof(s_t));
    s_t.ctrl = -1;
    s_t.udp_fd = -1;
    status_update(s_listen >= 0 ? IPF_IDLE : IPF_OFF);
}

/* iperf3 sends some flags as JSON true and others as the number 1 */
static bool jflag(cJSON *j, const char *key)
{
    cJSON *v = cJSON_GetObjectItem(j, key);
    return cJSON_IsTrue(v) || (cJSON_IsNumber(v) && v->valuedouble != 0);
}

/* integer parameter with range check; absent -> def */
static bool jint(cJSON *j, const char *key, double def, double min, double max, double *out)
{
    cJSON *v = cJSON_GetObjectItem(j, key);
    if (!v) { *out = def; return true; }
    if (!cJSON_IsNumber(v) || !isfinite(v->valuedouble) || v->valuedouble < min || v->valuedouble > max ||
        floor(v->valuedouble) != v->valuedouble) return false;
    *out = v->valuedouble;
    return true;
}

static bool parse_params(cJSON *j, int *ierr)
{
    double d;
    *ierr = IE_RECVPARAMS;
    if (!cJSON_IsObject(j)) return false;
    s_t.udp = jflag(j, "udp");
    if (!s_t.udp && !jflag(j, "tcp")) { *ierr = IE_UNIMP; return false; }   /* SCTP etc. */
    if (cJSON_GetObjectItem(j, "authtoken")) { *ierr = IE_UNIMP; return false; }
    s_t.reverse = jflag(j, "reverse");
    s_t.bidir = jflag(j, "bidirectional");
    s_t.udp64 = jflag(j, "udp_counters_64bit");
    s_t.server_output = jflag(j, "get_server_output");

    if (!jint(j, "time", 10, 0, 86400, &d)) { *ierr = IE_DURATION; return false; }
    s_t.duration = (int)d;
    if (!jint(j, "omit", 0, 0, 600, &d)) { *ierr = IE_OMIT; return false; }
    s_t.omit = (int)d;
    if (!jint(j, "parallel", 1, 1, s_max_streams, &d)) { *ierr = IE_NUMSTREAMS; return false; }
    s_t.parallel = (int)d;
    if (!jint(j, "len", 0, 0, 1 << 24, &d)) { *ierr = IE_BLOCKSIZE; return false; }
    s_t.blksize = (int)d;
    s_t.client_len = s_t.blksize ? s_t.blksize : (s_t.udp ? 1460 : 128 * 1024);
    if (!jint(j, "bandwidth", 0, 0, 1e12, &d)) return false;
    s_t.rate = (uint64_t)d;
    if (!jint(j, "burst", 1, 0, 1000, &d)) return false;      /* honoured by the client; we do not burst */
    s_t.client_burst = d < 1 ? 1 : (int)d;
    if (!jint(j, "num", 0, 0, 1e18, &d) || !jint(j, "blockcount", 0, 0, 1e18, &d)) return false;
    /* -n / -k are honoured by the client, which sends TEST_END (as upstream) */

    s_t.expect = s_t.bidir ? s_t.parallel * 2 : s_t.parallel;
    if (s_t.expect > s_max_streams) { *ierr = IE_NUMSTREAMS; return false; }
    if (s_t.udp) {
        if (s_t.blksize == 0) s_t.blksize = 1460;
        if (s_t.blksize < 16 || s_t.blksize > UDP_MAX_PAYLOAD) { *ierr = IE_BLOCKSIZE; return false; }
    } else {
        /* TCP has no framing: the size of each write() does not matter to the peer */
        if (s_t.blksize == 0 || s_t.blksize > IPF_BUF_SIZE) s_t.blksize = IPF_BUF_SIZE;
    }
    return true;
}

static bool add_stream(int fd, const struct sockaddr_in *peer)
{
    stream_t *s = &s_t.st[s_t.nst];
    memset(s, 0, sizeof(*s));
    s->fd = fd;
    s->udp = s_t.udp;
    /* iperf3 numbers streams 1, 3, 4, 5, ... (quirk of iperf_add_stream) */
    s->id = s_t.nst == 0 ? 1 : s_t.nst + 2;
    /* bidir: the client connects its sending streams first */
    s->sender = s_t.bidir ? (s_t.nst >= s_t.parallel) : s_t.reverse;
    if (peer) s->peer = *peer;
    if (fd >= 0) {
        if (!set_nonblock(fd, true)) return false;
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    }
    s_t.nst++;
    return true;
}

static void start_test(void)
{
    for (int i = 0; i < s_t.nst; i++) {
        stream_t *s = &s_t.st[i];
        if (s->udp) continue;
        char c;
        int n = s->fd < 0 ? 0 : recv(s->fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
            test_cleanup(true, "data stream closed during setup");
            return;
        }
    }
    if (send_state(TEST_START) < 0 || send_state(TEST_RUNNING) < 0) {
        test_cleanup(true, "control write failed");
        return;
    }
    int64_t now = now_us();
    s_t.phase = PH_RUN;
    s_t.t_start = s_t.t_meas = s_t.t_sample = s_t.t_progress = s_t.t_station = s_t.t_txprog = now;
    s_t.omitting = s_t.omit > 0;
    ESP_LOGI(TAG, "test start: %s %s P%d t=%d omit=%d len=%d rate=%llu from %s",
             s_t.udp ? "UDP" : "TCP", s_t.bidir ? "bidir" : (s_t.reverse ? "reverse" : "normal"),
             s_t.parallel, s_t.duration, s_t.omit, s_t.blksize, (unsigned long long)s_t.rate, s_t.peer);
    status_update(IPF_RUNNING);
}

static void accept_control(int fd, const struct sockaddr_in *from)
{
    s_t.ctrl = fd;
    s_t.udp_fd = -1;
    s_t.peer_addr = from->sin_addr;
    inet_ntoa_r(from->sin_addr, s_t.peer, sizeof(s_t.peer));
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    /* detect a vanished client in ~20 s even when no data is expected from it */
    int kidle = 8, kintvl = 4, kcnt = 3;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &kidle, sizeof(kidle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &kintvl, sizeof(kintvl));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &kcnt, sizeof(kcnt));

    if (read_full(fd, s_t.cookie, COOKIE_SIZE, now_us() + STEP_TIMEOUT_US) < 0) {
        test_cleanup(false, NULL);
        return;
    }
    s_t.cookie[COOKIE_SIZE - 1] = 0;
    s_t.phase = PH_CREATE;           /* busy from here */
    s_t.t_phase = s_t.t_station = now_us();
    wb_client_t wc;
    s_t.have_mac = wifi_ap_find_by_ip(s_t.peer_addr.s_addr, &wc);
    if (s_t.have_mac) memcpy(s_t.peer_mac, wc.mac, 6);
    status_update(IPF_SETUP);

    if (send_state(PARAM_EXCHANGE) < 0) { test_cleanup(true, "control write failed"); return; }
    cJSON *j = json_read(fd);
    int ierr = IE_RECVPARAMS;
    bool ok = j && parse_params(j, &ierr);
    cJSON_Delete(j);
    if (!ok) {
        send_error(ierr);
        test_cleanup(true, "bad parameters");
        return;
    }
    if (s_t.udp) {
        s_t.udp_fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(s_port), .sin_addr.s_addr = htonl(INADDR_ANY) };
        if (s_t.udp_fd < 0 || bind(s_t.udp_fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
            ESP_LOGE(TAG, "UDP bind failed: %d", errno);
            send_error(IE_UNIMP);
            test_cleanup(true, "UDP bind failed");
            return;
        }
        int rcvbuf = 64 * 1024;
        if (setsockopt(s_t.udp_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf)) < 0)
            ESP_LOGW(TAG, "SO_RCVBUF not supported");
        if (!set_nonblock(s_t.udp_fd, true)) {
            send_error(IE_UNIMP);
            test_cleanup(true, "fcntl failed");
            return;
        }
    }
    s_t.t_phase = now_us();
    if (send_state(CREATE_STREAMS) < 0) { test_cleanup(true, "control write failed"); return; }
}

static void handle_accept(void)
{
    struct sockaddr_in from;
    socklen_t fl = sizeof(from);
    int fd = accept(s_listen, (struct sockaddr *)&from, &fl);
    if (fd < 0) return;

    if (s_t.phase == PH_IDLE) {
        accept_control(fd, &from);
        return;
    }
    if (s_t.phase == PH_CREATE && !s_t.udp && s_t.nst < s_t.expect) {
        char ck[COOKIE_SIZE];
        int64_t dl = now_us() + 3000000, setup_end = s_t.t_phase + SETUP_TIMEOUT_US;
        if (dl > setup_end) dl = setup_end;
        if (read_full(fd, ck, COOKIE_SIZE, dl) == 0 && memcmp(ck, s_t.cookie, COOKIE_SIZE - 1) == 0) {
            if (!add_stream(fd, NULL)) { close(fd); test_cleanup(true, "fcntl failed"); return; }
            if (s_t.nst == s_t.expect) {
                if (now_us() > setup_end) test_cleanup(true, "stream setup timed out");
                else start_test();
            }
            return;
        }
    }
    /* busy, or a foreign cookie */
    int8_t d = ACCESS_DENIED;
    send(fd, &d, 1, MSG_DONTWAIT);
    close(fd);
}

/* ------------------------------------------------------------------------ */
/* data path                                                                */
/* ------------------------------------------------------------------------ */

static inline uint32_t rd32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
static inline void wr32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

static void udp_account(stream_t *s, const uint8_t *b, int n, int64_t arrival)
{
    s->bytes += n;
    s->blocks++;
    s_t.t_progress = arrival;
    if (n < 12) return;
    uint32_t sec = rd32(b), usec = rd32(b + 4);
    uint64_t pc = (s_t.udp64 && n >= 16) ? (((uint64_t)rd32(b + 8) << 32) | rd32(b + 12)) : rd32(b + 8);

    if (pc >= s->packet_count + 1) {
        if (pc > s->packet_count + 1) s->cnt_error += (pc - 1) - s->packet_count;
        s->packet_count = pc;
    } else {
        s->outoforder++;
        if (s->cnt_error > 0) s->cnt_error--;
    }
    /* RFC 1889 jitter; the clock offset cancels out in the difference */
    int64_t transit = arrival - ((int64_t)sec * 1000000 + usec);
    if (s->have_transit) {
        int64_t d = transit - s->prev_transit_us;
        if (d < 0) d = -d;
        s->jitter += (d / 1e6 - s->jitter) / 16.0;
    }
    s->prev_transit_us = transit;
    s->have_transit = true;
}

static stream_t *udp_find(const struct sockaddr_in *a)
{
    for (int i = 0; i < s_t.nst; i++) {
        if (s_t.st[i].peer.sin_addr.s_addr == a->sin_addr.s_addr && s_t.st[i].peer.sin_port == a->sin_port)
            return &s_t.st[i];
    }
    return NULL;
}

static void udp_readable(void)
{
    for (int burst = 0; burst < 64; burst++) {
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int n = recvfrom(s_t.udp_fd, s_rxbuf, IPF_BUF_SIZE, 0, (struct sockaddr *)&from, &fl);
        if (n < 0) return;
        int64_t arrival = now_us();
        if (from.sin_addr.s_addr != s_t.peer_addr.s_addr) continue;   /* not our client */
        stream_t *s = udp_find(&from);
        if (n == 4) {
            /* stream hello: register (during setup) and reply; duplicates are re-acked */
            uint32_t msg;
            memcpy(&msg, s_rxbuf, 4);
            bool legacy = msg == LEGACY_UDP_CONNECT_MSG || msg == htonl(LEGACY_UDP_CONNECT_MSG);
            if (!legacy && msg != UDP_CONNECT_MSG && msg != htonl(UDP_CONNECT_MSG)) continue;
            bool is_new = false;
            if (!s && s_t.phase == PH_CREATE && s_t.nst < s_t.expect) {
                add_stream(-1, &from);
                s = &s_t.st[s_t.nst - 1];
                is_new = true;
            }
            if (s) {
                uint32_t reply = legacy ? LEGACY_UDP_CONNECT_REPLY : UDP_CONNECT_REPLY;
                if (sendto(s_t.udp_fd, &reply, 4, 0, (struct sockaddr *)&from, sizeof(from)) != 4) {
                    ESP_LOGW(TAG, "UDP hello reply failed: %d", errno);
                    if (is_new) s_t.nst--;             /* the client will retry or time out */
                    continue;
                }
                if (s_t.phase == PH_CREATE && s_t.nst == s_t.expect) {
                    if (now_us() - s_t.t_phase > SETUP_TIMEOUT_US) { test_cleanup(true, "stream setup timed out"); return; }
                    start_test();
                }
            }
            continue;
        }
        if (s && !s->sender && s_t.phase == PH_RUN) udp_account(s, s_rxbuf, n, arrival);
    }
}

static void tcp_readable(stream_t *s)
{
    int n = recv(s->fd, s_rxbuf, IPF_BUF_SIZE, 0);
    if (n > 0) {
        if (!s->sender) {
            s->bytes += n;
            s->blocks++;
            s_t.t_progress = now_us();
        }
    } else if (n == 0) {
        close(s->fd);                 /* client finished with this stream */
        s->fd = -1;
        if (s_t.phase == PH_CREATE) s_t.stream_err = true;
    } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
        close(s->fd);
        s->fd = -1;
        s_t.stream_err = true;
    }
}

/* -b pacing: a stream may send its next block once bytes_sent <= rate * elapsed
 * (the first block goes immediately, the second after one block time) */
static uint64_t allowed_bytes(int64_t now)
{
    if (!s_t.rate) return UINT64_MAX;
    int64_t el = now - s_t.t_start;
    if (el < 0) el = 0;
    return (uint64_t)((double)s_t.rate / 8.0 * el / 1e6);
}

/* internal RAM only: PSRAM (if present) must not hide internal exhaustion */
static bool heap_low(void) { return heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < TX_MIN_HEAP; }

/* returns true if the stack is congested (back off) */
static bool tcp_send(stream_t *s, int64_t now)
{
    if (s->fd < 0 || s->bytes > allowed_bytes(now)) return false;
    if (heap_low()) return true;
    int n = send(s->fd, s_txbuf, s_t.blksize, MSG_DONTWAIT);
    if (n > 0) {
        s->bytes += n;
        s->blocks++;
        s_t.t_txprog = now;
        return false;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOMEM)) return true;
    close(s->fd);
    s->fd = -1;
    s_t.stream_err = true;
    return false;
}

static bool udp_send(stream_t *s, int64_t now)
{
    for (int burst = 0; burst < 16; burst++) {
        if (s->bytes > allowed_bytes(now)) return false;
        if (heap_low()) return true;
        struct timeval tv;
        gettimeofday(&tv, NULL);
        uint64_t pc = s->packet_count + 1;
        wr32(s_txbuf, (uint32_t)tv.tv_sec);
        wr32(s_txbuf + 4, (uint32_t)tv.tv_usec);
        if (s_t.udp64) {
            wr32(s_txbuf + 8, (uint32_t)(pc >> 32));
            wr32(s_txbuf + 12, (uint32_t)pc);
        } else {
            wr32(s_txbuf + 8, (uint32_t)pc);
        }
        int n = sendto(s_t.udp_fd, s_txbuf, s_t.blksize, 0, (struct sockaddr *)&s->peer, sizeof(s->peer));
        if (n <= 0) return true;     /* ENOMEM / EAGAIN: Wi-Fi TX queue full */
        s->packet_count = pc;
        s->bytes += n;
        s->blocks++;
        s_t.t_txprog = now;     /* local progress only: a UDP send succeeds even if the peer is gone */
    }
    return false;
}

/* ------------------------------------------------------------------------ */
/* end of test                                                              */
/* ------------------------------------------------------------------------ */

/* pull in what lwIP already queued so the byte count matches what the client sent */
static void drain_receivers(void)
{
    int64_t dl = now_us() + DRAIN_US;
    bool more = true;
    while (more && now_us() < dl) {
        more = false;
        for (int i = 0; i < s_t.nst; i++) {
            stream_t *s = &s_t.st[i];
            if (s->sender || s->fd < 0) continue;
            int n = recv(s->fd, s_rxbuf, IPF_BUF_SIZE, MSG_DONTWAIT);
            if (n > 0) { s->bytes += n; s->blocks++; more = true; }
        }
        if (s_t.udp_fd >= 0) {
            struct sockaddr_in from;
            socklen_t fl = sizeof(from);
            int n = recvfrom(s_t.udp_fd, s_rxbuf, IPF_BUF_SIZE, MSG_DONTWAIT, (struct sockaddr *)&from, &fl);
            if (n > 4) {
                stream_t *s = udp_find(&from);
                if (s && !s->sender) udp_account(s, s_rxbuf, n, now_us());
                more = true;
            }
        }
    }
}

static uint64_t sub0(uint64_t a, uint64_t b) { return a > b ? a - b : 0; }

/* read the client's receive statistics for the streams we sent on */
/* finite, non-negative, below 2^53; absent optional values count as 0 */
static bool jnum(cJSON *o, const char *key, bool required, double *out)
{
    cJSON *v = cJSON_GetObjectItem(o, key);
    if (!v) { *out = 0; return !required; }
    if (!cJSON_IsNumber(v) || !isfinite(v->valuedouble) || v->valuedouble < 0 || v->valuedouble > 9.0e15) return false;
    *out = v->valuedouble;
    return true;
}

static bool integral(double v) { return floor(v) == v; }

/* the client must report each negotiated stream exactly once */
static bool parse_client_results(cJSON *cj)
{
    cJSON *arr = cJSON_GetObjectItem(cj, "streams");
    if (!cJSON_IsObject(cj) || !cJSON_IsArray(arr) || cJSON_GetArraySize(arr) != s_t.nst) return false;
    bool seen[IPF_MAX_STREAMS] = { 0 };
    cJSON *it;
    cJSON_ArrayForEach(it, arr) {
        double id, jit, err, pk, oerr, opk;
        if (!jnum(it, "id", true, &id) || !integral(id) || id > 1000) return false;
        int k = -1;
        for (int i = 0; i < s_t.nst; i++) if (s_t.st[i].id == (int)id) k = i;
        if (k < 0 || seen[k]) return false;                     /* unknown or duplicate id */
        seen[k] = true;
        stream_t *s = &s_t.st[k];
        /* fields upstream iperf3 requires of every stream; the omitted counters come as a pair */
        double bytes;
        bool has_oe = cJSON_GetObjectItem(it, "omitted_errors") != NULL;
        bool has_op = cJSON_GetObjectItem(it, "omitted_packets") != NULL;
        if (!jnum(it, "bytes", true, &bytes) || !cJSON_IsNumber(cJSON_GetObjectItem(it, "retransmits")) ||
            !jnum(it, "jitter", true, &jit) || jit > 60 || !jnum(it, "errors", true, &err) ||
            !jnum(it, "packets", true, &pk) || has_oe != has_op ||
            !jnum(it, "omitted_errors", false, &oerr) || !jnum(it, "omitted_packets", false, &opk) ||
            !integral(err) || !integral(pk) || !integral(oerr) || !integral(opk) ||
            err > pk || oerr > opk || opk > pk || oerr > err || err - oerr > pk - opk)
            return false;                                        /* malformed or impossible statistics */
        if (!s_t.udp) continue;
        if (s->sender) {                       /* client received: its loss/jitter */
            s->peer_valid = true;
            s->peer_jitter = jit;
            s->peer_errors = (uint64_t)(err - oerr);
            s->peer_packets = (uint64_t)(pk - opk);
        } else {                               /* client sent: its packet count reveals trailing loss */
            s->peer_sent_valid = true;
            s->peer_sent = (uint64_t)pk;
        }
    }
    return true;
}

static void finish_test(void)
{
    drain_receivers();
    s_t.t_end = now_us();
    for (int i = 0; i < s_t.nst; i++) {
        if (s_t.st[i].fd >= 0) { close(s_t.st[i].fd); s_t.st[i].fd = -1; }
    }
    if (s_t.udp_fd >= 0) { close(s_t.udp_fd); s_t.udp_fd = -1; }
    status_update(IPF_RESULTS);

    double secs = (s_t.t_end - s_t.t_meas) / 1e6;
    if (secs <= 0) secs = 1e-3;

    if (send_state(EXCHANGE_RESULTS) < 0) { test_cleanup(true, "control write failed"); return; }
    cJSON *cj = json_read(s_t.ctrl);
    bool cok = cj && parse_client_results(cj);
    cJSON_Delete(cj);
    if (!cok) { test_cleanup(true, "bad client results"); return; }
    /* packets the client sent after the last one we received were lost too: fold them into
     * the per-stream counters so our protocol reply, API and LCD agree */
    for (int i = 0; i < s_t.nst; i++) {
        stream_t *s = &s_t.st[i];
        if (s_t.udp && !s->sender && s->peer_sent_valid && s->peer_sent > s->packet_count) {
            s->cnt_error += s->peer_sent - s->packet_count;
            s->packet_count = s->peer_sent;
        }
    }

    iperf3_result_t r = { .valid = true, .udp = s_t.udp, .reverse = s_t.reverse, .bidir = s_t.bidir,
                          .streams = s_t.parallel, .secs = (float)secs };
    strlcpy(r.peer, s_t.peer, sizeof(r.peer));
    double rjit = 0, tjit = 0;
    int nrx = 0, ntx = 0;
    for (int i = 0; i < s_t.nst; i++) {
        stream_t *s = &s_t.st[i];
        uint64_t b = sub0(s->bytes, s->omit_bytes);
        if (s->sender) {
            r.tx_bytes += b;
            if (s_t.udp && s->peer_valid) {
                r.tx_lost += s->peer_errors;
                r.tx_packets += s->peer_packets;
                tjit += s->peer_jitter;
                ntx++;
            }
        } else {
            r.rx_bytes += b;
            if (s_t.udp) {
                r.rx_lost += sub0(s->cnt_error, s->omit_errors);
                r.rx_packets += sub0(s->packet_count, s->omit_packets);
                rjit += s->jitter;
                nrx++;
            }
        }
    }
    r.rx_mbps = r.rx_bytes * 8 / secs / 1e6;
    r.tx_mbps = r.tx_bytes * 8 / secs / 1e6;
    r.rx_jitter_ms = nrx ? rjit / nrx * 1000.0 : 0;
    int nsend = 0;
    for (int i = 0; i < s_t.nst; i++) nsend += s_t.st[i].sender;
    r.tx_stats = ntx > 0 && ntx == nsend;      /* only when every sending stream was reported */
    r.tx_jitter_ms = ntx ? tjit / ntx * 1000.0 : 0;

    float cpu = metrics_cpu_avg();
    cJSON *j = cJSON_CreateObject();
    cJSON_AddNumberToObject(j, "cpu_util_total", cpu);
    cJSON_AddNumberToObject(j, "cpu_util_user", cpu);
    cJSON_AddNumberToObject(j, "cpu_util_system", 0);
    /* -1: we were only a receiver; 0: we sent but have no retransmit info */
    cJSON_AddNumberToObject(j, "sender_has_retransmits", (s_t.reverse || s_t.bidir) ? 0 : -1);
    if (s_t.server_output) {
        char txt[320];
        int o = snprintf(txt, sizeof(txt), "W-Beacon iperf3 server: %s %s, %d stream(s), %.2f s\n",
                         s_t.udp ? "UDP" : "TCP", s_t.bidir ? "bidir" : (s_t.reverse ? "reverse" : "normal"),
                         s_t.parallel, secs);
        if (r.rx_bytes && o < (int)sizeof(txt))
            o += snprintf(txt + o, sizeof(txt) - o, "  RX %.2f MBytes  %.2f Mbits/sec\n", r.rx_bytes / 1048576.0, r.rx_mbps);
        if (r.tx_bytes && o < (int)sizeof(txt))
            o += snprintf(txt + o, sizeof(txt) - o, "  TX %.2f MBytes  %.2f Mbits/sec\n", r.tx_bytes / 1048576.0, r.tx_mbps);
        if (s_t.udp && r.rx_packets && o < (int)sizeof(txt))
            snprintf(txt + o, sizeof(txt) - o, "  RX jitter %.3f ms, lost %llu/%llu\n", r.rx_jitter_ms,
                     (unsigned long long)r.rx_lost, (unsigned long long)r.rx_packets);
        cJSON_AddStringToObject(j, "server_output_text", txt);
    }
    cJSON *arr = cJSON_AddArrayToObject(j, "streams");
    for (int i = 0; i < s_t.nst && arr; i++) {
        stream_t *s = &s_t.st[i];
        cJSON *o = cJSON_CreateObject();
        if (!o) break;
        uint64_t oerr = s->omit_errors < s->cnt_error ? s->omit_errors : s->cnt_error;
        cJSON_AddNumberToObject(o, "id", s->id);
        cJSON_AddNumberToObject(o, "bytes", (double)sub0(s->bytes, s->omit_bytes));
        cJSON_AddNumberToObject(o, "retransmits", -1);   /* no TCP_INFO */
        cJSON_AddNumberToObject(o, "jitter", s->sender ? 0 : s->jitter);
        cJSON_AddNumberToObject(o, "errors", (double)s->cnt_error);
        cJSON_AddNumberToObject(o, "omitted_errors", (double)oerr);
        cJSON_AddNumberToObject(o, "packets", (double)s->packet_count);
        cJSON_AddNumberToObject(o, "omitted_packets", (double)s->omit_packets);
        cJSON_AddNumberToObject(o, "start_time", 0);
        cJSON_AddNumberToObject(o, "end_time", secs);
        cJSON_AddItemToArray(arr, o);
    }
    int wr = arr ? json_write(s_t.ctrl, j) : -1;
    cJSON_Delete(j);
    if (wr < 0 || send_state(DISPLAY_RESULTS) < 0) { test_cleanup(true, "sending results failed"); return; }

    int8_t st = 0;
    /* iperf3 clients always finish with IPERF_DONE; a close or silence means it rejected our results */
    bool got = read_full(s_t.ctrl, &st, 1, now_us() + 3000000) == 0;
    bool failed = s_t.stream_err || !got || st != IPERF_DONE;
    ESP_LOGI(TAG, "test done: rx %.2f Mbps, tx %.2f Mbps, %.1f s%s", r.rx_mbps, r.tx_mbps, secs,
             failed ? " (stream error)" : "");
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (failed) {
        s_status.tests_failed++;               /* keep the previous good result */
    } else {
        s_status.last = r;
        s_status.tests_done++;
    }
    xSemaphoreGive(s_lock);
    test_cleanup(false, NULL);
}

static void handle_ctrl(void)
{
    int8_t st;
    int n = recv(s_t.ctrl, &st, 1, MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
    if (n <= 0) { test_cleanup(true, "control connection closed"); return; }
    switch (st) {
    case TEST_END:
        if (s_t.phase == PH_RUN) finish_test();
        else test_cleanup(true, "TEST_END before start");
        break;
    case CLIENT_TERMINATE:
        test_cleanup(true, "client terminated");
        break;
    default:
        test_cleanup(true, "unexpected control message");
        break;
    }
}

/* ------------------------------------------------------------------------ */
/* main loop                                                                */
/* ------------------------------------------------------------------------ */

static void listener_close(void)
{
    test_cleanup(false, NULL);
    if (s_listen >= 0) close(s_listen);
    s_listen = -1;
    status_update(IPF_OFF);
}

static void listener_open(uint16_t port)
{
    s_listen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s_listen < 0) return;
    int one = 1;
    setsockopt(s_listen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(s_listen, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(s_listen, 4) < 0) {
        ESP_LOGE(TAG, "cannot listen on port %u: %d", port, errno);
        close(s_listen);
        s_listen = -1;
        return;
    }
    s_port = port;
    ESP_LOGI(TAG, "iperf3 server listening on port %u", port);
    status_update(IPF_IDLE);
}

/* deadlines checked every iteration, whatever select() returned */
static bool check_timeouts(int64_t now)
{
    if (s_t.phase == PH_CREATE && now - s_t.t_phase > SETUP_TIMEOUT_US) {
        test_cleanup(true, "stream setup timed out");
        return true;
    }
    if (s_t.phase == PH_CREATE && s_t.stream_err) {
        test_cleanup(true, "data stream closed during setup");
        return true;
    }
    if (s_t.phase == PH_RUN) {
        int64_t limit = s_t.duration > 0 ? ((int64_t)s_t.duration + s_t.omit + 15) * 1000000 : MAX_TEST_US;
        if (now - s_t.t_start > limit) { test_cleanup(true, "test overran its duration"); return true; }
        /* progress = data received, or TCP data accepted by a live connection. A test where we only
         * send UDP has no such signal; the station check and control keepalive cover it. */
        /* each active direction must make progress; low -b rates legitimately pause longer
         * (receive: the client's block size; transmit: our write size) */
        bool rx = false, tx = false;
        for (int i = 0; i < s_t.nst; i++) { if (s_t.st[i].sender) tx = true; else rx = true; }
        int64_t idle_rx = IDLE_TIMEOUT_US, idle_tx = IDLE_TIMEOUT_US;
        if (s_t.rate) {
            /* a bursting client sends N blocks at once, then is legitimately idle for N block times */
            int64_t brx = 3 * (int64_t)((double)s_t.client_len * s_t.client_burst * 8e6 / s_t.rate);
            int64_t btx = 3 * (int64_t)((double)s_t.blksize * 8e6 / s_t.rate);
            if (brx > idle_rx) idle_rx = brx;
            if (btx > idle_tx) idle_tx = btx;
        }
        if (rx && now - s_t.t_progress > idle_rx) { test_cleanup(true, "no data received"); return true; }
        if (tx && now - s_t.t_txprog > idle_tx) { test_cleanup(true, "unable to transmit"); return true; }
    }
    /* association check by MAC (resolved at setup); unknown -> rely on control keepalive */
    if (s_t.phase != PH_IDLE && s_t.have_mac && now - s_t.t_station > 1000000) {
        s_t.t_station = now;
        if (wifi_ap_is_associated(s_t.peer_mac) == 0) {
            test_cleanup(true, "client left the AP");
            return true;
        }
    }
    return false;
}

static void iperf3_task(void *arg)
{
    int64_t last_yield = now_us();
    int sel_errors = 0;

    for (;;) {
        /* apply enable/port changes */
        uint32_t want = s_want;
        bool want_en = want >> 16;
        uint16_t want_port = want & 0xFFFF;
        if (s_listen >= 0 && (!want_en || want_port != s_port)) listener_close();
        if (s_listen < 0) {
            if (!want_en) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
            listener_open(want_port);
            if (s_listen < 0) { vTaskDelay(pdMS_TO_TICKS(2000)); continue; }
        }

        int64_t now = now_us();
        fd_set rfds, wfds;
        FD_ZERO(&rfds);
        FD_ZERO(&wfds);
        int maxfd = s_listen;
        FD_SET(s_listen, &rfds);
        int64_t timeout_us = 100000;

        if (s_t.ctrl >= 0) { FD_SET(s_t.ctrl, &rfds); if (s_t.ctrl > maxfd) maxfd = s_t.ctrl; }
        if (s_t.udp_fd >= 0) { FD_SET(s_t.udp_fd, &rfds); if (s_t.udp_fd > maxfd) maxfd = s_t.udp_fd; }
        for (int i = 0; i < s_t.nst; i++) {
            stream_t *s = &s_t.st[i];
            if (s->fd < 0) continue;
            FD_SET(s->fd, &rfds);
            if (s->fd > maxfd) maxfd = s->fd;
        }
        if (s_t.phase == PH_RUN) {
            uint64_t allow = allowed_bytes(now);
            for (int i = 0; i < s_t.nst; i++) {
                stream_t *s = &s_t.st[i];
                if (!s->sender) continue;
                if (s->bytes <= allow) {
                    if (s->udp) timeout_us = 0;
                    else if (s->fd >= 0) FD_SET(s->fd, &wfds);
                } else if (s_t.rate) {
                    /* time until this stream may send one more block */
                    int64_t due = s_t.t_start + (int64_t)((double)s->bytes * 8e6 / s_t.rate);
                    int64_t wait = due - now;
                    if (wait < 1000) wait = 1000;
                    if (wait < timeout_us) timeout_us = wait;
                }
            }
        }

        struct timeval tv = { .tv_sec = 0, .tv_usec = (long)timeout_us };
        int r = select(maxfd + 1, &rfds, &wfds, NULL, &tv);
        if (r < 0) {
            if (++sel_errors % 100 == 1) ESP_LOGW(TAG, "select failed: %d", errno);
            if (sel_errors > 1000) { listener_close(); sel_errors = 0; }   /* recreate everything */
            FD_ZERO(&rfds);
            FD_ZERO(&wfds);
            r = 0;
            vTaskDelay(1);
        } else {
            sel_errors = 0;
        }

        if (r > 0 && s_t.ctrl >= 0 && FD_ISSET(s_t.ctrl, &rfds)) {
            handle_ctrl();
            if (s_t.phase == PH_IDLE) continue;            /* torn down or finished */
        }
        /* existing streams first, so an EOF is seen before the final stream starts the test */
        if (s_t.phase != PH_IDLE) {
            for (int i = 0; i < s_t.nst; i++) {
                stream_t *s = &s_t.st[i];
                if (r > 0 && s->fd >= 0 && FD_ISSET(s->fd, &rfds)) tcp_readable(s);
            }
            if (r > 0 && s_t.udp_fd >= 0 && FD_ISSET(s_t.udp_fd, &rfds)) udp_readable();
        }
        if (s_t.phase == PH_CREATE && s_t.stream_err) { test_cleanup(true, "data stream closed during setup"); continue; }
        if (r > 0 && s_listen >= 0 && FD_ISSET(s_listen, &rfds)) handle_accept();

        now = now_us();                 /* the test may have started during this iteration */
        if (s_t.phase == PH_RUN) {
            bool backoff = false;
            for (int i = 0; i < s_t.nst; i++) {
                stream_t *s = &s_t.st[i];
                if (!s->sender) continue;
                if (s->udp) backoff |= udp_send(s, now);
                else if (s->fd >= 0 && FD_ISSET(s->fd, &wfds)) backoff |= tcp_send(s, now);
            }
            if (s_t.omitting && now - s_t.t_start >= (int64_t)s_t.omit * 1000000) {
                for (int i = 0; i < s_t.nst; i++) {
                    stream_t *s = &s_t.st[i];
                    s->omit_bytes = s->bytes;
                    s->omit_packets = s->packet_count;
                    s->omit_errors = s->cnt_error;
                    s->jitter = 0;
                    s->have_transit = false;
                }
                s_t.t_meas = now;
                s_t.omitting = false;
            }
            status_sample(now);
            if (backoff) { vTaskDelay(1); last_yield = now_us(); }
        }
        if (check_timeouts(now)) continue;

        /* never starve lower priority tasks (UI, IDLE) during unlimited sends */
        if (now - last_yield > 20000) {
            vTaskDelay(1);
            last_yield = now_us();
        }
    }
}

void iperf3_configure(bool enable, uint16_t port)
{
    if (!s_lock) return;
    s_want = ((uint32_t)(enable ? 1 : 0) << 16) | port;
}

void iperf3_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    /* data buffers in internal RAM (every byte is copied through them, PSRAM is much
     * slower for that); PSRAM only as fallback. Without PSRAM limit the stream count. */
    bool psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0;
    s_rxbuf = heap_caps_malloc(IPF_BUF_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    s_txbuf = heap_caps_malloc(IPF_BUF_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_rxbuf && psram) s_rxbuf = heap_caps_malloc(IPF_BUF_SIZE, MALLOC_CAP_SPIRAM);
    if (!s_txbuf && psram) s_txbuf = heap_caps_malloc(IPF_BUF_SIZE, MALLOC_CAP_SPIRAM);
    if (!s_lock || !s_rxbuf || !s_txbuf) {      /* keep booting without iperf: the console must start */
        ESP_LOGE(TAG, "out of memory: iperf3 server disabled");
        free(s_rxbuf);
        free(s_txbuf);
        s_rxbuf = s_txbuf = NULL;
        if (s_lock) { vSemaphoreDelete(s_lock); s_lock = NULL; }
        return;
    }
    if (!psram) s_max_streams = MAX_STREAMS_NO_PSRAM;
    for (int i = 0; i < IPF_BUF_SIZE; i++) s_txbuf[i] = "0123456789"[i % 10];
    memset(&s_t, 0, sizeof(s_t));
    s_t.ctrl = s_t.udp_fd = -1;
    s_status.state = IPF_OFF;
    if (xTaskCreatePinnedToCore(iperf3_task, "iperf3", 8192, NULL, 5, NULL, 1) != pdPASS) {
        ESP_LOGE(TAG, "cannot start iperf3 task: server disabled");
        free(s_rxbuf);
        free(s_txbuf);
        s_rxbuf = s_txbuf = NULL;
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
    }
}
