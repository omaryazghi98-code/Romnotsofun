#include "singleton.h"
#include "build_info.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define RNSF_LOCAL_RESPONSE_CAPACITY 4096
static int instance_lock_fd = -1;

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

static int acquire_instance_lock(void)
{
    const char *path = getenv("RNSF_INSTANCE_LOCK_FILE");
    if (!path || !path[0]) path = "/tmp/romnotsofun.instance.lock";

    instance_lock_fd = open(path, O_CREAT | O_RDWR, 0600);
    if (instance_lock_fd < 0) {
        fprintf(stderr, "could not open instance lock %s: %s\n", path, strerror(errno));
        return -1;
    }
    if (flock(instance_lock_fd, LOCK_EX | LOCK_NB) != 0) {
        if (errno != EWOULDBLOCK && errno != EAGAIN) {
            fprintf(stderr, "could not acquire instance lock: %s\n", strerror(errno));
        }
        close(instance_lock_fd);
        instance_lock_fd = -1;
        return -1;
    }
    return 0;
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

int rnsf_singleton_prepare(unsigned short port)
{
    char response[RNSF_LOCAL_RESPONSE_CAPACITY];
    int lock_owned = acquire_instance_lock() == 0;
    int status = local_request(port, "GET", "/api/health",
                               response, sizeof(response));

    if (lock_owned) {
        if (status < 0) return 0;
        if (status != 200 || strstr(response, "\"name\":\"RomNotSoFun\"") == NULL) {
            fprintf(stderr, "port %u is already occupied by another service; refusing to start a duplicate\n",
                    (unsigned int)port);
            close(instance_lock_fd);
            instance_lock_fd = -1;
            return -1;
        }
        status = local_request(port, "POST", "/api/replace",
                               response, sizeof(response));
        if (status == 202 && wait_for_port_release(port) == 0) return 0;
        if (status == 409) {
            fprintf(stderr, "downloads are active in the existing instance; finish or cancel them before updating\n");
        } else if (status == 404) {
            fprintf(stderr, "the installed ELF predates safe update handover; unload the old RomNotSoFun payload once, then resend v%s\n",
                    RNSF_VERSION);
        } else {
            fprintf(stderr, "existing RomNotSoFun instance did not hand over safely (HTTP %d)\n", status);
        }
        close(instance_lock_fd);
        instance_lock_fd = -1;
        return -1;
    }

    /* Another new-version instance already owns the process lock. */
    if (status != 200 || strstr(response, "\"name\":\"RomNotSoFun\"") == NULL) {
        fprintf(stderr, "another RomNotSoFun process is starting or owns the instance lock; refusing to launch a duplicate\n");
        return -1;
    }
    status = local_request(port, "POST", "/api/replace",
                           response, sizeof(response));
    if (status == 409) {
        fprintf(stderr, "downloads are active in the existing instance; finish or cancel them before updating\n");
        return -1;
    }
    if (status == 404) {
        fprintf(stderr, "the installed ELF predates safe update handover; unload the old RomNotSoFun payload once, then resend v%s\n",
                RNSF_VERSION);
        return -1;
    }
    if (status != 202 || wait_for_port_release(port) != 0) {
        fprintf(stderr, "the running instance did not release port %u; no second server was started\n",
                (unsigned int)port);
        return -1;
    }
    for (int attempt = 0; attempt < 20; attempt++) {
        if (acquire_instance_lock() == 0) return 0;
        (void)nanosleep(&(struct timespec){.tv_sec = 0, .tv_nsec = 100000000L}, NULL);
    }
    fprintf(stderr, "the previous instance stopped but its lock was not released; refusing to start twice\n");
    return -1;
}
