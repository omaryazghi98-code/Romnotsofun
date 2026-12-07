#include "notify.h"
#include "startup_log.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

#ifdef RNSF_PS5
typedef struct notify_request {
    char unused[45];
    char message[3075];
} notify_request_t;

extern int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);
#endif

int rnsf_lan_ipv4(char *buffer, size_t capacity)
{
    struct ifaddrs *interfaces = NULL;
    struct ifaddrs *entry;
    int found = -1;

    if (buffer == NULL || capacity == 0) {
        return -1;
    }
    buffer[0] = '\0';

    if (getifaddrs(&interfaces) != 0) {
        return -1;
    }

    for (entry = interfaces; entry != NULL; entry = entry->ifa_next) {
        struct sockaddr_in *address;

        if (entry->ifa_addr == NULL || entry->ifa_addr->sa_family != AF_INET) {
            continue;
        }
        address = (struct sockaddr_in *)(void *)entry->ifa_addr;
        if (address->sin_addr.s_addr == htonl(INADDR_LOOPBACK) ||
            address->sin_addr.s_addr == 0) {
            continue;
        }
        if (inet_ntop(AF_INET, &address->sin_addr, buffer,
                      (socklen_t)capacity) != NULL) {
            found = 0;
            break;
        }
    }

    freeifaddrs(interfaces);
    return found;
}

void rnsf_notify(const char *format, ...)
{
    char message[512];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(message, sizeof(message), format, arguments);
    va_end(arguments);

    rnsf_startup_log("notification: %s", message);

#ifdef RNSF_PS5
    {
        notify_request_t request;

        memset(&request, 0, sizeof(request));
        snprintf(request.message, sizeof(request.message), "%s", message);
        (void)sceKernelSendNotificationRequest(0, &request, sizeof(request), 0);
    }
#endif
}
