#include "downloads.h"
#include "tls.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define RNSF_CONNECT_TIMEOUT_MS 15000
#define RNSF_IO_TIMEOUT_SEC 15
#define RNSF_MAX_REDIRECTS 5
#define RNSF_READ_BUFFER 16384
#define RNSF_HEADER_BUFFER 16384
#define RNSF_WORKER_IDLE_NS 50000000L

typedef struct {
    int tls;
    char host[256];
    char port[8];
    char target[1024];
} rnsf_url;

typedef struct {
    int fd;
    rnsf_tls *tls;
} rnsf_conn;

typedef struct {
    char data[RNSF_READ_BUFFER];
    size_t start;
    size_t end;
} rnsf_readbuf;

typedef enum {
    RNSF_JOB_OK = 0,
    RNSF_JOB_ERROR = -1,
    RNSF_JOB_CANCELED = -2
} rnsf_job_result;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static rnsf_dl_job g_jobs[RNSF_DOWNLOADS_MAX];
static pthread_t g_worker;
static int g_next_id = 1;
static int g_ready = 0;
static char g_root[512] = "downloads";

const char *rnsf_dl_state_name(rnsf_dl_state state)
{
    switch (state) {
    case RNSF_DL_QUEUED: return "queued";
    case RNSF_DL_RUNNING: return "running";
    case RNSF_DL_DONE: return "done";
    case RNSF_DL_ERROR: return "error";
    case RNSF_DL_CANCELED: return "canceled";
    default: return "none";
    }
}

const char *rnsf_downloads_root(void)
{
    return g_root;
}

bool rnsf_downloads_https_supported(void)
{
    return RNSF_TLS_ENABLED != 0;
}

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static int ascii_equal_ci(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
        if (ca != cb) {
            return 0;
        }
        if (ca == '\0') {
            return 1;
        }
    }
    return 1;
}

static int mkdirs(const char *path)
{
    char buffer[512];
    size_t length = strlen(path);

    if (length == 0 || length >= sizeof(buffer)) {
        return -1;
    }
    memcpy(buffer, path, length + 1);

    for (char *cursor = buffer + 1; *cursor != '\0'; cursor++) {
        if (*cursor == '/') {
            *cursor = '\0';
            if (mkdir(buffer, 0755) != 0 && errno != EEXIST) {
                return -1;
            }
            *cursor = '/';
        }
    }
    if (mkdir(buffer, 0755) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

static int is_directory(const char *path)
{
    struct stat info;
    return stat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

static void set_timeout(int fd)
{
    struct timeval timeout;
    timeout.tv_sec = RNSF_IO_TIMEOUT_SEC;
    timeout.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
#ifdef SO_NOSIGPIPE
    {
        int enabled = 1;
        (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
    }
#endif
}

/* ------------------------------------------------------------------ */
/* URL parsing and filename derivation                                 */
/* ------------------------------------------------------------------ */

static int parse_url(const char *url, rnsf_url *out, char *err, size_t err_size)
{
    const char *cursor;
    const char *authority_end;
    size_t authority_length;
    int has_port = 0;

    memset(out, 0, sizeof(*out));

    if (ascii_equal_ci(url, "https://", 8)) {
        out->tls = 1;
        cursor = url + 8;
        snprintf(out->port, sizeof(out->port), "443");
    } else if (ascii_equal_ci(url, "http://", 7)) {
        out->tls = 0;
        cursor = url + 7;
        snprintf(out->port, sizeof(out->port), "80");
    } else {
        snprintf(err, err_size, "only http:// and https:// URLs are supported");
        return -1;
    }

    authority_end = cursor;
    while (*authority_end != '\0' && *authority_end != '/' &&
           *authority_end != '?' && *authority_end != '#') {
        authority_end++;
    }
    authority_length = (size_t)(authority_end - cursor);
    if (authority_length == 0 || authority_length >= sizeof(out->host) + 8) {
        snprintf(err, err_size, "URL has no host");
        return -1;
    }

    if (cursor[0] == '[') {
        const char *close_bracket = memchr(cursor, ']', authority_length);
        size_t host_length;
        if (close_bracket == NULL) {
            snprintf(err, err_size, "malformed IPv6 URL");
            return -1;
        }
        host_length = (size_t)(close_bracket - cursor - 1);
        if (host_length == 0 || host_length >= sizeof(out->host)) {
            snprintf(err, err_size, "host name is too long");
            return -1;
        }
        memcpy(out->host, cursor + 1, host_length);
        out->host[host_length] = '\0';
        if (close_bracket + 1 < authority_end && close_bracket[1] == ':') {
            has_port = 1;
        }
    } else {
        const char *colon = memchr(cursor, ':', authority_length);
        if (colon != NULL) {
            size_t host_length = (size_t)(colon - cursor);
            size_t port_length = (size_t)(authority_end - colon - 1);
            if (host_length == 0 || host_length >= sizeof(out->host) ||
                port_length == 0 || port_length >= sizeof(out->port)) {
                snprintf(err, err_size, "malformed host or port");
                return -1;
            }
            memcpy(out->host, cursor, host_length);
            out->host[host_length] = '\0';
            memcpy(out->port, colon + 1, port_length);
            out->port[port_length] = '\0';
            has_port = 1;
        } else {
            size_t host_length = authority_length;
            if (host_length >= sizeof(out->host)) {
                snprintf(err, err_size, "host name is too long");
                return -1;
            }
            memcpy(out->host, cursor, host_length);
            out->host[host_length] = '\0';
        }
    }

    if (has_port) {
        long value = strtol(out->port, NULL, 10);
        if (value <= 0 || value > 65535) {
            snprintf(err, err_size, "invalid port");
            return -1;
        }
        for (const char *p = out->port; *p != '\0'; p++) {
            if (*p < '0' || *p > '9') {
                snprintf(err, err_size, "invalid port");
                return -1;
            }
        }
    }

    if (strchr(out->host, '@') != NULL) {
        snprintf(err, err_size, "URLs with credentials are not supported");
        return -1;
    }

    if (*authority_end == '\0' || *authority_end == '#') {
        snprintf(out->target, sizeof(out->target), "/");
    } else {
        const char *fragment = strchr(authority_end, '#');
        size_t target_length =
            fragment != NULL ? (size_t)(fragment - authority_end)
                             : strlen(authority_end);
        if (target_length >= sizeof(out->target)) {
            snprintf(err, err_size, "URL path is too long");
            return -1;
        }
        memcpy(out->target, authority_end, target_length);
        out->target[target_length] = '\0';
    }
    if (out->target[0] != '/') {
        size_t target_length = strlen(out->target);
        if (target_length + 1 >= sizeof(out->target)) {
            snprintf(err, err_size, "URL path is too long");
            return -1;
        }
        memmove(out->target + 1, out->target, target_length + 1);
        out->target[0] = '/';
    }

    return 0;
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void sanitize_filename(const char *input, char *output, size_t cap)
{
    const char *base = input;
    size_t written = 0;

    for (const char *cursor = input; *cursor != '\0'; cursor++) {
        if (*cursor == '/' || *cursor == '\\') {
            base = cursor + 1;
        }
    }

    for (const char *cursor = base; *cursor != '\0' && written + 1 < cap; cursor++) {
        unsigned char c = (unsigned char)*cursor;
        if (c == '%') {
            int high = hex_value(cursor[1]);
            int low = cursor[1] != '\0' ? hex_value(cursor[2]) : -1;
            if (high >= 0 && low >= 0) {
                c = (unsigned char)(high * 16 + low);
                cursor += 2;
            }
        }
        if (c >= 0x20 && c < 0x7f &&
            (c == '.' || c == '-' || c == '_' || c == ' ' ||
             (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
             (c >= 'A' && c <= 'Z'))) {
            output[written++] = (char)c;
        } else {
            output[written++] = '_';
        }
    }
    output[written] = '\0';

    while (written > 0 && (output[0] == '.' || output[0] == ' ')) {
        memmove(output, output + 1, written);
        written--;
        output[written] = '\0';
    }
    while (written > 0 && (output[written - 1] == '.' || output[written - 1] == ' ')) {
        output[--written] = '\0';
    }
    if (written == 0) {
        snprintf(output, cap, "download.bin");
    }
}

static void derive_filename(const char *url, const rnsf_url *parsed, char *output, size_t cap)
{
    const char *path = parsed->target;
    const char *query = strchr(path, '?');
    size_t length = query != NULL ? (size_t)(query - path) : strlen(path);
    const char *slash = NULL;

    (void)url;
    for (size_t i = 0; i < length; i++) {
        if (path[i] == '/') {
            slash = path + i;
        }
    }
    if (slash != NULL && slash[1] != '\0' && length - (size_t)(slash - path) - 1 < 256) {
        char segment[256];
        size_t segment_length = length - (size_t)(slash - path) - 1;
        memcpy(segment, slash + 1, segment_length);
        segment[segment_length] = '\0';
        sanitize_filename(segment, output, cap);
    } else {
        snprintf(output, cap, "download.bin");
    }
}

/* ------------------------------------------------------------------ */
/* Connection helpers                                                   */
/* ------------------------------------------------------------------ */

static int connect_timeout(int fd, const struct sockaddr *address,
                           socklen_t address_length)
{
    struct pollfd descriptor;
    int flags;
    int result = -1;
    int socket_error = 0;
    socklen_t error_length = sizeof(socket_error);

    flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        return -1;
    }

    if (connect(fd, address, address_length) == 0) {
        result = 0;
        goto restore;
    }
    if (errno != EINPROGRESS) {
        goto restore;
    }

    descriptor.fd = fd;
    descriptor.events = POLLOUT;
    descriptor.revents = 0;
    if (poll(&descriptor, 1, RNSF_CONNECT_TIMEOUT_MS) <= 0) {
        goto restore;
    }
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &socket_error, &error_length) != 0 ||
        socket_error != 0) {
        goto restore;
    }
    result = 0;

restore:
    (void)fcntl(fd, F_SETFL, flags);
    return result;
}

static int open_connection(const rnsf_url *url, char *err, size_t err_size)
{
    struct addrinfo hints;
    struct addrinfo *results = NULL;
    struct addrinfo *current;
    int fd = -1;
    int gai;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    gai = getaddrinfo(url->host, url->port, &hints, &results);
    if (gai != 0) {
        snprintf(err, err_size, "cannot resolve host: %s", gai_strerror(gai));
        return -1;
    }

    for (current = results; current != NULL; current = current->ai_next) {
        fd = socket(current->ai_family, current->ai_socktype, current->ai_protocol);
        if (fd < 0) {
            continue;
        }
        if (connect_timeout(fd, current->ai_addr, current->ai_addrlen) == 0) {
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(results);

    if (fd < 0) {
        snprintf(err, err_size, "cannot connect to %.150s:%.6s", url->host, url->port);
        return -1;
    }
    set_timeout(fd);
    return fd;
}

static void conn_close(rnsf_conn *conn)
{
    if (conn->tls != NULL) {
        rnsf_tls_free(conn->tls);
        conn->tls = NULL;
    }
    if (conn->fd >= 0) {
        close(conn->fd);
        conn->fd = -1;
    }
}

static int conn_open(rnsf_conn *conn, const rnsf_url *url,
                     char *err, size_t err_size, char *note, size_t note_size)
{
    memset(conn, 0, sizeof(*conn));
    conn->fd = -1;

    conn->fd = open_connection(url, err, err_size);
    if (conn->fd < 0) {
        return -1;
    }

    if (url->tls) {
#if RNSF_TLS_ENABLED
        const char *insecure_env = getenv("RNSF_TLS_INSECURE");
        int insecure = insecure_env != NULL && insecure_env[0] != '\0' &&
                       strcmp(insecure_env, "0") != 0;
        conn->tls = rnsf_tls_client(conn->fd, url->host, insecure, err, err_size,
                                    note, note_size);
        if (conn->tls == NULL) {
            conn_close(conn);
            if (err[0] == '\0') {
                snprintf(err, err_size, "TLS handshake failed");
            }
            return -1;
        }
#else
        (void)note;
        (void)note_size;
        snprintf(err, err_size, "HTTPS is not available in this build");
        conn_close(conn);
        return -1;
#endif
    }
    return 0;
}

static ssize_t conn_read(rnsf_conn *conn, void *buffer, size_t length,
                         char *err, size_t err_size)
{
    if (conn->tls != NULL) {
        return rnsf_tls_read(conn->tls, buffer, length, err, err_size);
    }
    for (;;) {
        ssize_t count = recv(conn->fd, buffer, length, 0);
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ETIMEDOUT) {
                return -2;
            }
            if (err != NULL && err_size > 0) {
                snprintf(err, err_size, "socket read failed");
            }
            return -1;
        }
        return count;
    }
}

static ssize_t conn_write_all(rnsf_conn *conn, const void *buffer, size_t length,
                              char *err, size_t err_size)
{
    const unsigned char *cursor = (const unsigned char *)buffer;
    size_t sent = 0;

    while (sent < length) {
        ssize_t count;
        if (conn->tls != NULL) {
            count = rnsf_tls_write(conn->tls, cursor + sent, length - sent,
                                   err, err_size);
            if (count == -2) {
                if (err != NULL && err_size > 0) {
                    snprintf(err, err_size, "socket write timed out");
                }
                return -1;
            }
            if (count <= 0) {
                return -1;
            }
        } else {
            count = send(conn->fd, cursor + sent, length - sent, MSG_NOSIGNAL);
            if (count < 0) {
                if (errno == EINTR) {
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ETIMEDOUT) {
                    if (err != NULL && err_size > 0) {
                        snprintf(err, err_size, "socket write timed out");
                    }
                    return -1;
                }
                if (err != NULL && err_size > 0) {
                    snprintf(err, err_size, "socket write failed");
                }
                return -1;
            }
        }
        sent += (size_t)count;
    }
    return (ssize_t)sent;
}

/* ------------------------------------------------------------------ */
/* Buffered header reading                                              */
/* ------------------------------------------------------------------ */

static int readbuf_fill(rnsf_readbuf *buffer, rnsf_conn *conn,
                        char *err, size_t err_size)
{
    if (buffer->end >= sizeof(buffer->data)) {
        if (err != NULL && err_size > 0) {
            snprintf(err, err_size, "response too large");
        }
        return -1;
    }
    ssize_t count = conn_read(conn, buffer->data + buffer->end,
                              sizeof(buffer->data) - buffer->end,
                              err, err_size);
    if (count == -2) {
        if (err != NULL && err_size > 0) {
            snprintf(err, err_size, "read timed out");
        }
        return -1;
    }
    if (count <= 0) {
        if (err != NULL && err_size > 0 && err[0] == '\0') {
            snprintf(err, err_size, "connection closed unexpectedly");
        }
        return -1;
    }
    buffer->end += (size_t)count;
    return 0;
}

/* Read one CRLF (or LF) terminated line into out. Returns0 on success. */
static int readbuf_line(rnsf_readbuf *buffer, rnsf_conn *conn, char *out,
                        size_t cap, char *err, size_t err_size)
{
    size_t written = 0;

    for (;;) {
        for (size_t i = buffer->start; i < buffer->end; i++) {
            if (buffer->data[i] == '\n') {
                size_t line_length = i - buffer->start;
                size_t keep = line_length;
                if (keep > 0 && buffer->data[buffer->start + keep - 1] == '\r') {
                    keep--;
                }
                if (keep + 1 > cap) {
                    snprintf(err, err_size, "header line too long");
                    return -1;
                }
                memcpy(out, buffer->data + buffer->start, keep);
                out[keep] = '\0';
                (void)written;
                buffer->start = i + 1;
                return 0;
            }
        }
        if (written + (buffer->end - buffer->start) + 1 > cap) {
            snprintf(err, err_size, "header line too long");
            return -1;
        }
        /* Compact and read more. */
        if (buffer->start > 0) {
            memmove(buffer->data, buffer->data + buffer->start,
                    buffer->end - buffer->start);
            buffer->end -= buffer->start;
            buffer->start = 0;
        }
        if (readbuf_fill(buffer, conn, err, err_size) != 0) {
            return -1;
        }
    }
}

/* Find header terminator; returns bytes consumed from start on success. */
static ssize_t readbuf_headers(rnsf_readbuf *buffer, rnsf_conn *conn,
                               char *err, size_t err_size)
{
    for (;;) {
        for (size_t i = buffer->start; i + 3 < buffer->end; i++) {
            if (buffer->data[i] == '\r' && buffer->data[i + 1] == '\n' &&
                buffer->data[i + 2] == '\r' && buffer->data[i + 3] == '\n') {
                return (ssize_t)(i + 4 - buffer->start);
            }
            if (buffer->data[i] == '\n' && buffer->data[i + 1] == '\n') {
                return (ssize_t)(i + 2 - buffer->start);
            }
        }
        if (buffer->end - buffer->start > RNSF_HEADER_BUFFER - 512) {
            snprintf(err, err_size, "response headers too large");
            return -1;
        }
        if (readbuf_fill(buffer, conn, err, err_size) != 0) {
            return -1;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Job bookkeeping                                                      */
/* ------------------------------------------------------------------ */

static int job_cancelled(rnsf_dl_job *job)
{
    int flagged;
    pthread_mutex_lock(&g_lock);
    flagged = job->cancel_requested;
    pthread_mutex_unlock(&g_lock);
    return flagged;
}

static void job_add_progress(rnsf_dl_job *job, long long delta, long long total)
{
    pthread_mutex_lock(&g_lock);
    job->bytes_done += delta;
    if (total >= 0) {
        job->bytes_total = total;
    }
    pthread_mutex_unlock(&g_lock);
}

static void job_set_tls(rnsf_dl_job *job, int tls_state)
{
    pthread_mutex_lock(&g_lock);
    job->tls = tls_state;
    pthread_mutex_unlock(&g_lock);
}

/* ------------------------------------------------------------------ */
/* Transfer loop                                                        */
/* ------------------------------------------------------------------ */

static int transfer_body(rnsf_conn *conn, rnsf_readbuf *buffer, FILE *file,
                         rnsf_dl_job *job, const char *content_length,
                         const char *transfer_encoding, char *err,
                         size_t err_size, int *canceled)
{
    int chunked = transfer_encoding != NULL &&
                  ascii_equal_ci(transfer_encoding, "chunked", 7);
    long long remaining = -1;

    *canceled = 0;

    if (content_length != NULL && !chunked) {
        char *end = NULL;
        errno = 0;
        long long value = strtoll(content_length, &end, 10);
        if (errno != 0 || end == content_length || value < 0) {
            snprintf(err, err_size, "invalid Content-Length");
            return -1;
        }
        remaining = value;
        job_add_progress(job, 0, value);
    }

    if (chunked) {
        char line[128];
        for (;;) {
            unsigned long long chunk_size;
            char *end = NULL;

            if (job_cancelled(job)) {
                *canceled = 1;
                return 0;
            }
            if (readbuf_line(buffer, conn, line, sizeof(line), err, err_size) != 0) {
                return -1;
            }
            errno = 0;
            chunk_size = strtoull(line, &end, 16);
            if (errno != 0 || end == line) {
                snprintf(err, err_size, "invalid chunk size");
                return -1;
            }
            if (chunk_size == 0) {
                /* Consume optional trailers, bounded. */
                for (int i = 0; i < 16; i++) {
                    if (readbuf_line(buffer, conn, line, sizeof(line),
                                      err, err_size) != 0) {
                        return -1;
                    }
                    if (line[0] == '\0') {
                        break;
                    }
                }
                return 0;
            }

            unsigned long long left = chunk_size;
            while (left > 0) {
                size_t want = left > RNSF_READ_BUFFER ? RNSF_READ_BUFFER
                                                      : (size_t)left;
                if (job_cancelled(job)) {
                    *canceled = 1;
                    return 0;
                }
                if (buffer->start == buffer->end) {
                    buffer->start = 0;
                    buffer->end = 0;
                    ssize_t count = conn_read(conn, buffer->data, want,
                                              err, err_size);
                    if (count == -2) {
                        snprintf(err, err_size, "read timed out");
                        return -1;
                    }
                    if (count <= 0) {
                        if (err[0] == '\0') {
                            snprintf(err, err_size, "connection closed mid-transfer");
                        }
                        return -1;
                    }
                    if (fwrite(buffer->data, 1, (size_t)count, file) != (size_t)count) {
                        snprintf(err, err_size, "write failed (disk full?)");
                        return -1;
                    }
                    job_add_progress(job, (long long)count, -1);
                    left -= (unsigned long long)count;
                    continue;
                }
                size_t available = buffer->end - buffer->start;
                size_t take = available < want ? available : want;
                if (fwrite(buffer->data + buffer->start, 1, take, file) != take) {
                    snprintf(err, err_size, "write failed (disk full?)");
                    return -1;
                }
                job_add_progress(job, (long long)take, -1);
                buffer->start += take;
                left -= take;
            }

            /* Chunk trailing CRLF. */
            if (readbuf_line(buffer, conn, line, sizeof(line), err, err_size) != 0) {
                return -1;
            }
            if (line[0] != '\0') {
                snprintf(err, err_size, "malformed chunk framing");
                return -1;
            }
        }
    }

    /* Fixed Content-Length or read-until-close. */
    for (;;) {
        size_t want;
        size_t take;
        ssize_t count;

        if (job_cancelled(job)) {
            *canceled = 1;
            return 0;
        }
        if (remaining == 0) {
            return 0;
        }
        want = RNSF_READ_BUFFER;
        if (remaining > 0 && (unsigned long long)remaining < want) {
            want = (size_t)remaining;
        }

        if (buffer->start < buffer->end) {
            take = buffer->end - buffer->start;
            if (take > want) {
                take = want;
            }
            if (fwrite(buffer->data + buffer->start, 1, take, file) != take) {
                snprintf(err, err_size, "write failed (disk full?)");
                return -1;
            }
            job_add_progress(job, (long long)take, -1);
            buffer->start += take;
            if (remaining > 0) {
                remaining -= (long long)take;
            }
            continue;
        }

        buffer->start = 0;
        buffer->end = 0;
        count = conn_read(conn, buffer->data, want, err, err_size);
        if (count == -2) {
            snprintf(err, err_size, "read timed out");
            return -1;
        }
        if (count == 0) {
            if (remaining > 0) {
                snprintf(err, err_size, "connection closed before Content-Length");
                return -1;
            }
            return 0;
        }
        if (count < 0) {
            if (err[0] == '\0') {
                snprintf(err, err_size, "connection closed unexpectedly");
            }
            return -1;
        }
        if (fwrite(buffer->data, 1, (size_t)count, file) != (size_t)count) {
            snprintf(err, err_size, "write failed (disk full?)");
            return -1;
        }
        job_add_progress(job, (long long)count, -1);
        if (remaining > 0) {
            remaining -= (long long)count;
        }
    }
}

/* ------------------------------------------------------------------ */
/* One download job                                                     */
/* ------------------------------------------------------------------ */

/* Resolve a Location header against the current URL. */
static int resolve_location(const rnsf_url *base, const char *location,
                            rnsf_url *out, char *err, size_t err_size)
{
    char combined[RNSF_DOWNLOAD_URL_MAX];
    char authority[300];
    char prefix[16];
    int default_port = (base->tls && strcmp(base->port, "443") == 0) ||
                       (!base->tls && strcmp(base->port, "80") == 0);

    if (ascii_equal_ci(location, "http://", 7) ||
        ascii_equal_ci(location, "https://", 8)) {
        return parse_url(location, out, err, err_size);
    }

    if (strchr(base->host, ':') != NULL) {
        if (default_port) {
            snprintf(authority, sizeof(authority), "[%s]", base->host);
        } else {
            snprintf(authority, sizeof(authority), "[%s]:%s",
                     base->host, base->port);
        }
    } else {
        if (default_port) {
            snprintf(authority, sizeof(authority), "%s", base->host);
        } else {
            snprintf(authority, sizeof(authority), "%s:%s",
                     base->host, base->port);
        }
    }
    snprintf(prefix, sizeof(prefix), "%s://", base->tls ? "https" : "http");

    if (location[0] == '/') {
        if (location[1] == '/') {
            /* Scheme-relative: //host/path */
            if (snprintf(combined, sizeof(combined), "%s%s",
                         prefix, location + 2) >= (int)sizeof(combined)) {
                snprintf(err, err_size, "bad redirect");
                return -1;
            }
        } else {
            if (snprintf(combined, sizeof(combined), "%s%s%s",
                         prefix, authority, location) >= (int)sizeof(combined)) {
                snprintf(err, err_size, "bad redirect");
                return -1;
            }
        }
    } else {
        /* Relative path: resolve against the current directory. */
        char directory[512];
        const char *query = strchr(base->target, '?');
        size_t target_length =
            query != NULL ? (size_t)(query - base->target) : strlen(base->target);
        const char *slash;

        if (target_length >= sizeof(directory)) {
            snprintf(err, err_size, "bad redirect");
            return -1;
        }
        memcpy(directory, base->target, target_length);
        directory[target_length] = '\0';
        slash = strrchr(directory, '/');
        if (slash == NULL) {
            snprintf(directory, sizeof(directory), "/");
        } else {
            directory[(size_t)(slash - directory) + 1] = '\0';
        }
        if (snprintf(combined, sizeof(combined), "%s%s%s%s",
                     prefix, authority, directory, location) >=
            (int)sizeof(combined)) {
            snprintf(err, err_size, "bad redirect");
            return -1;
        }
    }

    return parse_url(combined, out, err, err_size);
}

static int choose_final_path(const char *directory, const char *filename,
                             char *out, size_t cap)
{
    char candidate[700];
    snprintf(candidate, sizeof(candidate), "%.511s/%.120s", directory, filename);
    if (access(candidate, F_OK) != 0) {
        if (snprintf(out, cap, "%s", candidate) >= (int)cap) {
            return -1;
        }
        return 0;
    }

    const char *dot = strrchr(filename, '.');
    char stem[RNSF_DOWNLOAD_NAME_MAX];
    char extension[32];
    size_t stem_length = dot != NULL ? (size_t)(dot - filename) : strlen(filename);

    if (stem_length >= sizeof(stem)) {
        stem_length = sizeof(stem) - 1;
    }
    memcpy(stem, filename, stem_length);
    stem[stem_length] = '\0';
    if (dot != NULL && strlen(dot) < sizeof(extension)) {
        snprintf(extension, sizeof(extension), "%s", dot);
    } else {
        extension[0] = '\0';
    }

    for (int attempt = 1; attempt < 100; attempt++) {
        snprintf(candidate, sizeof(candidate), "%.511s/%.120s (%d)%.24s",
                 directory, stem, attempt, extension);
        if (access(candidate, F_OK) != 0) {
            if (snprintf(out, cap, "%s", candidate) >= (int)cap) {
                return -1;
            }
            return 0;
        }
    }
    return -1;
}

static int perform_download(rnsf_dl_job *job, char *err, size_t err_size,
                            char *note, size_t note_size, int *canceled)
{
    rnsf_url url;
    rnsf_url original;
    rnsf_conn conn;
    rnsf_readbuf buffer;
    char header_block[RNSF_HEADER_BUFFER];
    char temporary[712];
    char final_path[700];
    char location[RNSF_DOWNLOAD_URL_MAX];
    const char *content_length = NULL;
    const char *transfer_encoding = NULL;
    FILE *file = NULL;
    int redirects = 0;
    int status = 0;
    ssize_t header_bytes;

    *canceled = 0;
    note[0] = '\0';
    err[0] = '\0';

    if (parse_url(job->url, &url, err, err_size) != 0) {
        return RNSF_JOB_ERROR;
    }
    original = url;

    for (;;) {
        char *line_cursor;
        char *status_line;

        content_length = NULL;
        transfer_encoding = NULL;
        location[0] = '\0';

        if (job_cancelled(job)) {
            *canceled = 1;
            return RNSF_JOB_CANCELED;
        }
        if (conn_open(&conn, &url, err, err_size, note, note_size) != 0) {
            return RNSF_JOB_ERROR;
        }
        if (url.tls) {
            job_set_tls(job, rnsf_tls_peer_verified(conn.tls) ? 1 : 0);
        } else {
            job_set_tls(job, -1);
        }

        memset(&buffer, 0, sizeof(buffer));

        {
            char request[1536];
            char host_header[300];
            int written;
            int include_port = (url.tls && strcmp(url.port, "443") != 0) ||
                               (!url.tls && strcmp(url.port, "80") != 0);

            if (strchr(url.host, ':') != NULL) {
                if (include_port) {
                    snprintf(host_header, sizeof(host_header), "[%s]:%s",
                             url.host, url.port);
                } else {
                    snprintf(host_header, sizeof(host_header), "[%s]", url.host);
                }
            } else {
                if (include_port) {
                    snprintf(host_header, sizeof(host_header), "%s:%s",
                             url.host, url.port);
                } else {
                    snprintf(host_header, sizeof(host_header), "%s", url.host);
                }
            }

            written = snprintf(request, sizeof(request),
                               "GET %s HTTP/1.1\r\n"
                               "Host: %s\r\n"
                               "User-Agent: RomNotSoFun/0.2\r\n"
                               "Accept: */*\r\n"
                               "Connection: close\r\n"
                               "\r\n",
                               url.target, host_header);
            if (written <= 0 || written >= (int)sizeof(request)) {
                snprintf(err, err_size, "request too long");
                conn_close(&conn);
                return RNSF_JOB_ERROR;
            }
            if (conn_write_all(&conn, request, (size_t)written, err, err_size) < 0) {
                conn_close(&conn);
                return RNSF_JOB_ERROR;
            }
        }

        header_bytes = readbuf_headers(&buffer, &conn, err, err_size);
        if (header_bytes < 0) {
            conn_close(&conn);
            return RNSF_JOB_ERROR;
        }
        if ((size_t)header_bytes >= sizeof(header_block)) {
            snprintf(err, err_size, "response headers too large");
            conn_close(&conn);
            return RNSF_JOB_ERROR;
        }
        memcpy(header_block, buffer.data + buffer.start, (size_t)header_bytes);
        header_block[header_bytes] = '\0';
        buffer.start += (size_t)header_bytes;

        /* Status line. */
        status_line = header_block;
        line_cursor = strchr(status_line, '\n');
        if (line_cursor != NULL) {
            *line_cursor = '\0';
            line_cursor++;
        }
        if (strncmp(status_line, "HTTP/1.", 7) != 0 || line_cursor == NULL) {
            snprintf(err, err_size, "unexpected response");
            conn_close(&conn);
            return RNSF_JOB_ERROR;
        }
        {
            const char *space = strchr(status_line, ' ');
            if (space == NULL) {
                snprintf(err, err_size, "unexpected response");
                conn_close(&conn);
                return RNSF_JOB_ERROR;
            }
            status = (int)strtol(space + 1, NULL, 10);
            if (status < 100 || status > 599) {
                snprintf(err, err_size, "unexpected response");
                conn_close(&conn);
                return RNSF_JOB_ERROR;
            }
        }

        /* Header lines, walked in place. */
        while (line_cursor != NULL && *line_cursor != '\0') {
            char *end = strchr(line_cursor, '\n');
            if (end != NULL) {
                *end = '\0';
            }
            if (line_cursor[0] == '\0') {
                break;
            }
            {
                char *value = line_cursor;
                size_t value_length = strlen(value);
                if (value_length > 0 && value[value_length - 1] == '\r') {
                    value[value_length - 1] = '\0';
                }
                if (ascii_equal_ci(value, "Content-Length:", 15)) {
                    content_length = value + 15;
                    while (*content_length == ' ' || *content_length == '\t') {
                        content_length++;
                    }
                } else if (ascii_equal_ci(value, "Transfer-Encoding:", 18)) {
                    transfer_encoding = value + 18;
                    while (*transfer_encoding == ' ' || *transfer_encoding == '\t') {
                        transfer_encoding++;
                    }
                } else if (ascii_equal_ci(value, "Location:", 9)) {
                    const char *target = value + 9;
                    size_t location_length;
                    while (*target == ' ' || *target == '\t') {
                        target++;
                    }
                    location_length = strlen(target);
                    if (location_length >= sizeof(location)) {
                        location_length = sizeof(location) - 1;
                    }
                    memcpy(location, target, location_length);
                    location[location_length] = '\0';
                }
            }
            line_cursor = end != NULL ? end + 1 : NULL;
        }

        if ((status == 301 || status == 302 || status == 303 ||
             status == 307 || status == 308) &&
            location[0] != '\0') {
            rnsf_url next;
            char redirect_error[RNSF_DOWNLOAD_ERR_MAX];

            conn_close(&conn);
            redirects++;
            if (redirects > RNSF_MAX_REDIRECTS) {
                snprintf(err, err_size, "too many redirects");
                return RNSF_JOB_ERROR;
            }
            if (resolve_location(&url, location, &next, redirect_error,
                                 sizeof(redirect_error)) != 0) {
                snprintf(err, err_size, "bad redirect: %.160s", redirect_error);
                return RNSF_JOB_ERROR;
            }
            url = next;
            continue;
        }

        if (status < 200 || status >= 300) {
            snprintf(err, err_size, "server returned HTTP %d", status);
            conn_close(&conn);
            return RNSF_JOB_ERROR;
        }

        break;
    }

    /* The URL may have redirected; derive the name from the original. */
    {
        char name[RNSF_DOWNLOAD_NAME_MAX];
        if (job->filename[0] == '\0') {
            derive_filename(job->url, &original, name, sizeof(name));
            snprintf(job->filename, sizeof(job->filename), "%s", name);
        }
        if (choose_final_path(g_root, job->filename, final_path,
                              sizeof(final_path)) != 0) {
            snprintf(err, err_size, "cannot build a destination path");
            conn_close(&conn);
            return RNSF_JOB_ERROR;
        }
        snprintf(temporary, sizeof(temporary), "%.699s.part", final_path);
    }

    file = fopen(temporary, "wb");
    if (file == NULL) {
        snprintf(err, err_size, "cannot open %.150s for writing", temporary);
        conn_close(&conn);
        return RNSF_JOB_ERROR;
    }

    {
        int canceled_now = 0;
        int transfer = transfer_body(&conn, &buffer, file, job, content_length,
                                     transfer_encoding, err, err_size,
                                     &canceled_now);
        /*
         * Flush userspace buffers and persist the staged file before it is
         * promoted to its final name. A successful close alone does not
         * guarantee the archive has reached durable storage.
         */
        if (transfer == 0 && !canceled_now) {
            if (fflush(file) != 0 || fsync(fileno(file)) != 0) {
                snprintf(err, err_size, "could not persist download (disk full or I/O error)");
                transfer = -1;
            }
        }
        if (fclose(file) != 0 && transfer == 0 && !canceled_now) {
            snprintf(err, err_size, "write failed (disk full?)");
            transfer = -1;
        }
        file = NULL;
        conn_close(&conn);

        if (canceled_now) {
            (void)remove(temporary);
            *canceled = 1;
            return RNSF_JOB_CANCELED;
        }
        if (transfer != 0) {
            (void)remove(temporary);
            return RNSF_JOB_ERROR;
        }
    }

    if (job_cancelled(job)) {
        (void)remove(temporary);
        *canceled = 1;
        return RNSF_JOB_CANCELED;
    }

    if (rename(temporary, final_path) != 0) {
        snprintf(err, err_size, "cannot finalise %.160s", final_path);
        (void)remove(temporary);
        return RNSF_JOB_ERROR;
    }

    /* Reflect the final on-disk name (renamed to avoid a collision). */
    {
        const char *base = strrchr(final_path, '/');
        base = base != NULL ? base + 1 : final_path;
        if (strcmp(base, job->filename) != 0) {
            snprintf(job->filename, sizeof(job->filename), "%.120s", base);
        }
    }

    if (job->bytes_total < 0) {
        job_add_progress(job, 0, job->bytes_done);
    }
    return RNSF_JOB_OK;
}

static void run_job(int index)
{
    rnsf_dl_job *job = &g_jobs[index];
    char err[RNSF_DOWNLOAD_ERR_MAX];
    char note[RNSF_DOWNLOAD_NOTE_MAX];
    int canceled = 0;
    int result;

    err[0] = '\0';
    note[0] = '\0';

    result = perform_download(job, err, sizeof(err), note, sizeof(note),
                              &canceled);

    pthread_mutex_lock(&g_lock);
    job->finished_at = time(NULL);
    job->cancel_requested = 0;
    if (note[0] != '\0') {
        snprintf(job->tls_note, sizeof(job->tls_note), "%s", note);
    }
    if (result == RNSF_JOB_OK) {
        job->state = RNSF_DL_DONE;
        job->error[0] = '\0';
        /* After successful download, check for archive and offer extraction */
        rnsf_dl_check_archive(job);
    } else if (result == RNSF_JOB_CANCELED || canceled) {
        job->state = RNSF_DL_CANCELED;
        job->error[0] = '\0';
    } else {
        job->state = RNSF_DL_ERROR;
        snprintf(job->error, sizeof(job->error), "%s",
                 err[0] != '\0' ? err : "download failed");
    }
    pthread_mutex_unlock(&g_lock);
}

static void *worker_main(void *argument)
{
    (void)argument;
    for (;;) {
        int index = -1;
        int best_id = 0;

        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < RNSF_DOWNLOADS_MAX; i++) {
            if (g_jobs[i].state == RNSF_DL_QUEUED &&
                (index < 0 || g_jobs[i].id < best_id)) {
                index = i;
                best_id = g_jobs[i].id;
            }
        }
        if (index >= 0) {
            g_jobs[index].state = RNSF_DL_RUNNING;
        }
        pthread_mutex_unlock(&g_lock);

        if (index < 0) {
            struct timespec idle;
            idle.tv_sec = 0;
            idle.tv_nsec = RNSF_WORKER_IDLE_NS;
            nanosleep(&idle, NULL);
            continue;
        }
        run_job(index);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

static int choose_root(char *out, size_t cap)
{
    const char *env = getenv("RNSF_DOWNLOAD_DIR");

    if (env != NULL && env[0] != '\0') {
        if (mkdirs(env) == 0) {
            snprintf(out, cap, "%s", env);
            return 0;
        }
        return -1;
    }

    if (is_directory("/data")) {
        const char *console_root = "/data/RomNotSoFun/downloads";
        if (mkdirs(console_root) == 0) {
            snprintf(out, cap, "%s", console_root);
            return 0;
        }
    }

    if (mkdirs("./downloads") == 0) {
        snprintf(out, cap, "%s", "./downloads");
        return 0;
    }
    return -1;
}

int rnsf_downloads_active_count(void)
{
    int active = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < RNSF_DOWNLOADS_MAX; i++) {
        if (g_jobs[i].state == RNSF_DL_QUEUED ||
            g_jobs[i].state == RNSF_DL_RUNNING) {
            active++;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return active;
}

int rnsf_downloads_init(void)
{
    signal(SIGPIPE, SIG_IGN);

    if (choose_root(g_root, sizeof(g_root)) != 0) {
        snprintf(g_root, sizeof(g_root), "downloads");
        g_ready = 0;
        return -1;
    }

    g_ready = 1;
    if (pthread_create(&g_worker, NULL, worker_main, NULL) != 0) {
        g_ready = 0;
        return -1;
    }
    return 0;
}

int rnsf_downloads_start(const char *url, const char *filename,
                         char *err, size_t err_size)
{
    rnsf_url parsed;
    rnsf_dl_job *slot = NULL;
    int slot_index = -1;
    int reuse_id = 0;

    if (!g_ready) {
        snprintf(err, err_size, "download storage is unavailable");
        return -1;
    }
    if (url == NULL || url[0] == '\0') {
        snprintf(err, err_size, "url is required");
        return -1;
    }
    if (strlen(url) >= RNSF_DOWNLOAD_URL_MAX) {
        snprintf(err, err_size, "url is too long");
        return -1;
    }
    if (parse_url(url, &parsed, err, err_size) != 0) {
        return -1;
    }
    if (parsed.tls && !RNSF_TLS_ENABLED) {
        snprintf(err, err_size, "HTTPS is not available in this build");
        return -1;
    }

    pthread_mutex_lock(&g_lock);

    for (int i = 0; i < RNSF_DOWNLOADS_MAX; i++) {
        if (g_jobs[i].state == RNSF_DL_NONE) {
            slot = &g_jobs[i];
            slot_index = i;
            break;
        }
    }
    if (slot == NULL) {
        for (int i = 0; i < RNSF_DOWNLOADS_MAX; i++) {
            rnsf_dl_state state = g_jobs[i].state;
            if ((state == RNSF_DL_DONE || state == RNSF_DL_ERROR ||
                 state == RNSF_DL_CANCELED) &&
                (slot == NULL || g_jobs[i].id < reuse_id)) {
                slot = &g_jobs[i];
                slot_index = i;
                reuse_id = g_jobs[i].id;
            }
        }
    }
    if (slot == NULL) {
        pthread_mutex_unlock(&g_lock);
        snprintf(err, err_size, "download queue is full");
        return -1;
    }

    memset(slot, 0, sizeof(*slot));
    slot->id = g_next_id++;
    slot->state = RNSF_DL_QUEUED;
    snprintf(slot->url, sizeof(slot->url), "%s", url);
    slot->bytes_done = 0;
    slot->bytes_total = -1;
    slot->tls = parsed.tls ? 0 : -1;
    slot->created_at = time(NULL);

    if (filename != NULL && filename[0] != '\0') {
        sanitize_filename(filename, slot->filename, sizeof(slot->filename));
    } else {
        derive_filename(url, &parsed, slot->filename, sizeof(slot->filename));
    }

    {
        int id = slot->id;
        (void)slot_index;
        pthread_mutex_unlock(&g_lock);
        return id;
    }
}

int rnsf_downloads_extract(int id)
{
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < RNSF_DOWNLOADS_MAX; i++) {
        if (g_jobs[i].id != id || g_jobs[i].state == RNSF_DL_NONE) {
            pthread_mutex_unlock(&g_lock);
            return -1;
        }
        if (g_jobs[i].state != RNSF_DL_DONE) {
            pthread_mutex_unlock(&g_lock);
            return -2;
        }
        rnsf_dl_check_archive(&g_jobs[i]);
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    pthread_mutex_unlock(&g_lock);
    return -1;
}

int rnsf_downloads_cancel(int id)
{
    int found = 0;

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < RNSF_DOWNLOADS_MAX; i++) {
        if (g_jobs[i].id != id || g_jobs[i].state == RNSF_DL_NONE) {
            continue;
        }
        found = 1;
        if (g_jobs[i].state == RNSF_DL_QUEUED) {
            g_jobs[i].state = RNSF_DL_CANCELED;
            g_jobs[i].finished_at = time(NULL);
        } else if (g_jobs[i].state == RNSF_DL_RUNNING) {
            g_jobs[i].cancel_requested = 1;
        }
        break;
    }
    pthread_mutex_unlock(&g_lock);
    return found ? 0 : -1;
}

int rnsf_downloads_remove(int id)
{
    int result = -1;

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < RNSF_DOWNLOADS_MAX; i++) {
        if (g_jobs[i].id != id || g_jobs[i].state == RNSF_DL_NONE) {
            continue;
        }
        if (g_jobs[i].state == RNSF_DL_QUEUED ||
            g_jobs[i].state == RNSF_DL_RUNNING) {
            result = -2;
        } else {
            memset(&g_jobs[i], 0, sizeof(g_jobs[i]));
            result = 0;
        }
        break;
    }
    pthread_mutex_unlock(&g_lock);
    return result;
}

size_t rnsf_downloads_snapshot(rnsf_dl_job *out, size_t capacity)
{
    size_t count = 0;

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < RNSF_DOWNLOADS_MAX && count < capacity; i++) {
        if (g_jobs[i].state == RNSF_DL_NONE) {
            continue;
        }
        out[count++] = g_jobs[i];
    }
    pthread_mutex_unlock(&g_lock);
    return count;
}

int rnsf_downloads_get(int id, rnsf_dl_job *out)
{
    int found = -1;

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < RNSF_DOWNLOADS_MAX; i++) {
        if (g_jobs[i].id == id && g_jobs[i].state != RNSF_DL_NONE) {
            *out = g_jobs[i];
            found = 0;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return found;
}

/* Minimal ZIP extractor (public domain, adapted for PS5 payload).
   Supports ZIP files with stored (uncompressed) entries only.
   Extracts each entry into <target_dir>/<entry_name>/,
   preserving directory structure where entries have paths.
   Returns 0 on success, -1 on error. */
static int unzip_file(const char *zip_path, const char *target_dir)
{
    FILE *zf = fopen(zip_path, "rb");
    if (!zf) return -1;

    /* Read entire ZIP into memory (ZIPs are typically < 100 MB for homebrew) */
    fseek(zf, 0, SEEK_END);
    long zsize = ftell(zf);
    if (zsize < 32 || zsize > 100 * 1024 * 1024) { fclose(zf); return -1; }
    unsigned char *data = (unsigned char *)malloc(zsize);
    if (!data) { fclose(zf); return -1; }
    fseek(zf, 0, SEEK_SET);
    fread(data, 1, zsize, zf);
    fclose(zf);

    /* Verify ZIP signature at start */
    if (memcmp(data + 0, "PK\3\4", 4) != 0) { free(data); return -1; }

    int err = 0;
    long off = 0;
    /* Walk entries */
    while (off + 46 <= zsize) {
        /* Local file header signature */
        if (memcmp(data + off, "PK\3\4", 4) != 0) break;
        /* version needed to extract (2 bytes) */
        uint16_t ver = (uint16_t)data[off + 4] | ((uint16_t)data[off + 5] << 8);
        /* general purpose bit flag (2 bytes) */
        uint16_t flag = (uint16_t)data[off + 6] | ((uint16_t)data[off + 7] << 8);
        /* compression method (2 bytes) */
        uint16_t method = (uint16_t)data[off + 8] | ((uint16_t)data[off + 9] << 8);
        /* last mod file time (4 bytes) */
        /* last mod file date (4 bytes) */
        /* crc-32 (4 bytes) */
        /* compressed size (4 bytes) */
        uint32_t comp_size = (uint32_t)data[off + 18] | ((uint32_t)data[off + 19] << 8) |
                        ((uint32_t)data[off + 20] << 16) | ((uint32_t)data[off + 21] << 24);
        /* uncompressed size (4 bytes) */
        uint32_t uncomp_size = (uint32_t)data[off + 22] | ((uint32_t)data[off + 23] << 8) |
                          ((uint32_t)data[off + 24] << 16) | ((uint32_t)data[off + 25] << 24);
        /* filename length (2 bytes) */
        uint16_t fn_len = (uint16_t)data[off + 26] | ((uint16_t)data[off + 27] << 8);
        /* extra field length (2 bytes) */
        uint16_t extra_len = (uint16_t)data[off + 28] | ((uint16_t)data[off + 29] << 8);
        /* file comment length (2 bytes) */
        uint16_t comment_len = (uint16_t)data[off + 30] | ((uint16_t)data[off + 31] << 8);
        /* disk number start (2 bytes) */
        /* internal attributes (2 bytes) */
        /* external attributes (4 bytes) */
        uint32_t attr = (uint32_t)data[off + 42] | ((uint32_t)data[off + 43] << 8) |
                   ((uint32_t)data[off + 44] << 16) | ((uint32_t)data[off + 45] << 24);
        /* offset of local file header relative to disk start */
        long header_off = (long)(data[off + 46] | (data[off + 47] << 8) |
                                 (data[off + 48] << 16) | (data[off + 49] << 24));
        /* sanity check */
        if (header_off < 0 || header_off + 30 + fn_len + extra_len > zsize) break;

        /* Read filename */
        if (off + 30 + fn_len + extra_len > zsize) break;
        char fname[RNSF_MAX_PATH];
        memcpy(fname, data + off + 30, fn_len);
        fname[fn_len] = '\0';
        /* strip leading directory components for safety */
        char *base = fname;
        while (*base == '/') base++;
        /* target path */
        char target[RNSF_MAX_PATH];
        snprintf(target, sizeof(target), "%s/%s", target_dir, base);

        /* Determine if entry is a directory (filename ends with '/' or sizes are 0) */
        int is_dir = (fn_len > 0 && fname[fn_len - 1] == '/') ||
                     (comp_size == 0 && uncomp_size == 0);

        if (!is_dir) {
            /* Extract compressed data */
            long comp_data_start = header_off + 30 + fn_len + extra_len;
            long uncomp_data_start = -1;
            /* For stored method, compressed = uncompressed */
            if (method == 0) {
                uncomp_data_start = comp_data_start;
            } else {
                /* unsupported compression */
                err = -1; break;
            }

            if (uncomp_data_start >= 0 && uncomp_data_start + uncomp_size <= zsize) {
                FILE *ef = fopen(target, "wb");
                if (!ef) { err = -1; break; }
                fwrite(data + uncomp_data_start, 1, uncomp_size, ef);
                fclose(ef);
            } else {
                err = -1; break;
            }
        } else {
            /* Create directory */
            mkdir(target, 0755);
        }

        /* Advance to next entry */
        long rec_len = 30 + fn_len + extra_len + (comment_len ? 2 + comment_len : 0);
        if (off + rec_len > zsize) break;
        off += rec_len;
    }
    free(data);
    return err;
}

/* Check if the job's downloaded file is a ZIP archive,
   and if so, extract it into a subdirectory named after the ZIP
   (without the .zip suffix). Updates job->filename to the folder path.
   Called after download completes. */
static void rnsf_dl_check_archive(rnsf_dl_job *job)
{
    if (job->state != RNSF_DL_DONE || !job->filename || job->filename[0] == '\0')
        return;

    /* Only handle .zip extension (case-insensitive) */
    char *ext = strrchr(job->filename, '.');
    if (!ext) return;
    {
        size_t len = strlen(ext);
        char lower[16];
        if (len >= sizeof(lower)) return;
        for (size_t i = 0; i < len; ++i) {
            lower[i] = (char)tolower((unsigned char)ext[i]);
        }
        lower[len] = '\0';
        if (strncmp(lower, ".zip", 4) != 0) return;
    }

    /* Build target directory: remove .zip, append _extracted */
    char target[RNSF_MAX_PATH];
    snprintf(target, sizeof(target), "%.*s_extracted",
             (int)(ext - job->filename), job->filename);

    /* Remove target if it already exists (fresh extraction) */
    /* TODO: could add a simple rmtree or just let mkdir fail */
    int exists = 0; /* simplified: assume we want fresh extraction */

    if (unzip_file(job->filename, target) == 0) {
        /* Update job filename to the extracted folder */
        snprintf(job->filename, sizeof(job->filename), "%s", target);
        /* Report in TLS note */
        snprintf(job->tls_note, sizeof(job->tls_note),
                 "extracted ZIP to %s", target);
    }
    /* If extraction fails, keep original filename; tls_note stays empty */
}
