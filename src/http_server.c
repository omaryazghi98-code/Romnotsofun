#include "http_server.h"
#include "web_ui.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define REQUEST_CAPACITY 4096
#define RESPONSE_HEADER_CAPACITY 512

static const char health_json[] =
    "{\"name\":\"RomNotSoFun\",\"version\":\"0.1.0\","
    "\"status\":\"ok\",\"mode\":\"local-library-foundation\"}";

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static int send_all(int fd, const void *data, size_t length)
{
    const unsigned char *cursor = (const unsigned char *)data;
    size_t sent = 0;

    while (sent < length) {
        ssize_t result = send(fd, cursor + sent, length - sent, MSG_NOSIGNAL);
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (result == 0) {
            return -1;
        }
        sent += (size_t)result;
    }
    return 0;
}

static void respond(int client, int status, const char *reason,
                    const char *content_type, const void *body, size_t body_length)
{
    char header[RESPONSE_HEADER_CAPACITY];
    int header_length = snprintf(
        header, sizeof(header),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "Cache-Control: no-store\r\n"
        "X-Content-Type-Options: nosniff\r\n"
        "Referrer-Policy: no-referrer\r\n\r\n",
        status, reason, content_type, body_length);

    if (header_length <= 0 || (size_t)header_length >= sizeof(header)) {
        return;
    }

    if (send_all(client, header, (size_t)header_length) == 0 && body_length > 0) {
        (void)send_all(client, body, body_length);
    }
}

static void serve_client(int client)
{
    char request[REQUEST_CAPACITY];
    char method[8] = {0};
    char path[256] = {0};
    size_t used = 0;

    while (used < sizeof(request) - 1) {
        ssize_t count = recv(client, request + used, sizeof(request) - used - 1, 0);
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        if (count == 0) {
            return;
        }
        used += (size_t)count;
        request[used] = '\0';
        if (strstr(request, "\r\n\r\n") != NULL) {
            break;
        }
    }

    if (sscanf(request, "%7s %255s", method, path) != 2) {
        static const char bad_request[] = "Bad request\n";
        respond(client, 400, "Bad Request", "text/plain; charset=utf-8",
                bad_request, sizeof(bad_request) - 1);
        return;
    }

    if (strcmp(method, "GET") != 0) {
        static const char method_not_allowed[] = "Only GET is supported in this build.\n";
        respond(client, 405, "Method Not Allowed", "text/plain; charset=utf-8",
                method_not_allowed, sizeof(method_not_allowed) - 1);
        return;
    }

    if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        respond(client, 200, "OK", "text/html; charset=utf-8",
                rnsf_index_html, rnsf_index_html_length);
        return;
    }

    if (strcmp(path, "/api/health") == 0) {
        respond(client, 200, "OK", "application/json; charset=utf-8",
                health_json, sizeof(health_json) - 1);
        return;
    }

    if (strcmp(path, "/favicon.ico") == 0) {
        respond(client, 204, "No Content", "image/x-icon", NULL, 0);
        return;
    }

    static const char not_found[] = "Not found\n";
    respond(client, 404, "Not Found", "text/plain; charset=utf-8",
            not_found, sizeof(not_found) - 1);
}

int http_server_run(unsigned short port)
{
    int server = socket(AF_INET, SOCK_STREAM, 0);
    if (server < 0) {
        perror("socket");
        return 1;
    }

#ifdef SO_NOSIGPIPE
    {
        int enabled = 1;
        (void)setsockopt(server, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
    }
#endif

    {
        int enabled = 1;
        (void)setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
    }

    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(port);

    if (bind(server, (struct sockaddr *)&address, sizeof(address)) < 0) {
        perror("bind");
        close(server);
        return 1;
    }

    if (listen(server, 8) < 0) {
        perror("listen");
        close(server);
        return 1;
    }

    printf("RomNotSoFun 0.1.0 listening on port %u\n", (unsigned int)port);
    printf("Open http://<PS5-LAN-IP>:%u from a device on the same network.\n",
           (unsigned int)port);

    for (;;) {
        int client = accept(server, NULL, NULL);
        if (client < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("accept");
            continue;
        }
        serve_client(client);
        close(client);
    }
}
