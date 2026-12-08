#ifndef LWIP_HOOKS_H
#define LWIP_HOOKS_H
#include "lwip/ip4_addr.h"
struct netif;
/* source based routing (ip.c): a reply from the LAN address leaves through the LAN even when LTE is the default route */
struct netif *roboos_route_src(const ip4_addr_t *src, const ip4_addr_t *dest);
#endif
