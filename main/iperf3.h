#pragma once
#include <stdint.h>
#include <stdbool.h>

typedef enum { IPF_OFF = 0, IPF_IDLE, IPF_SETUP, IPF_RUNNING, IPF_RESULTS } iperf3_state_t;

typedef struct {
    bool     valid;
    char     peer[16];
    bool     udp, reverse, bidir;
    int      streams;            /* -P value */
    float    secs;
    uint64_t rx_bytes, tx_bytes; /* from the beacon's point of view */
    float    rx_mbps, tx_mbps;
    /* UDP: statistics of the receiving side of each direction */
    float    rx_jitter_ms;       /* beacon received (normal / bidir) */
    uint64_t rx_lost, rx_packets;
    bool     tx_stats;           /* client reported its receive stats (reverse / bidir) */
    float    tx_jitter_ms;
    uint64_t tx_lost, tx_packets;
} iperf3_result_t;

typedef struct {
    iperf3_state_t state;
    uint16_t port;
    char     peer[16];
    bool     udp, reverse, bidir;
    int      streams;
    int      duration_s;
    float    elapsed_s;
    float    rx_mbps, tx_mbps;   /* live rate, last ~0.5 s */
    uint64_t rx_bytes, tx_bytes;
    uint32_t tests_done;
    uint32_t tests_failed;
    iperf3_result_t last;
} iperf3_status_t;

void iperf3_init(void);
/* Enable/disable the server or change port; takes effect within ~100 ms when idle,
 * or after the current test step otherwise. */
void iperf3_configure(bool enable, uint16_t port);
void iperf3_get_status(iperf3_status_t *out);
const char *iperf3_state_name(iperf3_state_t s);
