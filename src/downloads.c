#include "downloads.h"
#include "tls.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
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
#define RNSF_PROXY_SPEC_MAX 400

typedef struct {
    int tls;
    char host[256];
    char port[8];
    char target[1024];
} rnsf_url;

typedef struct {
    int fd;
    rnsf_tls *tls;
    int proxy_plain;                  /* request must use absolute-form URI */
    char proxy_auth[RNSF_PROXY_AUTH_MAX]; /* Proxy-Authorization value or "" */
} rnsf_conn;

typedef struct {
    char spec[RNSF_PROXY_SPEC_MAX];   /* original spec, for persistence */
    char host[RNSF_PROXY_HOST_MAX];
    char port[8];
    char auth_b64[RNSF_PROXY_AUTH_MAX]; /* "" when the proxy needs no auth */
} rnsf_proxy_entry;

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
static pthread_mutex_t g_proxy_lock = PTHREAD_MUTEX_INITIALIZER;
static rnsf_dl_job g_jobs[RNSF_DOWNLOADS_MAX];
static pthread_t g_worker;
static int g_next_id = 1;
static atomic_int g_ready = ATOMIC_VAR_INIT(0);
static char g_root[512] = "downloads";
static char g_journal_path[608];
static char g_proxy_path[608];
static rnsf_proxy_entry g_proxies[RNSF_PROXY_MAX_ENTRIES];
static int g_proxy_count = 0;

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
    return rnsf_downloads_available() ? g_root : "downloads";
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

/*
 * The 16 KB userspace read buffer is not the throughput limit; the TCP receive
 * window is. On a high-latency path (a console fetching from a host on another
 * continent) the default window can hold a transfer to a few hundred KB/s.
 * Enlarge the socket buffers *before* connect so the handshake negotiates a
 * window scale large enough for the bandwidth-delay product.
 */
static void set_socket_buffers(int fd)
{
    int size = 4 * 1024 * 1024;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
}

/* ------------------------------------------------------------------ */
/* Optional HTTP proxy pool for download traffic                       */
/* ------------------------------------------------------------------ */

static void proxy_trim(const char **text, size_t *length)
{
    while (*length > 0) {
        char first = (*text)[0];
        if (first != ' ' && first != '\t' && first != '\r' && first != '\n') {
            break;
        }
        (*text)++;
        (*length)--;
    }
    while (*length > 0) {
        char last = (*text)[*length - 1];
        if (last != ' ' && last != '\t' && last != '\r' && last != '\n') {
            break;
        }
        (*length)--;
    }
}

static int proxy_base64(const char *input, size_t length,
                        char *output, size_t cap)
{
    static const char table[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t needed = 4 * ((length + 2) / 3);
    size_t written = 0;

    if (needed + 1 > cap) {
        return -1;
    }
    for (size_t i = 0; i < length; i += 3) {
        unsigned int value = (unsigned int)(unsigned char)input[i] << 16;
        int have = 1;
        if (i + 1 < length) {
            value |= (unsigned int)(unsigned char)input[i + 1] << 8;
            have++;
        }
        if (i + 2 < length) {
            value |= (unsigned int)(unsigned char)input[i + 2];
            have++;
        }
        output[written++] = table[(value >> 18) & 63];
        output[written++] = table[(value >> 12) & 63];
        output[written++] = have >= 2 ? table[(value >> 6) & 63] : '=';
        output[written++] = have >= 3 ? table[value & 63] : '=';
    }
    output[written] = '\0';
    return 0;
}

static int proxy_parse_entry(const char *text, size_t length,
                             rnsf_proxy_entry *out,
                             char *err, size_t err_size)
{
    const char *cursor = text;
    const char *authority;
    const char *credentials = NULL;
    size_t credentials_length = 0;
    size_t authority_length;
    size_t host_length;
    const char *port_start;
    size_t port_length;
    char credentials_text[256] = {0};

    memset(out, 0, sizeof(*out));
    proxy_trim(&cursor, &length);
    if (length == 0) {
        snprintf(err, err_size, "proxy entry is empty");
        return -1;
    }
    if (length >= sizeof(out->spec)) {
        snprintf(err, err_size, "proxy entry is too long");
        return -1;
    }

    authority = cursor;
    authority_length = length;
    if (authority_length >= 7 && ascii_equal_ci(authority, "http://", 7)) {
        authority += 7;
        authority_length -= 7;
    } else {
        for (size_t i = 0; i + 3 <= authority_length && i < 16; i++) {
            if (authority[i] == ':' && authority[i + 1] == '/' &&
                authority[i + 2] == '/') {
                snprintf(err, err_size,
                         "only plain http:// proxies are supported");
                return -1;
            }
        }
    }

    for (size_t i = 0; i < authority_length; i++) {
        if (authority[i] == '@') {
            credentials = authority;
            credentials_length = i;
        }
    }
    if (credentials != NULL) {
        if (credentials_length == 0) {
            snprintf(err, err_size, "proxy credentials are empty");
            return -1;
        }
        if (credentials_length >= sizeof(credentials_text)) {
            snprintf(err, err_size, "proxy credentials are too long");
            return -1;
        }
        memcpy(credentials_text, credentials, credentials_length);
        credentials_text[credentials_length] = '\0';
        for (size_t i = 0; i < credentials_length; i++) {
            unsigned char c = (unsigned char)credentials_text[i];
            if (c < 0x20 || c == 0x7f) {
                snprintf(err, err_size,
                         "proxy credentials contain a control character");
                return -1;
            }
        }
        if (proxy_base64(credentials_text, credentials_length,
                         out->auth_b64, sizeof(out->auth_b64)) != 0) {
            snprintf(err, err_size, "proxy credentials are too long");
            return -1;
        }
        authority += credentials_length + 1;
        authority_length -= credentials_length + 1;
    }

    if (authority_length == 0) {
        snprintf(err, err_size, "proxy address is empty");
        return -1;
    }

    if (authority[0] == '[') {
        const char *close = (const char *)memchr(authority, ']', authority_length);
        if (close == NULL) {
            snprintf(err, err_size, "malformed IPv6 proxy address");
            return -1;
        }
        host_length = (size_t)(close - authority - 1);
        if (host_length == 0 || host_length >= sizeof(out->host)) {
            snprintf(err, err_size, "proxy host is too long");
            return -1;
        }
        memcpy(out->host, authority + 1, host_length);
        out->host[host_length] = '\0';
        if (close + 1 >= authority + authority_length || close[1] != ':') {
            snprintf(err, err_size, "proxy address must include a port");
            return -1;
        }
        port_start = close + 2;
    } else {
        const char *colon = (const char *)memchr(authority, ':', authority_length);
        if (colon == NULL) {
            snprintf(err, err_size, "proxy address must look like host:port");
            return -1;
        }
        if (memchr(colon + 1, ':', (size_t)((authority + authority_length) -
                                            (colon + 1))) != NULL) {
            snprintf(err, err_size, "bracket IPv6 proxy addresses like [::1]:8080");
            return -1;
        }
        host_length = (size_t)(colon - authority);
        if (host_length == 0 || host_length >= sizeof(out->host)) {
            snprintf(err, err_size, "proxy host is too long");
            return -1;
        }
        memcpy(out->host, authority, host_length);
        out->host[host_length] = '\0';
        port_start = colon + 1;
    }

    for (size_t i = 0; i < host_length; i++) {
        unsigned char c = (unsigned char)out->host[i];
        if (c <= 0x20 || c == 0x7f || c == '/' || c == '\\') {
            snprintf(err, err_size, "proxy host contains an invalid character");
            return -1;
        }
    }

    port_length = (size_t)((authority + authority_length) - port_start);
    if (port_length == 0 || port_length >= sizeof(out->port)) {
        snprintf(err, err_size, "proxy port is invalid");
        return -1;
    }
    for (size_t i = 0; i < port_length; i++) {
        if (port_start[i] < '0' || port_start[i] > '9') {
            snprintf(err, err_size, "proxy port is invalid");
            return -1;
        }
    }
    memcpy(out->port, port_start, port_length);
    out->port[port_length] = '\0';
    {
        long value = strtol(out->port, NULL, 10);
        if (value <= 0 || value > 65535) {
            snprintf(err, err_size, "proxy port is invalid");
            return -1;
        }
    }

    memcpy(out->spec, cursor, length);
    out->spec[length] = '\0';

    return 0;
}

static void proxy_save(void)
{
    char data[RNSF_PROXY_MAX_ENTRIES * (RNSF_PROXY_SPEC_MAX + 1) + 8];
    char temporary[sizeof(g_proxy_path) + 8];
    size_t used = 0;
    int fd;
    FILE *file;

    if (g_proxy_path[0] == '\0') {
        return;
    }
    pthread_mutex_lock(&g_proxy_lock);
    for (int i = 0; i < g_proxy_count; i++) {
        size_t length = strlen(g_proxies[i].spec);
        if (used + length + 2 >= sizeof(data)) {
            break;
        }
        memcpy(data + used, g_proxies[i].spec, length);
        used += length;
        data[used++] = '\n';
    }
    pthread_mutex_unlock(&g_proxy_lock);
    data[used] = '\0';

    if (snprintf(temporary, sizeof(temporary), "%s.tmp", g_proxy_path) >=
        (int)sizeof(temporary)) {
        return;
    }
    fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        return;
    }
    file = fdopen(fd, "wb");
    if (file == NULL) {
        close(fd);
        return;
    }
    if ((used > 0 && fwrite(data, 1, used, file) != used) ||
        fflush(file) != 0 || fsync(fileno(file)) != 0) {
        (void)fclose(file);
        (void)remove(temporary);
        return;
    }
    if (fclose(file) != 0) {
        (void)remove(temporary);
        return;
    }
    (void)rename(temporary, g_proxy_path);
}

static int proxy_apply(const char *spec, int persist,
                       char *err, size_t err_size)
{
    rnsf_proxy_entry parsed[RNSF_PROXY_MAX_ENTRIES] = {0};
    const char *cursor = spec != NULL ? spec : "";
    const char *whole = cursor;
    size_t whole_length = strlen(cursor);
    int count = 0;

    if (err != NULL && err_size > 0) {
        err[0] = '\0';
    }
    proxy_trim(&whole, &whole_length);
    if (whole_length == 0 ||
        (whole_length == 4 && ascii_equal_ci(whole, "none", 4)) ||
        (whole_length == 3 && ascii_equal_ci(whole, "off", 3)) ||
        (whole_length == 6 && ascii_equal_ci(whole, "direct", 6))) {
        pthread_mutex_lock(&g_proxy_lock);
        g_proxy_count = 0;
        pthread_mutex_unlock(&g_proxy_lock);
        if (persist) {
            proxy_save();
        }
        return 0;
    }

    for (;;) {
        const char *token = cursor;
        size_t length;

        while (*cursor != '\0' && *cursor != ',' &&
               *cursor != '\n' && *cursor != '\r') {
            cursor++;
        }
        length = (size_t)(cursor - token);
        {
            const char *trimmed = token;
            proxy_trim(&trimmed, &length);
            if (length > 0) {
                if (count >= RNSF_PROXY_MAX_ENTRIES) {
                    snprintf(err, err_size,
                             "at most %d proxies are supported",
                             RNSF_PROXY_MAX_ENTRIES);
                    return -1;
                }
                if (proxy_parse_entry(trimmed, length, &parsed[count],
                                      err, err_size) != 0) {
                    return -1;
                }
                count++;
            }
        }
        if (*cursor == '\0') {
            break;
        }
        cursor++;
    }

    pthread_mutex_lock(&g_proxy_lock);
    if (count > 0) {
        memcpy(g_proxies, parsed, sizeof(parsed[0]) * (size_t)count);
    }
    g_proxy_count = count;
    pthread_mutex_unlock(&g_proxy_lock);
    if (persist) {
        proxy_save();
    }
    return 0;
}

static void proxy_load_file(void)
{
    char buffer[4096];
    char err[128];
    ssize_t count;
    int fd = open(g_proxy_path, O_RDONLY);

    if (fd < 0) {
        return;
    }
    count = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    if (count <= 0) {
        return;
    }
    buffer[count] = '\0';
    (void)proxy_apply(buffer, 0, err, sizeof(err));
}

static void proxy_choose_path(void)
{
    size_t length = strlen(g_journal_path);
    const char *slash = NULL;

    if (length == 0 || length >= sizeof(g_proxy_path)) {
        snprintf(g_proxy_path, sizeof(g_proxy_path), "proxy.conf");
        return;
    }
    for (size_t i = 0; i < length; i++) {
        if (g_journal_path[i] == '/') {
            slash = g_journal_path + i;
        }
    }
    if (slash != NULL) {
        int directory_length = (int)(slash - g_journal_path);
        snprintf(g_proxy_path, sizeof(g_proxy_path), "%.*s/proxy.conf",
                 directory_length, g_journal_path);
    } else {
        snprintf(g_proxy_path, sizeof(g_proxy_path), "proxy.conf");
    }
}

static void proxy_load_configured(void)
{
    const char *env = getenv("RNSF_DOWNLOAD_PROXY");
    char err[128];

    if (env == NULL || env[0] == '\0') {
        env = getenv("RNSF_PROXY_LIST");
    }
    if (env != NULL && env[0] != '\0') {
        if (proxy_apply(env, 1, err, sizeof(err)) == 0) {
            return;
        }
    }
    proxy_load_file();
}

int rnsf_downloads_set_proxy(const char *spec, char *err, size_t err_size)
{
    return proxy_apply(spec, 1, err, err_size);
}

int rnsf_downloads_proxy_count(void)
{
    int count;
    pthread_mutex_lock(&g_proxy_lock);
    count = g_proxy_count;
    pthread_mutex_unlock(&g_proxy_lock);
    return count;
}

int rnsf_downloads_proxy_get(int index, char *host, size_t host_cap,
                             char *port, size_t port_cap, int *has_auth)
{
    int result = -1;

    pthread_mutex_lock(&g_proxy_lock);
    if (index >= 0 && index < g_proxy_count) {
        snprintf(host, host_cap, "%s", g_proxies[index].host);
        snprintf(port, port_cap, "%s", g_proxies[index].port);
        if (has_auth != NULL) {
            *has_auth = g_proxies[index].auth_b64[0] != '\0';
        }
        result = 0;
    }
    pthread_mutex_unlock(&g_proxy_lock);
    return result;
}

/* Pick a stable proxy for one job (same egress IP for every retry/redirect). */
static int proxy_pick(rnsf_proxy_entry *out, int job_id)
{
    int index;

    pthread_mutex_lock(&g_proxy_lock);
    if (g_proxy_count <= 0) {
        pthread_mutex_unlock(&g_proxy_lock);
        return 0;
    }
    index = job_id > 0 ? job_id % g_proxy_count : 0;
    *out = g_proxies[index];
    pthread_mutex_unlock(&g_proxy_lock);
    return 1;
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
/* Durable job journal                                                  */
/* ------------------------------------------------------------------ */
/*
 * Jobs live in process memory, but the payload can be replaced or killed at
 * any moment. A small versioned JSON journal next to the download root keeps
 * the queue and each job's staged `.part` name on disk so a restarted payload
 * can restore its jobs and continue an interrupted transfer with HTTP Range.
 * Writes go through a temporary file and rename; callers hold g_lock.
 */

#define RNSF_JOURNAL_VERSION 1
#define RNSF_JOURNAL_READ_MAX (256 * 1024)

static void journal_write_string(FILE *file, const char *value)
{
    fputc('"', file);
    for (const unsigned char *cursor = (const unsigned char *)value;
         *cursor != '\0'; cursor++) {
        switch (*cursor) {
        case '"': (void)fputs("\\\"", file); break;
        case '\\': (void)fputs("\\\\", file); break;
        case '\n': (void)fputs("\\n", file); break;
        case '\r': (void)fputs("\\r", file); break;
        case '\t': (void)fputs("\\t", file); break;
        default:
            if (*cursor < 0x20) {
                (void)fprintf(file, "\\u%04x", (unsigned int)*cursor);
            } else {
                (void)fputc((int)*cursor, file);
            }
            break;
        }
    }
    fputc('"', file);
}

static void journal_save_locked(void)
{
    char temporary[sizeof(g_journal_path) + 8];
    FILE *file;
    int first = 1;

    if (g_journal_path[0] == '\0') {
        return;
    }
    if (snprintf(temporary, sizeof(temporary), "%s.tmp", g_journal_path) >=
        (int)sizeof(temporary)) {
        return;
    }
    file = fopen(temporary, "wb");
    if (file == NULL) {
        return;
    }

    (void)fprintf(file, "{\n  \"version\": %d,\n  \"next_id\": %d,\n  \"jobs\": [\n",
                  RNSF_JOURNAL_VERSION, g_next_id);
    for (int i = 0; i < RNSF_DOWNLOADS_MAX; i++) {
        rnsf_dl_job *job = &g_jobs[i];
        if (job->state == RNSF_DL_NONE) {
            continue;
        }
        if (!first) {
            (void)fputs(",\n", file);
        }
        first = 0;
        (void)fprintf(file, "    {\"id\":%d,\"state\":", job->id);
        journal_write_string(file, rnsf_dl_state_name(job->state));
        (void)fputs(",\"url\":", file);
        journal_write_string(file, job->url);
        (void)fputs(",\"filename\":", file);
        journal_write_string(file, job->filename);
        (void)fputs(",\"part\":", file);
        journal_write_string(file, job->part);
        (void)fprintf(file,
                      ",\"bytes_done\":%lld,\"bytes_total\":%lld,"
                      "\"resumed_from\":%lld,\"tls\":%d,"
                      "\"created_at\":%lld,\"finished_at\":%lld,",
                      job->bytes_done, job->bytes_total, job->resumed_from,
                      job->tls, (long long)job->created_at,
                      (long long)job->finished_at);
        (void)fputs("\"tls_note\":", file);
        journal_write_string(file, job->tls_note);
        (void)fputs(",\"error\":", file);
        journal_write_string(file, job->error);
        (void)fputc('}', file);
    }
    (void)fputs("\n  ]\n}\n", file);

    if (fflush(file) != 0) {
        (void)fclose(file);
        (void)remove(temporary);
        return;
    }
    (void)fsync(fileno(file));
    if (fclose(file) != 0) {
        (void)remove(temporary);
        return;
    }
    (void)rename(temporary, g_journal_path);
}

static void journal_save(void)
{
    pthread_mutex_lock(&g_lock);
    journal_save_locked();
    pthread_mutex_unlock(&g_lock);
}

/* Locate `"key"` in one serialized object and return the value start. */
static const char *journal_value_for(const char *object, const char *key)
{
    char pattern[48];
    const char *match;

    if (snprintf(pattern, sizeof(pattern), "\"%s\"", key) >=
        (int)sizeof(pattern)) {
        return NULL;
    }
    match = strstr(object, pattern);
    if (match == NULL) {
        return NULL;
    }
    match += strlen(pattern);
    while (*match == ' ' || *match == '\t') {
        match++;
    }
    if (*match != ':') {
        return NULL;
    }
    return match + 1;
}

static int journal_read_string(const char *object, const char *key,
                               char *out, size_t cap, int *present)
{
    const char *value = journal_value_for(object, key);
    size_t written = 0;

    *present = 0;
    out[0] = '\0';
    if (value == NULL) {
        return 0;
    }
    while (*value == ' ' || *value == '\t') {
        value++;
    }
    if (strncmp(value, "null", 4) == 0) {
        return 0;
    }
    if (*value != '"') {
        return -1;
    }
    value++;
    while (*value != '\0' && *value != '"') {
        unsigned char decoded = (unsigned char)*value;
        if (decoded == '\\') {
            value++;
            switch (*value) {
            case '"': decoded = '"'; break;
            case '\\': decoded = '\\'; break;
            case '/': decoded = '/'; break;
            case 'n': decoded = '\n'; break;
            case 'r': decoded = '\r'; break;
            case 't': decoded = '\t'; break;
            case 'u':
                if (hex_value(value[1]) < 0 || hex_value(value[2]) < 0 ||
                    hex_value(value[3]) < 0 || hex_value(value[4]) < 0) {
                    return -1;
                }
                decoded = (unsigned char)(hex_value(value[1]) * 16 +
                                          hex_value(value[2]));
                value += 4;
                break;
            case '\0':
                return -1;
            default:
                return -1;
            }
        }
        if (written + 1 >= cap) {
            return -1;
        }
        out[written++] = (char)decoded;
        value++;
    }
    if (*value != '"') {
        return -1;
    }
    out[written] = '\0';
    *present = 1;
    return 0;
}

static int journal_read_number(const char *object, const char *key,
                               long long *out, int *present)
{
    const char *value = journal_value_for(object, key);
    char *end = NULL;
    long long parsed;

    *present = 0;
    if (value == NULL) {
        return 0;
    }
    while (*value == ' ' || *value == '\t') {
        value++;
    }
    errno = 0;
    parsed = strtoll(value, &end, 10);
    if (errno != 0 || end == value) {
        return -1;
    }
    *out = parsed;
    *present = 1;
    return 0;
}

static rnsf_dl_state journal_state_from_name(const char *name)
{
    if (strcmp(name, "queued") == 0) return RNSF_DL_QUEUED;
    if (strcmp(name, "running") == 0) return RNSF_DL_QUEUED;
    if (strcmp(name, "done") == 0) return RNSF_DL_DONE;
    if (strcmp(name, "error") == 0) return RNSF_DL_ERROR;
    if (strcmp(name, "canceled") == 0) return RNSF_DL_CANCELED;
    return RNSF_DL_NONE;
}

static void journal_load(void)
{
    FILE *file;
    char *data;
    size_t length;
    char *cursor;
    int max_id = 0;
    long long stored_next_id = 0;
    int present = 0;

    if (g_journal_path[0] == '\0') {
        return;
    }
    file = fopen(g_journal_path, "rb");
    if (file == NULL) {
        return;
    }
    data = (char *)malloc(RNSF_JOURNAL_READ_MAX + 1);
    if (data == NULL) {
        (void)fclose(file);
        return;
    }
    length = fread(data, 1, RNSF_JOURNAL_READ_MAX, file);
    data[length] = '\0';
    (void)fclose(file);

    if (journal_read_number(data, "next_id", &stored_next_id, &present) != 0 ||
        !present) {
        stored_next_id = 0;
    }

    /* Each job is a single line object with no nested braces. */
    cursor = data;
    while ((cursor = strchr(cursor, '{')) != NULL) {
        char *end = strchr(cursor, '}');
        char saved;
        char url[RNSF_DOWNLOAD_URL_MAX];
        char name[RNSF_DOWNLOAD_NAME_MAX];
        char state_name[24];
        char part[RNSF_DOWNLOAD_NAME_MAX + 8];
        char note[RNSF_DOWNLOAD_NOTE_MAX];
        char error[RNSF_DOWNLOAD_ERR_MAX];
        long long id = 0;
        long long bytes_done = 0;
        long long bytes_total = -1;
        long long resumed_from = 0;
        long long tls = -1;
        long long created_at = 0;
        long long finished_at = 0;
        int ok = 1;
        int has = 0;
        rnsf_dl_job *job;
        rnsf_url parsed;
        char parse_error[RNSF_DOWNLOAD_ERR_MAX];
        int slot = -1;

        if (end == NULL) {
            break;
        }
        saved = end[1];
        end[1] = '\0';

        if (journal_read_number(cursor, "id", &id, &has) != 0 || !has ||
            id < 1 || id > 1000000000LL) {
            ok = 0;
        }
        if (ok && (journal_read_string(cursor, "state", state_name,
                                       sizeof(state_name), &has) != 0 || !has)) {
            ok = 0;
        }
        if (ok && (journal_read_string(cursor, "url", url, sizeof(url), &has) != 0 ||
                   !has || url[0] == '\0')) {
            ok = 0;
        }
        if (ok && (journal_read_string(cursor, "filename", name, sizeof(name),
                                       &has) != 0 || !has)) {
            ok = 0;
        }
        if (ok) {
            (void)journal_read_string(cursor, "part", part, sizeof(part), &has);
            if (!has) {
                part[0] = '\0';
            }
            (void)journal_read_string(cursor, "tls_note", note, sizeof(note), &has);
            if (!has) {
                note[0] = '\0';
            }
            (void)journal_read_string(cursor, "error", error, sizeof(error), &has);
            if (!has) {
                error[0] = '\0';
            }
            (void)journal_read_number(cursor, "bytes_done", &bytes_done, &has);
            (void)journal_read_number(cursor, "bytes_total", &bytes_total, &has);
            (void)journal_read_number(cursor, "resumed_from", &resumed_from, &has);
            (void)journal_read_number(cursor, "tls", &tls, &has);
            (void)journal_read_number(cursor, "created_at", &created_at, &has);
            (void)journal_read_number(cursor, "finished_at", &finished_at, &has);
        }

        end[1] = saved;

        if (ok) {
            rnsf_dl_state state = journal_state_from_name(state_name);
            if (state == RNSF_DL_NONE) {
                ok = 0;
            }
            if (ok && parse_url(url, &parsed, parse_error,
                                sizeof(parse_error)) != 0) {
                ok = 0;
            }
            if (ok) {
                for (int i = 0; i < RNSF_DOWNLOADS_MAX; i++) {
                    if (g_jobs[i].state == RNSF_DL_NONE) {
                        slot = i;
                        break;
                    }
                }
                if (slot < 0) {
                    ok = 0;
                }
            }
            if (ok) {
                job = &g_jobs[slot];
                memset(job, 0, sizeof(*job));
                job->id = (int)id;
                job->state = state;
                snprintf(job->url, sizeof(job->url), "%s", url);
                sanitize_filename(name, job->filename, sizeof(job->filename));
                if (part[0] != '\0' && strchr(part, '/') == NULL) {
                    sanitize_filename(part, job->part, sizeof(job->part));
                }
                job->bytes_done = bytes_done > 0 ? bytes_done : 0;
                job->bytes_total = bytes_total >= -1 ? bytes_total : -1;
                job->resumed_from = resumed_from > 0 ? resumed_from : 0;
                job->tls = (tls == 1) ? 1 : (tls == 0 ? 0 : -1);
                job->created_at = (time_t)created_at;
                job->finished_at = (time_t)finished_at;
                snprintf(job->tls_note, sizeof(job->tls_note), "%s", note);
                snprintf(job->error, sizeof(job->error), "%s", error);
                if ((int)id > max_id) {
                    max_id = (int)id;
                }
            }
        }

        cursor = end + 1;
    }

    free(data);
    if (stored_next_id > (long long)max_id + 1) {
        g_next_id = (int)stored_next_id;
    } else {
        g_next_id = max_id + 1;
    }
}

static void journal_choose_path(void)
{
    const char *env = getenv("RNSF_JOB_JOURNAL");
    char parent[sizeof(g_journal_path)];
    char *slash;

    g_journal_path[0] = '\0';
    if (env != NULL && env[0] != '\0') {
        snprintf(g_journal_path, sizeof(g_journal_path), "%s", env);
    } else {
        snprintf(g_journal_path, sizeof(g_journal_path),
                 "%s/../download-jobs.json", g_root);
    }

    snprintf(parent, sizeof(parent), "%s", g_journal_path);
    slash = strrchr(parent, '/');
    if (slash != NULL) {
        *slash = '\0';
        if (parent[0] != '\0') {
            (void)mkdirs(parent);
        }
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

static int open_socket(const char *host, const char *port,
                       char *err, size_t err_size)
{
    struct addrinfo hints;
    struct addrinfo *results = NULL;
    struct addrinfo *current;
    int fd = -1;
    int gai;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    gai = getaddrinfo(host, port, &hints, &results);
    if (gai != 0) {
        snprintf(err, err_size, "cannot resolve host: %s", gai_strerror(gai));
        return -1;
    }

    for (current = results; current != NULL; current = current->ai_next) {
        fd = socket(current->ai_family, current->ai_socktype, current->ai_protocol);
        if (fd < 0) {
            continue;
        }
        set_socket_buffers(fd);
        if (connect_timeout(fd, current->ai_addr, current->ai_addrlen) == 0) {
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(results);

    if (fd < 0) {
        snprintf(err, err_size, "cannot connect to %.150s:%.6s", host, port);
        return -1;
    }
    set_timeout(fd);
    return fd;
}

static int open_connection(const rnsf_url *url, char *err, size_t err_size)
{
    return open_socket(url->host, url->port, err, err_size);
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

static int proxy_tunnel(rnsf_conn *conn, const rnsf_url *url,
                        const rnsf_proxy_entry *proxy,
                        char *err, size_t err_size);

static int conn_open(rnsf_conn *conn, const rnsf_url *url, int job_id,
                     char *err, size_t err_size, char *note, size_t note_size)
{
    rnsf_proxy_entry proxy = {0};
    int use_proxy;

    memset(conn, 0, sizeof(*conn));
    conn->fd = -1;

    use_proxy = proxy_pick(&proxy, job_id);
    if (use_proxy) {
        conn->proxy_plain = url->tls ? 0 : 1;
        memcpy(conn->proxy_auth, proxy.auth_b64, sizeof(conn->proxy_auth));
        conn->fd = open_socket(proxy.host, proxy.port, err, err_size);
        if (conn->fd < 0) {
            snprintf(err, err_size, "cannot reach the download proxy %.150s:%.6s",
                     proxy.host, proxy.port);
            return -1;
        }
        if (url->tls && proxy_tunnel(conn, url, &proxy, err, err_size) != 0) {
            conn_close(conn);
            return -1;
        }
    } else {
        conn->fd = open_connection(url, err, err_size);
        if (conn->fd < 0) {
            return -1;
        }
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

/*
 * Ask an HTTP proxy to open a tunnel to the TLS target, then return control so
 * the caller can run its TLS handshake over the same socket. SNI and
 * certificate checks still use the real target host, so HTTPS stays verified.
 */
static int proxy_tunnel(rnsf_conn *conn, const rnsf_url *url,
                        const rnsf_proxy_entry *proxy,
                        char *err, size_t err_size)
{
    char authority[300];
    char request[900];
    char response[4096];
    size_t used = 0;
    int written;
    int terminated = 0;

    if (strchr(url->host, ':') != NULL) {
        written = snprintf(authority, sizeof(authority), "[%s]:%s",
                           url->host, url->port);
    } else {
        written = snprintf(authority, sizeof(authority), "%s:%s",
                           url->host, url->port);
    }
    if (written <= 0 || written >= (int)sizeof(authority)) {
        snprintf(err, err_size, "proxy tunnel target is too long");
        return -1;
    }

    if (proxy->auth_b64[0] != '\0') {
        written = snprintf(request, sizeof(request),
                           "CONNECT %s HTTP/1.1\r\n"
                           "Host: %s\r\n"
                           "Proxy-Connection: keep-alive\r\n"
                           "Proxy-Authorization: Basic %s\r\n"
                           "\r\n",
                           authority, authority, proxy->auth_b64);
    } else {
        written = snprintf(request, sizeof(request),
                           "CONNECT %s HTTP/1.1\r\n"
                           "Host: %s\r\n"
                           "Proxy-Connection: keep-alive\r\n"
                           "\r\n",
                           authority, authority);
    }
    if (written <= 0 || written >= (int)sizeof(request)) {
        snprintf(err, err_size, "proxy request is too long");
        return -1;
    }
    if (conn_write_all(conn, request, (size_t)written, err, err_size) < 0) {
        if (err[0] == '\0') {
            snprintf(err, err_size, "could not send the proxy CONNECT request");
        }
        return -1;
    }

    while (used + 1 < sizeof(response)) {
        ssize_t count = conn_read(conn, response + used,
                                  sizeof(response) - 1 - used,
                                  err, err_size);
        if (count == -2) {
            snprintf(err, err_size, "proxy CONNECT timed out");
            return -1;
        }
        if (count <= 0) {
            if (err[0] == '\0') {
                snprintf(err, err_size, "proxy closed the connection");
            }
            return -1;
        }
        used += (size_t)count;
        response[used] = '\0';
        if (strstr(response, "\r\n\r\n") != NULL ||
            strstr(response, "\n\n") != NULL) {
            terminated = 1;
            break;
        }
    }
    if (!terminated) {
        snprintf(err, err_size, "proxy response is too large");
        return -1;
    }
    if (strncmp(response, "HTTP/1.", 7) != 0) {
        snprintf(err, err_size, "unexpected response from the download proxy");
        return -1;
    }
    {
        const char *space = strchr(response, ' ');
        long status = space != NULL ? strtol(space + 1, NULL, 10) : 0;
        if (status != 200) {
            snprintf(err, err_size,
                     "download proxy refused the tunnel (HTTP %ld)",
                     status);
            return -1;
        }
    }
    /* A proxy must not send payload bytes before the TLS handshake begins. */
    {
        const char *end = strstr(response, "\r\n\r\n");
        size_t header_length;
        if (end == NULL) {
            end = strstr(response, "\n\n");
            header_length = end != NULL ? (size_t)(end - response) + 2 : used;
        } else {
            header_length = (size_t)(end - response) + 4;
        }
        if (header_length < used) {
            snprintf(err, err_size,
                     "download proxy sent data before the tunnel was ready");
            return -1;
        }
    }
    return 0;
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
                         const char *transfer_encoding, long long base_offset,
                         long long total_hint, char *err,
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
        job_add_progress(job, 0, base_offset + value);
    } else if (total_hint >= 0 && !chunked) {
        job_add_progress(job, 0, total_hint);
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

/*
 * Parse a Content-Range value. Returns 1 when the shape is understood:
 * `bytes START-END/TOTAL` sets start/end/total; `bytes * /TOTAL` leaves
 * start at -1. TOTAL may be `*` (reported as -1).
 */
static int parse_content_range(const char *value, long long *start,
                               long long *total)
{
    char *end = NULL;

    *start = -1;
    *total = -1;
    if (!ascii_equal_ci(value, "bytes", 5)) {
        return 0;
    }
    value += 5;
    while (*value == ' ' || *value == '\t') {
        value++;
    }
    if (*value == '*') {
        value++;
    } else {
        errno = 0;
        *start = strtoll(value, &end, 10);
        if (errno != 0 || end == value || *start < 0) {
            return 0;
        }
        value = end;
        if (*value != '-') {
            return 0;
        }
        value++;
        errno = 0;
        (void)strtoll(value, &end, 10);
        if (errno != 0 || end == value) {
            return 0;
        }
        value = end;
    }
    if (*value != '/') {
        return 0;
    }
    value++;
    if (*value == '*') {
        return 1;
    }
    errno = 0;
    *total = strtoll(value, &end, 10);
    if (errno != 0 || end == value || *total < 0) {
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Listing pages                                                        */
/* ------------------------------------------------------------------ */
/*
 * File hosts hand out signed, time-limited links. The listing page that leads
 * to them is stable, so a job may point at one: the payload resolves the page
 * to a direct file link just before the transfer and resolves it again when
 * the host refuses the link, which is what an expired signature looks like.
 */

#define RNSF_PAGE_MAX (256 * 1024)

static int url_looks_like_file(const char *url)
{
    static const char *const suffixes[] = {
        ".zip", ".iso", ".rar", ".7z", ".tar", ".gz", ".xz", ".bz2",
        ".chd", ".pkg", ".fpkg", ".bin", ".elf", ".pup", ".exfat",
    };
    size_t length = 0;

    while (url[length] != '\0' && url[length] != '?' && url[length] != '#') {
        length++;
    }
    for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); i++) {
        size_t suffix_length = strlen(suffixes[i]);
        if (length >= suffix_length &&
            ascii_equal_ci(url + length - suffix_length, suffixes[i],
                           suffix_length)) {
            return 1;
        }
    }
    return 0;
}

static int host_in_list(const char *list, const char *host)
{
    size_t host_length = strlen(host);
    const char *cursor = list;

    while (*cursor != '\0') {
        const char *end = strchr(cursor, ';');
        size_t length = end != NULL ? (size_t)(end - cursor) : strlen(cursor);

        if (length > 0 && length == host_length &&
            ascii_equal_ci(cursor, host, length)) {
            return 1;
        }
        if (end == NULL) {
            break;
        }
        cursor = end + 1;
    }
    return 0;
}

/* A listing page, not a file: RomsFun, any /download/ page, or a host in
 * RNSF_LINK_PAGE_HOSTS (the host smoke test uses that). */
static int url_points_to_listing(const rnsf_url *url)
{
    const char *extra = getenv("RNSF_LINK_PAGE_HOSTS");
    size_t host_length = strlen(url->host);

    if (url_looks_like_file(url->target)) {
        return 0;
    }
    if ((host_length == 11 && ascii_equal_ci(url->host, "romsfun.com", 11)) ||
        (host_length > 12 &&
         ascii_equal_ci(url->host + host_length - 12, ".romsfun.com", 12))) {
        return 1;
    }
    if (strstr(url->target, "/download/") != NULL) {
        return 1;
    }
    return extra != NULL && extra[0] != '\0' && host_in_list(extra, url->host);
}

static int url_host_is_skipped(const char *url)
{
    static const char *const skipped[] = {
        "romsfun.com", "gmpg.org", "yoast.com", "w3.org", "s.w.org",
        "googletagmanager.com", "google.", "gravatar.com", "cloudflare",
        "facebook.com", "twitter.com",
    };
    const char *authority = strstr(url, "://");
    char host[256];
    size_t length = 0;

    if (authority == NULL) {
        return 0;
    }
    authority += 3;
    while (authority[length] != '\0' && authority[length] != '/' &&
           authority[length] != '?' && length + 1 < sizeof(host)) {
        host[length] = (char)tolower((unsigned char)authority[length]);
        length++;
    }
    host[length] = '\0';
    for (size_t i = 0; i < sizeof(skipped) / sizeof(skipped[0]); i++) {
        if (strstr(host, skipped[i]) != NULL) {
            return 1;
        }
    }
    return 0;
}

/* Find the first archive link on a listing page. Returns 1 when found. */
static int page_file_link(const char *page, char *out, size_t cap)
{
    const char *cursor = page;

    while ((cursor = strstr(cursor, "http")) != NULL) {
        char candidate[RNSF_DOWNLOAD_URL_MAX];
        size_t length = 0;
        size_t written = 0;

        if (strncmp(cursor, "https://", 8) != 0 &&
            strncmp(cursor, "http://", 7) != 0) {
            cursor += 4;
            continue;
        }
        while (cursor[length] != '\0' && written + 1 < sizeof(candidate)) {
            char c = cursor[length];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '"' ||
                c == '\'' || c == '<' || c == '>' || c == '\\' || c == ')' ||
                c == ']') {
                break;
            }
            if (strncmp(cursor + length, "&amp;", 5) == 0) {
                candidate[written++] = '&';
                length += 5;
                continue;
            }
            candidate[written++] = c;
            length++;
        }
        candidate[written] = '\0';
        cursor += length > 0 ? length : 4;

        if (written < 8 || !url_looks_like_file(candidate) ||
            url_host_is_skipped(candidate)) {
            continue;
        }
        snprintf(out, cap, "%s", candidate);
        return 1;
    }
    return 0;
}

static int format_host_header(const rnsf_url *url, char *out, size_t cap)
{
    int include_port = (url->tls && strcmp(url->port, "443") != 0) ||
                       (!url->tls && strcmp(url->port, "80") != 0);
    int written;

    if (strchr(url->host, ':') != NULL) {
        written = include_port
            ? snprintf(out, cap, "[%s]:%s", url->host, url->port)
            : snprintf(out, cap, "[%s]", url->host);
    } else {
        written = include_port
            ? snprintf(out, cap, "%s:%s", url->host, url->port)
            : snprintf(out, cap, "%s", url->host);
    }
    return (written > 0 && written < (int)cap) ? 0 : -1;
}

/*
 * Plain HTTP requests sent through a proxy use the absolute-form request
 * target ("http://host/path"); direct requests and tunnelled HTTPS keep the
 * usual origin-form path.
 */
static int proxy_request_target(const rnsf_conn *conn, const rnsf_url *url,
                                char *out, size_t cap)
{
    char authority[300];
    int written;

    if (!conn->proxy_plain) {
        written = snprintf(out, cap, "%s", url->target);
        return (written > 0 && written < (int)cap) ? 0 : -1;
    }
    if (format_host_header(url, authority, sizeof(authority)) != 0) {
        return -1;
    }
    written = snprintf(out, cap, "http://%s%s", authority, url->target);
    return (written > 0 && written < (int)cap) ? 0 : -1;
}

/* Read a status code and a Location header from a raw header block. */
static int response_head_parse(const char *block, size_t length, int *status,
                               char *location, size_t cap)
{
    size_t pos;
    size_t line_end = 0;
    const char *space;
    long value;

    *status = 0;
    location[0] = '\0';

    while (line_end < length && block[line_end] != '\n') {
        line_end++;
    }
    if (line_end < 12 || strncmp(block, "HTTP/1.", 7) != 0) {
        return -1;
    }
    space = (const char *)memchr(block, ' ', line_end);
    if (space == NULL) {
        return -1;
    }
    value = strtol(space + 1, NULL, 10);
    if (value < 100 || value > 599) {
        return -1;
    }
    *status = (int)value;

    pos = line_end + 1;
    while (pos < length) {
        size_t stop;
        size_t line_length;

        line_end = pos;
        while (line_end < length && block[line_end] != '\n') {
            line_end++;
        }
        stop = line_end;
        if (stop > pos && block[stop - 1] == '\r') {
            stop--;
        }
        line_length = stop - pos;
        if (line_length == 0) {
            break;
        }
        if (line_length > 9 && ascii_equal_ci(block + pos, "Location:", 9)) {
            const char *text = block + pos + 9;
            size_t text_length = line_length - 9;

            while (text_length > 0 && (*text == ' ' || *text == '\t')) {
                text++;
                text_length--;
            }
            if (text_length >= cap) {
                text_length = cap - 1;
            }
            memcpy(location, text, text_length);
            location[text_length] = '\0';
        }
        pos = line_end + 1;
    }
    return 0;
}

/*
 * Fetch a listing page into a fresh buffer, following redirects. Returns a
 * malloc'd NUL-terminated document, or NULL with `err` set.
 */
static char *fetch_page(rnsf_dl_job *job, const rnsf_url *start, char *err,
                        size_t err_size, char *note, size_t note_size,
                        int *canceled)
{
    rnsf_url url = *start;
    int redirects = 0;
    char *page;

    *canceled = 0;
    page = (char *)malloc(RNSF_PAGE_MAX + 1);
    if (page == NULL) {
        snprintf(err, err_size, "out of memory");
        return NULL;
    }

    for (;;) {
        rnsf_conn conn;
        rnsf_readbuf buffer;
        char header_block[RNSF_HEADER_BUFFER];
        char location[RNSF_DOWNLOAD_URL_MAX];
        char host_header[300];
        char request_target[1536];
        char proxy_header[RNSF_PROXY_AUTH_MAX + 40];
        char request[2048];
        size_t used = 0;
        int status = 0;
        int written;
        ssize_t header_bytes;

        if (job_cancelled(job)) {
            *canceled = 1;
            free(page);
            return NULL;
        }
        if (conn_open(&conn, &url, job->id, err, err_size, note, note_size) != 0) {
            free(page);
            return NULL;
        }
        if (url.tls) {
            job_set_tls(job, rnsf_tls_peer_verified(conn.tls) ? 1 : 0);
        } else {
            job_set_tls(job, -1);
        }

        memset(&buffer, 0, sizeof(buffer));
        if (format_host_header(&url, host_header, sizeof(host_header)) != 0 ||
            proxy_request_target(&conn, &url, request_target,
                                 sizeof(request_target)) != 0) {
            snprintf(err, err_size, "request too long");
            conn_close(&conn);
            free(page);
            return NULL;
        }
        proxy_header[0] = '\0';
        if (conn.proxy_plain && conn.proxy_auth[0] != '\0') {
            snprintf(proxy_header, sizeof(proxy_header),
                     "Proxy-Authorization: Basic %s\r\n", conn.proxy_auth);
        }
        written = snprintf(request, sizeof(request),
                           "GET %s HTTP/1.1\r\n"
                           "Host: %s\r\n"
                           "%s"
                           "User-Agent: RomNotSoFun/0.2\r\n"
                           "Accept: text/html,application/xhtml+xml\r\n"
                           "Connection: close\r\n"
                           "\r\n",
                           request_target, host_header, proxy_header);
        if (written <= 0 || written >= (int)sizeof(request)) {
            snprintf(err, err_size, "request too long");
            conn_close(&conn);
            free(page);
            return NULL;
        }
        if (conn_write_all(&conn, request, (size_t)written, err, err_size) < 0) {
            conn_close(&conn);
            free(page);
            return NULL;
        }

        header_bytes = readbuf_headers(&buffer, &conn, err, err_size);
        if (header_bytes < 0) {
            conn_close(&conn);
            free(page);
            return NULL;
        }
        if ((size_t)header_bytes >= sizeof(header_block)) {
            snprintf(err, err_size, "response headers too large");
            conn_close(&conn);
            free(page);
            return NULL;
        }
        memcpy(header_block, buffer.data + buffer.start, (size_t)header_bytes);
        buffer.start += (size_t)header_bytes;
        if (response_head_parse(header_block, (size_t)header_bytes, &status,
                                location, sizeof(location)) != 0) {
            snprintf(err, err_size, "unexpected response");
            conn_close(&conn);
            free(page);
            return NULL;
        }
        if ((status == 301 || status == 302 || status == 303 ||
             status == 307 || status == 308) && location[0] != '\0') {
            rnsf_url next;

            conn_close(&conn);
            redirects++;
            if (redirects > RNSF_MAX_REDIRECTS) {
                snprintf(err, err_size, "too many redirects");
                free(page);
                return NULL;
            }
            if (resolve_location(&url, location, &next, err, err_size) != 0) {
                free(page);
                return NULL;
            }
            url = next;
            continue;
        }

        if (status < 200 || status >= 300) {
            conn_close(&conn);
            if (status == 401 || status == 403) {
                snprintf(err, err_size,
                         "listing page returned HTTP %d (Cloudflare challenge or blocked); open the page in a browser or use the direct file link",
                         status);
            } else {
                snprintf(err, err_size, "listing page returned HTTP %d",
                         status);
            }
            free(page);
            return NULL;
        }

        for (;;) {
            if (buffer.start < buffer.end) {
                size_t take = buffer.end - buffer.start;

                if (used + take > RNSF_PAGE_MAX) {
                    take = RNSF_PAGE_MAX - used;
                }
                if (take > 0) {
                    memcpy(page + used, buffer.data + buffer.start, take);
                    used += take;
                    buffer.start += take;
                }
                if (used == RNSF_PAGE_MAX) {
                    break;
                }
                continue;
            }
            buffer.start = 0;
            buffer.end = 0;
            {
                ssize_t count = conn_read(&conn, buffer.data,
                                          sizeof(buffer.data), err, err_size);
                if (count == -2) {
                    snprintf(err, err_size, "read timed out");
                    conn_close(&conn);
                    free(page);
                    return NULL;
                }
                if (count <= 0) {
                    break;
                }
                buffer.end = (size_t)count;
            }
        }
        conn_close(&conn);
        page[used] = '\0';
        return page;
    }
}

static int perform_download(rnsf_dl_job *job, char *err, size_t err_size,
                            char *note, size_t note_size, int *canceled)
{
    rnsf_url url;
    rnsf_url page_url;
    char link[RNSF_DOWNLOAD_URL_MAX];
    int page_resolvable = 0;
    int refreshes = 0;
    rnsf_conn conn;
    rnsf_readbuf buffer;
    char header_block[RNSF_HEADER_BUFFER];
    char temporary[712];
    char final_path[700];
    char location[RNSF_DOWNLOAD_URL_MAX];
    const char *content_length = NULL;
    const char *transfer_encoding = NULL;
    const char *content_range = NULL;
    long long resume_offset = 0;
    long long base_offset = 0;
    long long total_hint = -1;
    int append_mode = 0;
    int already_complete = 0;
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
    page_url = url;

    /*
     * A URL without an archive extension is treated as a listing page and
     * resolved to the direct file link it points at. The job keeps the page
     * URL, so a restored or retried job always resolves a fresh signature.
     */
    if (url_points_to_listing(&url)) {
        char *page = fetch_page(job, &url, err, err_size, note, note_size,
                                canceled);

        if (page == NULL) {
            return *canceled ? RNSF_JOB_CANCELED : RNSF_JOB_ERROR;
        }
        if (!page_file_link(page, link, sizeof(link))) {
            free(page);
            snprintf(err, err_size, "no file link found on the listing page");
            return RNSF_JOB_ERROR;
        }
        free(page);
        if (parse_url(link, &url, err, err_size) != 0) {
            return RNSF_JOB_ERROR;
        }
        page_resolvable = 1;
    }

    /*
     * Decide the destination before connecting. A job restored from the
     * journal may have a staged `.part` from an interrupted transfer; when
     * that file still exists it becomes the resume source and the request
     * carries a Range header for the bytes already on disk.
     */
    {
        char name[RNSF_DOWNLOAD_NAME_MAX];

        if (job->filename[0] == '\0') {
            derive_filename(job->url, &url, name, sizeof(name));
            snprintf(job->filename, sizeof(job->filename), "%s", name);
        }

        if (job->part[0] != '\0' && strchr(job->part, '/') == NULL) {
            struct stat staged;
            char candidate[712];
            size_t part_length;

            snprintf(candidate, sizeof(candidate), "%s/%.127s", g_root,
                     job->part);
            part_length = strlen(candidate);
            if (part_length > 5 &&
                strcmp(candidate + part_length - 5, ".part") == 0 &&
                stat(candidate, &staged) == 0 && S_ISREG(staged.st_mode) &&
                staged.st_size > 0) {
                candidate[part_length - 5] = '\0';
                if (access(candidate, F_OK) != 0) {
                    resume_offset = (long long)staged.st_size;
                    snprintf(final_path, sizeof(final_path), "%s", candidate);
                    snprintf(temporary, sizeof(temporary), "%s/%.127s",
                             g_root, job->part);
                }
            }
        }

        if (resume_offset == 0) {
            if (choose_final_path(g_root, job->filename, final_path,
                                  sizeof(final_path)) != 0) {
                snprintf(err, err_size, "cannot build a destination path");
                return RNSF_JOB_ERROR;
            }
            snprintf(temporary, sizeof(temporary), "%.699s.part", final_path);
            {
                const char *base = strrchr(temporary, '/');
                base = base != NULL ? base + 1 : temporary;
                pthread_mutex_lock(&g_lock);
                snprintf(job->part, sizeof(job->part), "%.127s", base);
                pthread_mutex_unlock(&g_lock);
            }
        }

        if (resume_offset > 0) {
            pthread_mutex_lock(&g_lock);
            job->bytes_done = resume_offset;
            job->bytes_total = -1;
            job->resumed_from = resume_offset;
            pthread_mutex_unlock(&g_lock);
        }
        /* Record the staged name now so a crash mid-transfer can resume. */
        journal_save();
    }

    for (;;) {
        char *line_cursor;
        char *status_line;

        content_length = NULL;
        transfer_encoding = NULL;
        content_range = NULL;
        location[0] = '\0';

        if (job_cancelled(job)) {
            *canceled = 1;
            return RNSF_JOB_CANCELED;
        }
        if (conn_open(&conn, &url, job->id, err, err_size, note, note_size) != 0) {
            return RNSF_JOB_ERROR;
        }
        if (url.tls) {
            job_set_tls(job, rnsf_tls_peer_verified(conn.tls) ? 1 : 0);
        } else {
            job_set_tls(job, -1);
        }

        memset(&buffer, 0, sizeof(buffer));

        {
            char request[2048];
            char host_header[300];
            char request_target[1536];
            char proxy_header[RNSF_PROXY_AUTH_MAX + 40];
            char range_header[64];
            int written;

            range_header[0] = '\0';
            if (resume_offset > 0) {
                snprintf(range_header, sizeof(range_header),
                         "Range: bytes=%lld-\r\n", resume_offset);
            }

            if (format_host_header(&url, host_header, sizeof(host_header)) != 0 ||
                proxy_request_target(&conn, &url, request_target,
                                     sizeof(request_target)) != 0) {
                snprintf(err, err_size, "request too long");
                conn_close(&conn);
                return RNSF_JOB_ERROR;
            }
            proxy_header[0] = '\0';
            if (conn.proxy_plain && conn.proxy_auth[0] != '\0') {
                snprintf(proxy_header, sizeof(proxy_header),
                         "Proxy-Authorization: Basic %s\r\n", conn.proxy_auth);
            }

            written = snprintf(request, sizeof(request),
                               "GET %s HTTP/1.1\r\n"
                               "Host: %s\r\n"
                               "%s"
                               "User-Agent: RomNotSoFun/0.2\r\n"
                               "Accept: */*\r\n"
                               "%s"
                               "Connection: close\r\n"
                               "\r\n",
                               request_target, host_header, proxy_header,
                               range_header);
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
                } else if (ascii_equal_ci(value, "Content-Range:", 14)) {
                    content_range = value + 14;
                    while (*content_range == ' ' || *content_range == '\t') {
                        content_range++;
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

        /*
         * Some servers answer a satisfiable-but-already-complete range with
         * 416 and `Content-Range: bytes * /TOTAL`. When the staged file is
         * exactly the remote size there is nothing left to fetch.
         */
        if (status == 416 && resume_offset > 0) {
            long long start = -1;
            long long total = -1;

            if (content_range != NULL &&
                parse_content_range(content_range, &start, &total) &&
                start < 0 && total == resume_offset) {
                already_complete = 1;
                conn_close(&conn);
                break;
            }
            snprintf(err, err_size, "server rejected the resume range");
            conn_close(&conn);
            return RNSF_JOB_ERROR;
        }

        /*
         * A refused file link usually means its signature expired. The
         * listing page is still valid, so resolve it again and retry with the
         * fresh link, keeping any staged bytes for a Range resume.
         */
        if ((status == 401 || status == 403 || status == 404 || status == 410) &&
            page_resolvable && refreshes < 2) {
            char *page;
            int found = 0;

            conn_close(&conn);
            page = fetch_page(job, &page_url, err, err_size, note, note_size,
                              canceled);
            if (*canceled) {
                free(page);
                return RNSF_JOB_CANCELED;
            }
            if (page != NULL) {
                found = page_file_link(page, link, sizeof(link));
                free(page);
            }
            if (found && parse_url(link, &url, err, err_size) == 0) {
                refreshes++;
                continue;
            }
            /* Nothing usable on the page: fall through to the status error. */
        }

        if (status < 200 || status >= 300) {
            /*
             * Signed file links expire; the host then answers 401/403 even
             * though the request is well formed. The only fix is a fresh link
             * from the listing page, so say that instead of "HTTP 403".
             */
            if (status == 401 || status == 403) {
                snprintf(err, err_size,
                         "server returned HTTP %d: link refused (signed links expire; re-resolve it from the listing)",
                         status);
            } else if (status == 404 || status == 410) {
                snprintf(err, err_size,
                         "server returned HTTP %d: file not on the host (re-resolve it from the listing)",
                         status);
            } else {
                snprintf(err, err_size, "server returned HTTP %d", status);
            }
            conn_close(&conn);
            return RNSF_JOB_ERROR;
        }

        break;
    }

    if (!already_complete) {
        if (status == 206) {
            long long start = -1;
            long long total = -1;

            if (content_range == NULL ||
                !parse_content_range(content_range, &start, &total) ||
                start != resume_offset) {
                snprintf(err, err_size, "server returned an unexpected range");
                conn_close(&conn);
                return RNSF_JOB_ERROR;
            }
            append_mode = resume_offset > 0;
            base_offset = resume_offset;
            total_hint = total;
        } else {
            /* The server sent the whole body; drop any staged bytes. */
            append_mode = 0;
            base_offset = 0;
            if (resume_offset > 0) {
                pthread_mutex_lock(&g_lock);
                job->bytes_done = 0;
                job->resumed_from = 0;
                job->bytes_total = -1;
                pthread_mutex_unlock(&g_lock);
            }
        }
    }

    if (!already_complete) {
        file = fopen(temporary, append_mode ? "ab" : "wb");
        if (file == NULL) {
            snprintf(err, err_size, "cannot open %.150s for writing", temporary);
            conn_close(&conn);
            return RNSF_JOB_ERROR;
        }
    }

    {
        int canceled_now = 0;
        int transfer = 0;

        if (!already_complete) {
            transfer = transfer_body(&conn, &buffer, file, job, content_length,
                                     transfer_encoding, base_offset, total_hint,
                                     err, err_size, &canceled_now);
        } else {
            job_add_progress(job, 0, resume_offset);
        }
        /*
         * Flush userspace buffers and persist the staged file before it is
         * promoted to its final name. A successful close alone does not
         * guarantee the archive has reached durable storage.
         */
        if (file != NULL && transfer == 0 && !canceled_now) {
            if (fflush(file) != 0 || fsync(fileno(file)) != 0) {
                snprintf(err, err_size, "could not persist download (disk full or I/O error)");
                transfer = -1;
            }
        }
        if (file != NULL && fclose(file) != 0 && transfer == 0 && !canceled_now) {
            snprintf(err, err_size, "write failed (disk full?)");
            transfer = -1;
        }
        file = NULL;
        conn_close(&conn);

        if (canceled_now) {
            (void)remove(temporary);
            pthread_mutex_lock(&g_lock);
            job->part[0] = '\0';
            pthread_mutex_unlock(&g_lock);
            *canceled = 1;
            return RNSF_JOB_CANCELED;
        }
        if (transfer != 0) {
            (void)remove(temporary);
            pthread_mutex_lock(&g_lock);
            job->part[0] = '\0';
            pthread_mutex_unlock(&g_lock);
            return RNSF_JOB_ERROR;
        }
    }

    if (job_cancelled(job)) {
        (void)remove(temporary);
        pthread_mutex_lock(&g_lock);
        job->part[0] = '\0';
        pthread_mutex_unlock(&g_lock);
        *canceled = 1;
        return RNSF_JOB_CANCELED;
    }

    if (rename(temporary, final_path) != 0) {
        snprintf(err, err_size, "cannot finalise %.160s", final_path);
        (void)remove(temporary);
        pthread_mutex_lock(&g_lock);
        job->part[0] = '\0';
        pthread_mutex_unlock(&g_lock);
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
    pthread_mutex_lock(&g_lock);
    job->part[0] = '\0';
    pthread_mutex_unlock(&g_lock);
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
    } else if (result == RNSF_JOB_CANCELED || canceled) {
        job->state = RNSF_DL_CANCELED;
        job->error[0] = '\0';
    } else {
        job->state = RNSF_DL_ERROR;
        snprintf(job->error, sizeof(job->error), "%s",
                 err[0] != '\0' ? err : "download failed");
    }
    journal_save_locked();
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
            /* A restart must be able to tell that this job was in flight. */
            journal_save_locked();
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

int rnsf_downloads_available(void)
{
    return atomic_load_explicit(&g_ready, memory_order_acquire);
}

int rnsf_downloads_init(void)
{
    signal(SIGPIPE, SIG_IGN);

    if (choose_root(g_root, sizeof(g_root)) != 0) {
        snprintf(g_root, sizeof(g_root), "downloads");
        atomic_store_explicit(&g_ready, 0, memory_order_release);
        return -1;
    }

    journal_choose_path();
    proxy_choose_path();
    journal_load();
    proxy_load_configured();

    if (pthread_create(&g_worker, NULL, worker_main, NULL) != 0) {
        atomic_store_explicit(&g_ready, 0, memory_order_release);
        return -1;
    }
    atomic_store_explicit(&g_ready, 1, memory_order_release);
    return 0;
}

int rnsf_downloads_start(const char *url, const char *filename,
                         char *err, size_t err_size)
{
    rnsf_url parsed;
    rnsf_dl_job *slot = NULL;
    int slot_index = -1;
    int reuse_id = 0;

    if (!rnsf_downloads_available()) {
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
        journal_save_locked();
        pthread_mutex_unlock(&g_lock);
        return id;
    }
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
    if (found) {
        journal_save_locked();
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
            journal_save_locked();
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
