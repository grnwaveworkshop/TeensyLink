// CaptiveDns - while the access point is up, a DNS server (UDP port 53) that answers every name
// with the access point's own address (192.168.4.1). A phone that joins the access point gets that
// server from its DHCP (CONFIG_LWIP_DHCPS_ADD_DNS), looks up its maker's "am I online?" page, lands
// on the module, and WebApi redirects it to the module's page: the phone opens it by itself.
// With the access point down it answers nothing.

#ifndef CAPTIVE_DNS_H
#define CAPTIVE_DNS_H

#include "esp_err.h"

esp_err_t Dns_Start(void);

#endif // CAPTIVE_DNS_H
