#include <string.h>
#include <stdlib.h>
#include "web.h"
#include "metrics.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"

#define TAG "web"

extern const char index_html_start[] asm("_binary_web_index_html_start");
extern const char index_html_end[]   asm("_binary_web_index_html_end");

static esp_err_t send_json(httpd_req_t *req, cJSON *j)
{
    if (!j) return httpd_resp_send_500(req);
    char *s = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    if (!s) return httpd_resp_send_500(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    esp_err_t r = httpd_resp_sendstr(req, s);
    cJSON_free(s);
    return r;
}

/* IPv4 address of the requesting client (handles IPv4-mapped IPv6 sockets) */
static uint32_t peer_ip(httpd_req_t *req)
{
    int fd = httpd_req_to_sockfd(req);
    struct sockaddr_storage ss;
    socklen_t sl = sizeof(ss);
    if (getpeername(fd, (struct sockaddr *)&ss, &sl) < 0) return 0;
    if (ss.ss_family == AF_INET) return ((struct sockaddr_in *)&ss)->sin_addr.s_addr;
#if LWIP_IPV6
    if (ss.ss_family == AF_INET6) {
        struct sockaddr_in6 *a6 = (struct sockaddr_in6 *)&ss;
        uint32_t v;
        memcpy(&v, &a6->sin6_addr.s6_addr[12], 4);
        return v;
    }
#endif
    return 0;
}

static esp_err_t h_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, index_html_start, index_html_end - index_html_start - 1);
}

static esp_err_t h_status(httpd_req_t *req)  { return send_json(req, metrics_json_status()); }
static esp_err_t h_clients(httpd_req_t *req) { return send_json(req, metrics_json_clients()); }
static esp_err_t h_events(httpd_req_t *req)  { return send_json(req, metrics_json_events()); }
static esp_err_t h_device(httpd_req_t *req)  { return send_json(req, metrics_json_device()); }
static esp_err_t h_iperf(httpd_req_t *req)   { return send_json(req, metrics_json_iperf()); }

static esp_err_t h_self(httpd_req_t *req)
{
    uint32_t ip = peer_ip(req);
    cJSON *j = cJSON_CreateObject();
    struct in_addr a = { .s_addr = ip };
    char ips[16];
    inet_ntoa_r(a, ips, sizeof(ips));
    cJSON_AddStringToObject(j, "your_ip", ips);
    cJSON *c = metrics_json_client_by_ip(ip);
    if (c) cJSON_AddItemToObject(j, "client", c);
    else cJSON_AddNullToObject(j, "client");
    return send_json(req, j);
}

static esp_err_t h_metrics(httpd_req_t *req)
{
    char *s = metrics_prometheus();
    if (!s) return httpd_resp_send_500(req);
    httpd_resp_set_type(req, "text/plain; version=0.0.4");
    esp_err_t r = httpd_resp_sendstr(req, s);
    free(s);
    return r;
}

void web_start(void)
{
    httpd_handle_t srv = NULL;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_open_sockets = 5;
    cfg.max_uri_handlers = 12;
    cfg.lru_purge_enable = true;
    cfg.stack_size = 6144;
    cfg.core_id = 0;
    if (httpd_start(&srv, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "httpd start failed");
        return;
    }
    const httpd_uri_t uris[] = {
        { .uri = "/",            .method = HTTP_GET, .handler = h_index },
        { .uri = "/api/status",  .method = HTTP_GET, .handler = h_status },
        { .uri = "/api/clients", .method = HTTP_GET, .handler = h_clients },
        { .uri = "/api/self",    .method = HTTP_GET, .handler = h_self },
        { .uri = "/api/events",  .method = HTTP_GET, .handler = h_events },
        { .uri = "/api/device",  .method = HTTP_GET, .handler = h_device },
        { .uri = "/api/iperf",   .method = HTTP_GET, .handler = h_iperf },
        { .uri = "/metrics",     .method = HTTP_GET, .handler = h_metrics },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) httpd_register_uri_handler(srv, &uris[i]);
    ESP_LOGI(TAG, "HTTP server started");
}
