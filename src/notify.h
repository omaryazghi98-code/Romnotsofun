#ifndef ROMNOTSOFUN_NOTIFY_H
#define ROMNOTSOFUN_NOTIFY_H

#include <stddef.h>

int rnsf_lan_ipv4(char *buffer, size_t capacity);
void rnsf_notify(const char *format, ...);

#endif
