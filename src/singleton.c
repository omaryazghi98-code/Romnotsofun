#include "singleton.h"
#include "notify.h"
#include "startup_log.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define RNSF_LOCAL_RESPONSE_CAPACITY 4096
#define RNSF_PROBE_CONNECT_TIMEOUT_MS 750
#define RNSF_PROBE_READ_TIMEOUT_SECONDS 1
#define RNSF_BIND_WAIT_ATTEMPTS 80
#define RNSF_BIND_WAIT_NANOSECONDS 250000000L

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

/*
 * Connect to loopback without ever blocking. On some firmware/loader
 * combinations a blocking connect() to 127.0.0.1 waits for a full SYN
 * timeout when nothing is listening, which would keep the payload alive
 * before it ever reaches bind().
 */
static int connect_loopback(unsigned short port)
{
    int fd;
    int flags;
    int result;
    struct sockaddr_in address;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        close(fd);
        return -1;
    }

    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    result = connect(fd, (struct sockaddr *)&address, sizeof(address));
    if (result != 0) {
        if (errno != EINPROGRESS && errno != EWOULDBLOCK && errno != EINTR) {
            close(fd);
            return -1;
        }

        struct pollfd descriptor;
        int poll_result;
        int socket_error = 0;
        socklen_t error_length = sizeof(socket_error);

        descriptor.fd = fd;
        descriptor.events = POLLOUT;
        descriptor.revents = 0;
        poll_result = poll(&descriptor, 1, RNSF_PROBE_CONNECT_TIMEOUT_MS);
        if (poll_result <= 0) {
            close(fd);
            return -1;
        }
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &socket_error, &error_length) != 0 ||
            socket_error != 0) {
            close(fd);
            return -1;
        }
    }

    if (fcntl(fd, F_SETFL, flags) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int local_request(unsigned short port, const char *method,
                         const char *path, char *response, size_t capacity)
{
    int socket_fd;
    struct timeval timeout;
    char request[512];
    size_t used = 0;
    int status = -1;
    int written;

    socket_fd = connect_loopback(port);
    if (socket_fd < 0) return -1;

    timeout.tv_sec = RNSF_PROBE_READ_TIMEOUT_SECONDS;
    timeout.tv_usec = 0;
    (void)setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    (void)setsockopt(socket_fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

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

static int bind_any(int fd, unsigned short port)
{
    struct sockaddr_in address;

    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(port);
    return bind(fd, (struct sockaddr *)&address, sizeof(address));
}

static int inspect_listener(unsigned short port)
{
    char response[RNSF_LOCAL_RESPONSE_CAPACITY];
    int status;

    status = local_request(port, "GET", "/api/health", response, sizeof(response));

    if (status == 200 && strstr(response, "\"name\":\"RomNotSoFun\"") != NULL) {
        int replace = local_request(port, "POST", "/api/replace",
                                    response, sizeof(response));

        if (replace == 202) {
            rnsf_startup_log("the running RomNotSoFun accepted handover; waiting for it to release port %u",
                             (unsigned int)port);
            rnsf_notify("RomNotSoFun: taking over from the previous version");
            return 1;
        }
        if (replace == 404) {
            rnsf_startup_log("the running RomNotSoFun predates safe handover; unload the old payload or fully restart the PS5 (waiting up to 20 seconds for port %u)",
                             (unsigned int)port);
            rnsf_notify("RomNotSoFun: unload the old payload; waiting for port 7070");
            return 1;
        }
        if (replace == 409) {
            rnsf_startup_log("the running instance has active downloads; finish or cancel them, then send this ELF again");
            rnsf_notify("RomNotSoFun: downloads are active in the old instance");
            return -1;
        }
        if (replace >= 0) {
            rnsf_startup_log("the running RomNotSoFun did not hand over (HTTP %d); refusing to start a duplicate",
                             replace);
            rnsf_notify("RomNotSoFun: the old instance did not hand over (HTTP %d)", replace);
            return -1;
        }
        rnsf_startup_log("the running RomNotSoFun did not answer the handover request; waiting for port %u to disappear",
                         (unsigned int)port);
        rnsf_notify("RomNotSoFun: port 7070 is not answering; waiting 20s");
        return 1;
    }

    if (status < 0) {
        rnsf_startup_log("the listener on port %u did not answer a health check; waiting for it to disappear",
                         (unsigned int)port);
        rnsf_notify("RomNotSoFun: port 7070 is not answering; waiting 20s");
        return 1;
    }

    rnsf_startup_log("port %u is owned by another service (HTTP %d); refusing to start a duplicate",
                     (unsigned int)port, status);
    rnsf_notify("RomNotSoFun: port 7070 is used by another service");
    return -1;
}

int rnsf_singleton_bind(int fd, unsigned short port)
{
    int inspected = 0;

    for (int attempt = 0; attempt < RNSF_BIND_WAIT_ATTEMPTS; attempt++) {
        int bind_error;

        if (bind_any(fd, port) == 0) {
            rnsf_startup_log("bound port %u", (unsigned int)port);
            return 0;
        }

        bind_error = errno;
        if (bind_error != EADDRINUSE) {
            rnsf_startup_log("could not bind port %u: %s",
                             (unsigned int)port, strerror(bind_error));
            rnsf_notify("RomNotSoFun: could not bind port %u (%s)",
                        (unsigned int)port, strerror(bind_error));
            errno = bind_error;
            return -1;
        }

        if (!inspected) {
            int verdict;
            inspected = 1;
            rnsf_startup_log("port %u is already in use; identifying the listener",
                             (unsigned int)port);
            verdict = inspect_listener(port);
            if (verdict < 0) {
                return -1;
            }
        }

        (void)nanosleep(&(struct timespec){.tv_sec = 0,
                                           .tv_nsec = RNSF_BIND_WAIT_NANOSECONDS},
                        NULL);
    }

    rnsf_startup_log("port %u did not become available; exiting without starting a duplicate",
                     (unsigned int)port);
    rnsf_notify("RomNotSoFun: port 7070 stayed busy; startup stopped");
    return -1;
}
