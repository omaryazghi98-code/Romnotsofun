#include "singleton.h"
#include "startup_log.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define RNSF_LOCAL_RESPONSE_CAPACITY 4096
#define RNSF_LEGACY_WAIT_ATTEMPTS 40

static int send_request(int fd, const char *request, size_t length)
{
    size_t sent = 0;
    while (sent < length) {
        ssize_t result = send(fd, request + sent, length - sent, 0);
        if (result < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (result == 0) return -1;
        sent += (size_t)result;
    }
    return 0;
}

static int local_request(unsigned short port, const char *method,
                         const char *path, char *response, size_t capacity)
{
    int socket_fd;
    struct sockaddr_in address;
    struct timeval timeout;
    char request[512];
    size_t used = 0;
    int status = -1;
    int written;

    socket_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (socket_fd < 0) return -1;

    timeout.tv_sec = 1;
    timeout.tv_usec = 0;
    (void)setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    (void)setsockopt(socket_fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(socket_fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
        close(socket_fd);
        return -1;
    }

    written = snprintf(request, sizeof(request),
                       "%s %s HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                       "Connection: close\r\nContent-Length: 0\r\n\r\n",
                       method, path);
    if (written <= 0 || (size_t)written >= sizeof(request) ||
        send_request(socket_fd, request, (size_t)written) != 0) {
        close(socket_fd);
        return -1;
    }

    while (used + 1 < capacity) {
        ssize_t count = recv(socket_fd, response + used, capacity - used - 1, 0);
        if (count < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (count == 0) break;
        used += (size_t)count;
    }
    response[used] = '\0';
    close(socket_fd);

    if (used >= 12 && strncmp(response, "HTTP/1.", 7) == 0)
        status = atoi(response + 9);
    return status;
}

static int wait_for_port_release(unsigned short port)
{
    struct timespec pause_time;
    char response[RNSF_LOCAL_RESPONSE_CAPACITY];
    pause_time.tv_sec = 0;
    pause_time.tv_nsec = 100000000L;

    for (int attempt = 0; attempt < 60; attempt++) {
        int status = local_request(port, "GET", "/api/health",
                                   response, sizeof(response));
        if (status < 0) return 0;
        (void)nanosleep(&pause_time, NULL);
    }
    return -1;
}

static int wait_for_legacy_release(unsigned short port)
{
    struct timespec pause_time;
    char response[RNSF_LOCAL_RESPONSE_CAPACITY];
    pause_time.tv_sec = 0;
    pause_time.tv_nsec = 500000000L;

    /*
     * A pre-handover build cannot ask its HTTP server to stop. Give the user a
     * short window to unload that payload by hand; if it disappears we can bind
     * the port without making them resend this ELF.
     */
    for (int attempt = 0; attempt < RNSF_LEGACY_WAIT_ATTEMPTS; attempt++) {
        if (local_request(port, "GET", "/api/health",
                          response, sizeof(response)) < 0) {
            return 0;
        }
        (void)nanosleep(&pause_time, NULL);
    }
    return -1;
}

int rnsf_singleton_prepare(unsigned short port)
{
    char response[RNSF_LOCAL_RESPONSE_CAPACITY];
    int status = local_request(port, "GET", "/api/health",
                               response, sizeof(response));

    if (status == 200 && strstr(response, "\"name\":\"RomNotSoFun\"") != NULL) {
        rnsf_startup_log("an existing RomNotSoFun instance is answering on port %u; requesting handover",
                         (unsigned int)port);
        status = local_request(port, "POST", "/api/replace",
                               response, sizeof(response));

        if (status == 202) {
            if (wait_for_port_release(port) == 0) {
                rnsf_startup_log("the previous instance released port %u", (unsigned int)port);
                return 0;
            }
            rnsf_startup_log("the existing instance accepted handover but did not release port %u; refusing to start a duplicate",
                             (unsigned int)port);
            return -1;
        }

        if (status == 404) {
            rnsf_startup_log("the running RomNotSoFun predates safe handover; waiting up to 20 seconds for it to be unloaded");
            if (wait_for_legacy_release(port) == 0) {
                rnsf_startup_log("the pre-handover instance is gone; continuing startup");
                return 0;
            }
            rnsf_startup_log("the pre-handover instance is still running; fully restart the PS5 or unload the old payload, then send this ELF again");
            return -1;
        }

        if (status == 409) {
            rnsf_startup_log("downloads are active in the existing instance; finish or cancel them before updating");
            return -1;
        }

        if (status < 0) {
            /*
             * Health answered but the handover request did not. The old
             * process may have crashed while shutting down; wait for the
             * listener to disappear instead of leaving the port dead.
             */
            rnsf_startup_log("the existing instance did not answer the handover request; waiting for port %u to be released",
                             (unsigned int)port);
            if (wait_for_port_release(port) == 0) {
                rnsf_startup_log("port %u is free; continuing startup", (unsigned int)port);
                return 0;
            }
            rnsf_startup_log("the existing instance still owns port %u; refusing to start a duplicate",
                             (unsigned int)port);
            return -1;
        }

        rnsf_startup_log("the existing RomNotSoFun instance did not hand over (HTTP %d); refusing to start a duplicate",
                         status);
        return -1;
    }

    if (status >= 0) {
        rnsf_startup_log("port %u answered HTTP %d but is not a RomNotSoFun instance; refusing to start a duplicate",
                         (unsigned int)port, status);
        return -1;
    }

    rnsf_startup_log("no existing RomNotSoFun instance answered on port %u; continuing startup",
                     (unsigned int)port);
    return 0;
}
