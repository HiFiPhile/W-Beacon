#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

/*
 * Minimal DHCP server for the SoftAP (replaces the ESP-IDF one, which always
 * advertises the AP as DNS server). Offers only: subnet mask, lease time,
 * server id and, if enabled, the AP as router. Never a DNS server.
 */

typedef void (*wb_dhcps_lease_cb_t)(const uint8_t mac[6], uint32_t ip, const char *hostname);

esp_err_t wb_dhcps_start(wb_dhcps_lease_cb_t cb);
/* (Re)configure server address (lwIP byte order, /24) and router option. Clears
 * leases when the subnet changes. */
void wb_dhcps_configure(uint32_t server_ip, bool offer_router);
/* IP leased to mac (lwIP byte order); false if none */
bool wb_dhcps_lookup(const uint8_t mac[6], uint32_t *ip);
