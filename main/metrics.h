#pragma once
#include <stdint.h>
#include "cJSON.h"

typedef struct {
    float    cpu[2];        /* % per core */
    float    temp_c;
    uint32_t heap_free, heap_min, heap_largest;   /* internal RAM */
    uint32_t psram_free, psram_total;              /* 0 if no PSRAM */
    uint32_t uptime_s;
} wb_sys_t;

void  metrics_init(void);
void  metrics_get(wb_sys_t *out);
float metrics_cpu_avg(void);
const char *metrics_reset_reason(void);

/* JSON documents (caller frees with cJSON_Delete) */
cJSON *metrics_json_status(void);       /* everything */
cJSON *metrics_json_device(void);
cJSON *metrics_json_ap(void);
cJSON *metrics_json_clients(void);
cJSON *metrics_json_events(void);
cJSON *metrics_json_iperf(void);
cJSON *metrics_json_client_by_ip(uint32_t ip);  /* NULL if not an AP client */

/* Prometheus text exposition; caller frees with free() */
char *metrics_prometheus(void);
