#pragma once
#include <stddef.h>

/* `webd tls`: HTTPS on :443 in front of webd on 127.0.0.1:80 (tls.c).
 * etc = the config directory for webd_tls.{key,crt,san}. Never returns
 * unless it can't start (then 1). */
int tls_main(const char *etc);

/* wlan0's IPv4 address as text, "-" if it has none (webd.c). */
void wlan_ip(char *out, size_t n);
