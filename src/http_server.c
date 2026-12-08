#include "http_server.h"
#include "downloads.h"
#include "rnsf_archive.h"
#include "library.h"
#include "build_info.h"
#include "notify.h"
#include "singleton.h"
#include "startup_log.h"
#include "web_ui.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define REQUEST_HEADER_CAPACITY 8192
#define REQUEST_BODY_CAPACITY 4096
#define RESPONSE_JSON_CAPACITY 65536
#define RESPONSE_HEADER_CAPACITY 512
#define LIBRARY_RESPONSE_CAPACITY (2 * 1024 * 1024)

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static volatile int server_shutdown_requested = 0;

#define CATALOG_MAX_BYTES (2 * 1024 * 1024)

/* ------------------------------------------------------------------ */
/* Output helpers                                                       */
/* ------------------------------------------------------------------ */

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

static void respond_text(int client, int status, const char *reason,
                         const char *text)
{
    respond(client, status, reason, "text/plain; charset=utf-8",
            text, strlen(text));
}

static void respond_json(int client, int status, const char *reason,
                         const char *json)
{
    respond(client, status, reason, "application/json; charset=utf-8",
            json, strlen(json));
}

/* ------------------------------------------------------------------ */
/* JSON building                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    char *data;
    size_t capacity;
    size_t length;
    int overflow;
} string_builder;

static void sb_init(string_builder *sb, char *buffer, size_t capacity)
{
    sb->data = buffer;
    sb->capacity = capacity;
    sb->length = 0;
    sb->overflow = 0;
    sb->data[0] = '\0';
}

static void sb_appendf(string_builder *sb, const char *format, ...)
{
    va_list arguments;
    int written;

    if (sb->overflow) {
        return;
    }
    va_start(arguments, format);
    written = vsnprintf(sb->data + sb->length, sb->capacity - sb->length,
                        format, arguments);
    va_end(arguments);

    if (written < 0 || (size_t)written >= sb->capacity - sb->length) {
        sb->overflow = 1;
        sb->data[sb->length] = '\0';
        return;
    }
    sb->length += (size_t)written;
}

static void sb_json_string(string_builder *sb, const char *value)
{
    sb_appendf(sb, "\"");
    for (const unsigned char *cursor = (const unsigned char *)value;
         *cursor != '\0'; cursor++) {
        switch (*cursor) {
        case '"': sb_appendf(sb, "\\\""); break;
        case '\\': sb_appendf(sb, "\\\\"); break;
        case '\n': sb_appendf(sb, "\\n"); break;
        case '\r': sb_appendf(sb, "\\r"); break;
        case '\t': sb_appendf(sb, "\\t"); break;
        default:
            if (*cursor < 0x20) {
                sb_appendf(sb, "\\u%04x", (unsigned int)*cursor);
            } else {
                sb_appendf(sb, "%c", (int)*cursor);
            }
            break;
        }
    }
    sb_appendf(sb, "\"");
}

static void sb_job(string_builder *sb, const rnsf_dl_job *job)
{
    sb_appendf(sb, "{\"id\":%d,\"state\":\"%s\",\"filename\":",
               job->id, rnsf_dl_state_name(job->state));
    sb_json_string(sb, job->filename);
    sb_appendf(sb, ",\"url\":");
    sb_json_string(sb, job->url);
    sb_appendf(sb, ",\"bytes_done\":%lld,\"bytes_total\":%lld,"
               "\"resumed_from\":%lld,",
               job->bytes_done, job->bytes_total, job->resumed_from);
    if (job->tls < 0) {
        sb_appendf(sb, "\"tls\":null");
    } else {
        sb_appendf(sb, "\"tls\":%s", job->tls ? "true" : "false");
    }
    sb_appendf(sb, ",\"tls_note\":");
    if (job->tls_note[0] != '\0') {
        sb_json_string(sb, job->tls_note);
    } else {
        sb_appendf(sb, "null");
    }
    sb_appendf(sb, ",\"error\":");
    if (job->error[0] != '\0') {
        sb_json_string(sb, job->error);
    } else {
        sb_appendf(sb, "null");
    }
    sb_appendf(sb, ",\"created_at\":%lld,\"finished_at\":",
               (long long)job->created_at);
    if (job->finished_at != 0) {
        sb_appendf(sb, "%lld", (long long)job->finished_at);
    } else {
        sb_appendf(sb, "null");
    }
    sb_appendf(sb, "}");
}

static void respond_error(int client, int status, const char *reason,
                          const char *message)
{
    char buffer[512];
    string_builder sb;

    sb_init(&sb, buffer, sizeof(buffer));
    sb_appendf(&sb, "{\"error\":");
    sb_json_string(&sb, message);
    sb_appendf(&sb, "}");
    if (sb.overflow) {
        respond_text(client, status, reason, message);
        return;
    }
    respond_json(client, status, reason, sb.data);
}

/* ------------------------------------------------------------------ */
/* Request parsing                                                      */
/* ------------------------------------------------------------------ */

static const char *find_header(const char *headers, const char *name)
{
    size_t name_length = strlen(name);
    const char *cursor = headers;

    while (cursor != NULL && *cursor != '\0') {
        const char *end = strchr(cursor, '\n');
        size_t line_length = end != NULL ? (size_t)(end - cursor) : strlen(cursor);
        size_t i;

        /* Stop at the empty line that ends the header block. */
        if (line_length == 0 || (line_length == 1 && cursor[0] == '\r')) {
            break;
        }

        for (i = 0; i + name_length <= line_length; i++) {
            size_t j;
            for (j = 0; j < name_length; j++) {
                unsigned char a = (unsigned char)cursor[i + j];
                unsigned char b = (unsigned char)name[j];
                if (a >= 'A' && a <= 'Z') a = (unsigned char)(a - 'A' + 'a');
                if (b >= 'A' && b <= 'Z') b = (unsigned char)(b - 'A' + 'a');
                if (a != b) {
                    break;
                }
            }
            if (j == name_length) {
                const char *value = cursor + i + name_length;
                while (value < cursor + line_length &&
                       (*value == ' ' || *value == '\t')) {
                    value++;
                }
                return value;
            }
        }
        cursor = end != NULL ? end + 1 : NULL;
    }
    return NULL;
}

static int json_get_string(const char *body, const char *key,
                           char *out, size_t cap, int *present)
{
    char pattern[64];
    const char *cursor;
    size_t written = 0;

    *present = 0;
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    cursor = strstr(body, pattern);
    if (cursor == NULL) {
        return 1; /* key not present */
    }
    cursor += strlen(pattern);
    while (*cursor == ' ' || *cursor == '\t' || *cursor == '\r' ||
           *cursor == '\n') {
        cursor++;
    }
    if (*cursor != ':') {
        return -1;
    }
    cursor++;
    while (*cursor == ' ' || *cursor == '\t' || *cursor == '\r' ||
           *cursor == '\n') {
        cursor++;
    }
    if (*cursor == 'n' && strncmp(cursor, "null", 4) == 0) {
        *present = 1;
        out[0] = '\0';
        return 0;
    }
    if (*cursor != '"') {
        return -1;
    }
    cursor++;
    while (*cursor != '\0') {
        char decoded = *cursor;
        if (*cursor == '"') {
            out[written] = '\0';
            *present = 1;
            return 0;
        }
        if (*cursor == '\\' && cursor[1] != '\0') {
            cursor++;
            switch (*cursor) {
            case 'n': decoded = '\n'; break;
            case 'r': decoded = '\r'; break;
            case 't': decoded = '\t'; break;
            case '"': decoded = '"'; break;
            case '\\': decoded = '\\'; break;
            case '/': decoded = '/'; break;
            default:
                return -1;
            }
        }
        if ((unsigned char)decoded < 0x20) {
            return -1;
        }
        if (written + 1 >= cap) {
            return -1;
        }
        out[written++] = decoded;
        cursor++;
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* Route handlers                                                       */
/* ------------------------------------------------------------------ */

static void handle_health(int client)
{
    char buffer[768];
    string_builder sb;

    sb_init(&sb, buffer, sizeof(buffer));
    sb_appendf(&sb,
               "{\"name\":\"%s\",\"version\":\"%s\",\"build_commit\":\"%s\","
               "\"status\":\"ok\",\"mode\":\"ps5-local-service\",\"downloads\":%s,\"https\":%s,"
               "\"proxy\":%d,"
               "\"library_scanner\":true,\"archive_engine\":%s,\"archive_worker\":%s,\"single_instance_handover\":true}",
               RNSF_APP_NAME, RNSF_VERSION, RNSF_BUILD_COMMIT,
               rnsf_downloads_available() ? "true" : "false",
               rnsf_downloads_https_supported() ? "true" : "false",
               rnsf_downloads_proxy_count(),
               rnsf_archive_available() ? "true" : "false",
               rnsf_archive_worker_started() ? "true" : "false");
    if (sb.overflow) {
        respond_text(client, 500, "Internal Server Error", "response too large\n");
        return;
    }
    respond_json(client, 200, "OK", sb.data);
}

static void handle_list(int client)
{
    rnsf_dl_job jobs[RNSF_DOWNLOADS_MAX];
    char *buffer;
    string_builder sb;
    size_t count;
    size_t index = 0;

    buffer = (char *)malloc(RESPONSE_JSON_CAPACITY);
    if (buffer == NULL) {
        respond_text(client, 500, "Internal Server Error", "out of memory\n");
        return;
    }
    sb_init(&sb, buffer, RESPONSE_JSON_CAPACITY);
    count = rnsf_downloads_snapshot(jobs, RNSF_DOWNLOADS_MAX);

    sb_appendf(&sb, "{\"root\":");
    sb_json_string(&sb, rnsf_downloads_root());
    sb_appendf(&sb, ",\"available\":%s,\"https\":%s,\"jobs\":[",
               rnsf_downloads_available() ? "true" : "false",
               rnsf_downloads_https_supported() ? "true" : "false");
    while (index < count) {
        if (index > 0) {
            sb_appendf(&sb, ",");
        }
        sb_job(&sb, &jobs[index]);
        index++;
    }
    sb_appendf(&sb, "]}");

    if (sb.overflow) {
        free(buffer);
        respond_text(client, 500, "Internal Server Error", "response too large\n");
        return;
    }
    respond_json(client, 200, "OK", sb.data);
    free(buffer);
}

static void handle_proxy_get(int client)
{
    char buffer[4096];
    string_builder sb;
    int count = rnsf_downloads_proxy_count();
    int first = 1;

    sb_init(&sb, buffer, sizeof(buffer));
    sb_appendf(&sb, "{\"count\":%d,\"proxies\":[", count);
    for (int i = 0; i < count; i++) {
        char host[RNSF_PROXY_HOST_MAX];
        char port[8];
        int has_auth = 0;
        if (rnsf_downloads_proxy_get(i, host, sizeof(host), port, sizeof(port),
                                     &has_auth) != 0) {
            continue;
        }
        if (!first) {
            sb_appendf(&sb, ",");
        }
        first = 0;
        sb_appendf(&sb, "{\"host\":");
        sb_json_string(&sb, host);
        sb_appendf(&sb, ",\"port\":");
        sb_json_string(&sb, port);
        sb_appendf(&sb, ",\"auth\":%s}", has_auth ? "true" : "false");
    }
    sb_appendf(&sb, "]}");
    if (sb.overflow) {
        respond_text(client, 500, "Internal Server Error",
                     "proxy response too large\n");
        return;
    }
    respond_json(client, 200, "OK", sb.data);
}

static void handle_proxy_set(int client, const char *body, size_t body_length)
{
    char spec[4096];
    char error[RNSF_DOWNLOAD_ERR_MAX];
    int present = 0;

    (void)body_length;
    spec[0] = '\0';
    if (json_get_string(body, "proxy", spec, sizeof(spec), &present) != 0 ||
        !present) {
        respond_error(client, 400, "Bad Request",
                      "a proxy field is required (use an empty string for direct downloads)");
        return;
    }
    if (rnsf_downloads_set_proxy(spec, error, sizeof(error)) != 0) {
        respond_error(client, 400, "Bad Request", error);
        return;
    }
    handle_proxy_get(client);
}

static void handle_start(int client, const char *body, size_t body_length)
{
    char url[RNSF_DOWNLOAD_URL_MAX];
    char filename[RNSF_DOWNLOAD_NAME_MAX];
    char error[RNSF_DOWNLOAD_ERR_MAX];
    int url_present = 0;
    int name_present = 0;
    int name_status;
    int id;
    rnsf_dl_job job;
    char *buffer;

    (void)body_length;
    url[0] = '\0';
    filename[0] = '\0';

    if (json_get_string(body, "url", url, sizeof(url), &url_present) != 0 ||
        !url_present || url[0] == '\0') {
        respond_error(client, 400, "Bad Request",
                      "a url field with a http(s) address is required");
        return;
    }
    name_status = json_get_string(body, "filename", filename, sizeof(filename),
                                  &name_present);
    if (name_status < 0) {
        respond_error(client, 400, "Bad Request",
                      "filename must be a short plain string");
        return;
    }
    if (name_status > 0) {
        name_present = 0;
    }

    id = rnsf_downloads_start(url, name_present ? filename : NULL,
                              error, sizeof(error));
    if (id < 0) {
        respond_error(client, 400, "Bad Request", error);
        return;
    }
    if (rnsf_downloads_get(id, &job) != 0) {
        respond_error(client, 500, "Internal Server Error",
                      "job disappeared");
        return;
    }

    buffer = (char *)malloc(4096);
    if (buffer == NULL) {
        respond_text(client, 500, "Internal Server Error", "out of memory\n");
        return;
    }
    {
        string_builder sb;
        sb_init(&sb, buffer, 4096);
        sb_appendf(&sb, "{\"job\":");
        sb_job(&sb, &job);
        sb_appendf(&sb, "}");
        if (sb.overflow) {
            free(buffer);
            respond_text(client, 500, "Internal Server Error",
                         "response too large\n");
            return;
        }
        respond_json(client, 201, "Created", sb.data);
    }
    free(buffer);
}

static void handle_cancel(int client, int id)
{
    rnsf_dl_job job;
    char buffer[4096];
    string_builder sb;

    if (rnsf_downloads_get(id, &job) != 0) {
        respond_error(client, 404, "Not Found", "no such download");
        return;
    }
    (void)rnsf_downloads_cancel(id);
    if (rnsf_downloads_get(id, &job) != 0) {
        respond_error(client, 404, "Not Found", "no such download");
        return;
    }
    sb_init(&sb, buffer, sizeof(buffer));
    sb_appendf(&sb, "{\"job\":");
    sb_job(&sb, &job);
    sb_appendf(&sb, "}");
    if (sb.overflow) {
        respond_text(client, 500, "Internal Server Error", "response too large\n");
        return;
    }
    respond_json(client, 200, "OK", sb.data);
}

static void handle_remove(int client, int id)
{
    int result = rnsf_downloads_remove(id);

    if (result == -1) {
        respond_error(client, 404, "Not Found", "no such download");
        return;
    }
    if (result == -2) {
        respond_error(client, 409, "Conflict",
                      "download is still queued or running");
        return;
    }
    respond(client, 204, "No Content", "text/plain; charset=utf-8", NULL, 0);
}

static void handle_extract(int client, int id)
{
    rnsf_dl_job download;
    char source[RNSF_ARCHIVE_PATH_MAX];
    char error[RNSF_ARCHIVE_ERROR_MAX];
    int written;
    int archive_job_id;

    if (rnsf_downloads_get(id, &download) != 0) {
        respond_error(client, 404, "Not Found", "no such download");
        return;
    }
    if (download.state != RNSF_DL_DONE) {
        respond_error(client, 409, "Conflict",
                      "download must finish successfully before extraction");
        return;
    }

    written = snprintf(source, sizeof(source), "%s/%s",
                       rnsf_downloads_root(), download.filename);
    if (written <= 0 || (size_t)written >= sizeof(source)) {
        respond_error(client, 400, "Bad Request", "download path is too long");
        return;
    }
    archive_job_id = rnsf_archive_queue(source, error, sizeof(error));
    if (archive_job_id == -2) {
        respond_error(client, 503, "Service Unavailable", error);
        return;
    }
    if (archive_job_id < 0) {
        respond_error(client, 400, "Bad Request", error);
        return;
    }
    {
        char buffer[128];
        string_builder sb;
        sb_init(&sb, buffer, sizeof(buffer));
        sb_appendf(&sb, "{\"status\":\"queued\",\"archive_job_id\":%d}",
                   archive_job_id);
        respond(client, 202, "Accepted", "application/json; charset=utf-8",
                sb.data, sb.length);
    }
}

static void handle_archive_jobs(int client)
{
    rnsf_archive_job jobs[RNSF_ARCHIVE_JOBS_MAX];
    char buffer[16384];
    string_builder sb;
    size_t count = rnsf_archive_snapshot(jobs, RNSF_ARCHIVE_JOBS_MAX);

    sb_init(&sb, buffer, sizeof(buffer));
    sb_appendf(&sb, "{\"available\":%s,\"version\":",
               rnsf_archive_available() ? "true" : "false");
    sb_json_string(&sb, rnsf_archive_version());
    sb_appendf(&sb, ",\"worker_started\":%s,\"jobs\":[",
               rnsf_archive_worker_started() ? "true" : "false");
    for (size_t i = 0; i < count; i++) {
        if (i) sb_appendf(&sb, ",");
        sb_appendf(&sb, "{\"id\":%d,\"state\":", jobs[i].id);
        sb_json_string(&sb, rnsf_archive_state_name(jobs[i].state));
        sb_appendf(&sb, ",\"source\":");
        sb_json_string(&sb, jobs[i].source);
        sb_appendf(&sb, ",\"destination\":");
        sb_json_string(&sb, jobs[i].destination);
        sb_appendf(&sb, ",\"current_path\":");
        sb_json_string(&sb, jobs[i].current_path);
        sb_appendf(&sb, ",\"error\":");
        if (jobs[i].error[0]) sb_json_string(&sb, jobs[i].error);
        else sb_appendf(&sb, "null");
        sb_appendf(&sb, ",\"entries_done\":%u,\"bytes_done\":%llu}",
                   jobs[i].entries_done, jobs[i].bytes_done);
    }
    sb_appendf(&sb, "]}");
    if (sb.overflow) {
        respond_text(client, 500, "Internal Server Error", "archive job response too large\n");
        return;
    }
    respond_json(client, 200, "OK", sb.data);
}

static void handle_archive_extract(int client, const char *body)
{
    char path[RNSF_ARCHIVE_PATH_MAX];
    char error[RNSF_ARCHIVE_ERROR_MAX];
    int present = 0;
    int id;

    path[0] = '\0';
    if (!rnsf_archive_available()) {
        respond_error(client, 503, "Service Unavailable",
                      "archive engine is not initialized yet");
        return;
    }
    if (json_get_string(body, "path", path, sizeof(path), &present) != 0 ||
        !present || !path[0]) {
        respond_error(client, 400, "Bad Request", "a path field is required");
        return;
    }
    id = rnsf_archive_queue(path, error, sizeof(error));
    if (id == -2) {
        respond_error(client, 503, "Service Unavailable", error);
        return;
    }
    if (id < 0) {
        respond_error(client, 400, "Bad Request", error);
        return;
    }
    {
        char buffer[128];
        string_builder sb;
        sb_init(&sb, buffer, sizeof(buffer));
        sb_appendf(&sb, "{\"job_id\":%d,\"status\":\"queued\"}", id);
        respond(client, 202, "Accepted", "application/json; charset=utf-8",
                sb.data, sb.length);
    }
}

static void handle_archive_cancel(int client, int id)
{
    if (rnsf_archive_cancel(id) != 0) {
        respond_error(client, 404, "Not Found", "no such archive job");
        return;
    }
    respond(client, 202, "Accepted", "application/json; charset=utf-8",
            "{\"status\":\"cancellation_requested\"}",
            strlen("{\"status\":\"cancellation_requested\"}"));
}

/* ------------------------------------------------------------------ */
/* Store catalog                                                        */
/* ------------------------------------------------------------------ */

static int looks_like_json(const char *buffer, size_t length)
{
    size_t index = 0;

    if (length >= 3 && (unsigned char)buffer[0] == 0xEF &&
        (unsigned char)buffer[1] == 0xBB && (unsigned char)buffer[2] == 0xBF) {
        index = 3;
    }
    while (index < length && (buffer[index] == ' ' || buffer[index] == '\t' ||
                              buffer[index] == '\r' || buffer[index] == '\n')) {
        index++;
    }
    return index < length && (buffer[index] == '{' || buffer[index] == '[');
}

/* Resolve the catalog file: explicit env, console location, then cwd. */
static int open_catalog(char *used_path, size_t used_path_size, FILE **file)
{
    const char *env = getenv("RNSF_CATALOG_FILE");
    const char *candidates[3];
    char console_path[600];
    int count = 0;

    if (env != NULL && env[0] != '\0') {
        snprintf(used_path, used_path_size, "%.500s", env);
        *file = fopen(env, "rb");
        return *file != NULL ? 0 : -1;
    }

    snprintf(console_path, sizeof(console_path), "%.500s/../catalog.json",
             rnsf_downloads_root());
    candidates[count++] = console_path;
    candidates[count++] = "./catalog.json";

    for (int i = 0; i < count; i++) {
        FILE *handle = fopen(candidates[i], "rb");
        if (handle != NULL) {
            snprintf(used_path, used_path_size, "%.500s", candidates[i]);
            *file = handle;
            return 0;
        }
    }
    used_path[0] = '\0';
    *file = NULL;
    return -1;
}

static void handle_catalog(int client)
{
    char path[600];
    char *buffer = NULL;
    FILE *file = NULL;
    long size;
    size_t read_count;

    if (open_catalog(path, sizeof(path), &file) != 0) {
        respond_error(client, 404, "Not Found",
                      "no catalog.json found - set RNSF_CATALOG_FILE or place "
                      "catalog.json next to the download root");
        return;
    }

    if (fseek(file, 0, SEEK_END) != 0 || (size = ftell(file)) < 0 ||
        fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        respond_text(client, 500, "Internal Server Error",
                     "cannot read catalog file\n");
        return;
    }
    if (size == 0) {
        fclose(file);
        respond_text(client, 400, "Bad Request", "catalog file is empty\n");
        return;
    }
    if (size > CATALOG_MAX_BYTES) {
        fclose(file);
        respond_text(client, 413, "Payload Too Large",
                     "catalog file exceeds2 MB\n");
        return;
    }

    buffer = (char *)malloc((size_t)size + 1);
    if (buffer == NULL) {
        fclose(file);
        respond_text(client, 500, "Internal Server Error", "out of memory\n");
        return;
    }
    read_count = fread(buffer, 1, (size_t)size, file);
    fclose(file);
    if (read_count != (size_t)size) {
        free(buffer);
        respond_text(client, 500, "Internal Server Error",
                     "cannot read catalog file\n");
        return;
    }
    buffer[read_count] = '\0';

    if (!looks_like_json(buffer, read_count)) {
        free(buffer);
        respond_text(client, 400, "Bad Request",
                     "catalog file is not a JSON object or array\n");
        return;
    }

    respond(client, 200, "OK", "application/json; charset=utf-8",
            buffer, read_count);
    free(buffer);
}

/* ------------------------------------------------------------------ */
/* Read-only storage and library scanner                                */
/* ------------------------------------------------------------------ */

static void handle_storage(int client)
{
    rnsf_storage_volume *volumes;
    char *buffer;
    string_builder sb;
    size_t count;

    volumes = (rnsf_storage_volume *)calloc(RNSF_STORAGE_MAX_VOLUMES, sizeof(*volumes));
    buffer = (char *)malloc(32768);
    if (!volumes || !buffer) {
        free(volumes);
        free(buffer);
        respond_text(client, 500, "Internal Server Error", "out of memory\n");
        return;
    }
    count = rnsf_storage_snapshot(volumes, RNSF_STORAGE_MAX_VOLUMES);
    sb_init(&sb, buffer, 32768);
    sb_appendf(&sb, "{\"count\":%zu,\"volumes\":[", count);
    for (size_t i = 0; i < count; i++) {
        if (i) sb_appendf(&sb, ",");
        sb_appendf(&sb, "{\"mount\":");
        sb_json_string(&sb, volumes[i].mount);
        sb_appendf(&sb, ",\"label\":");
        sb_json_string(&sb, volumes[i].label);
        sb_appendf(&sb, ",\"kind\":");
        sb_json_string(&sb, volumes[i].kind);
        sb_appendf(&sb, ",\"total_bytes\":%llu,\"available_bytes\":%llu,\"present\":%s}",
                   (unsigned long long)volumes[i].total_bytes,
                   (unsigned long long)volumes[i].available_bytes,
                   volumes[i].present ? "true" : "false");
    }
    sb_appendf(&sb, "]}");
    free(volumes);
    if (sb.overflow) {
        free(buffer);
        respond_text(client, 500, "Internal Server Error", "storage response too large\n");
        return;
    }
    respond_json(client, 200, "OK", sb.data);
    free(buffer);
}

static void handle_library(int client)
{
    rnsf_library_item *items;
    rnsf_library_status status;
    char *buffer;
    string_builder sb;
    size_t count;

    items = (rnsf_library_item *)calloc(RNSF_LIBRARY_MAX_ITEMS, sizeof(*items));
    buffer = (char *)malloc(LIBRARY_RESPONSE_CAPACITY);
    if (!items || !buffer) {
        free(items);
        free(buffer);
        respond_text(client, 500, "Internal Server Error", "out of memory\n");
        return;
    }
    count = rnsf_library_snapshot(items, RNSF_LIBRARY_MAX_ITEMS, &status);
    sb_init(&sb, buffer, LIBRARY_RESPONSE_CAPACITY);
    sb_appendf(&sb,
               "{\"status\":{\"running\":%s,\"cancel_requested\":%s,"
               "\"directories_scanned\":%lu,\"files_scanned\":%lu,"
               "\"item_count\":%d,\"completed_at\":%lld,\"current_path\":",
               status.running ? "true" : "false",
               status.cancel_requested ? "true" : "false",
               status.directories_scanned, status.files_scanned,
               status.item_count, status.completed_at);
    sb_json_string(&sb, status.current_path);
    sb_appendf(&sb, ",\"error\":");
    if (status.error[0]) sb_json_string(&sb, status.error);
    else sb_appendf(&sb, "null");
    sb_appendf(&sb, "},\"items\":[");
    for (size_t i = 0; i < count; i++) {
        if (i) sb_appendf(&sb, ",");
        sb_appendf(&sb, "{\"id\":%d,\"title\":", items[i].id);
        sb_json_string(&sb, items[i].title);
        sb_appendf(&sb, ",\"title_id\":");
        sb_json_string(&sb, items[i].title_id);
        sb_appendf(&sb, ",\"format\":");
        sb_json_string(&sb, items[i].format);
        sb_appendf(&sb, ",\"storage\":");
        sb_json_string(&sb, items[i].storage);
        sb_appendf(&sb, ",\"path\":");
        sb_json_string(&sb, items[i].path);
        sb_appendf(&sb, ",\"size_bytes\":%llu,\"is_directory\":%s}",
                   (unsigned long long)items[i].size_bytes,
                   items[i].is_directory ? "true" : "false");
    }
    sb_appendf(&sb, "]}");
    free(items);
    if (sb.overflow) {
        free(buffer);
        respond_text(client, 500, "Internal Server Error", "library response too large\n");
        return;
    }
    respond_json(client, 200, "OK", sb.data);
    free(buffer);
}

static void handle_scan_start(int client)
{
    int result = rnsf_library_start_scan();
    if (result == 1) {
        respond_error(client, 409, "Conflict", "a library scan is already running");
    } else if (result != 0) {
        respond_error(client, 500, "Internal Server Error", "could not start library scan");
    } else {
        respond(client, 202, "Accepted", "application/json; charset=utf-8",
                "{\"status\":\"started\"}", strlen("{\"status\":\"started\"}"));
    }
}

static void handle_scan_cancel(int client)
{
    rnsf_library_status status;
    (void)rnsf_library_snapshot(NULL, 0, &status);
    if (!status.running) {
        respond_error(client, 409, "Conflict", "no library scan is running");
        return;
    }
    rnsf_library_cancel_scan();
    respond(client, 202, "Accepted", "application/json; charset=utf-8",
            "{\"status\":\"cancellation_requested\"}",
            strlen("{\"status\":\"cancellation_requested\"}"));
}

/* Payload updates must be initiated from the PS5 itself via loopback. */
static int request_is_loopback(int client)
{
    struct sockaddr_in peer;
    socklen_t peer_length = sizeof(peer);
    memset(&peer, 0, sizeof(peer));
    if (getpeername(client, (struct sockaddr *)&peer, &peer_length) != 0 ||
        peer.sin_family != AF_INET) {
        return 0;
    }
    return ntohl(peer.sin_addr.s_addr) == INADDR_LOOPBACK;
}

static void handle_replace(int client)
{
    static const char body[] = "{\"status\":\"restarting\",\"message\":\"service is handing over to the new payload\"}";

    if (!request_is_loopback(client)) {
        respond_error(client, 403, "Forbidden", "payload replacement is only accepted from loopback");
        return;
    }
    {
        rnsf_library_status scan_status;
        (void)rnsf_library_snapshot(NULL, 0, &scan_status);
        if (rnsf_downloads_active_count() > 0 ||
            rnsf_archive_active_count() > 0 || scan_status.running) {
            respond_error(client, 409, "Conflict",
                          "downloads, archive extraction, or storage scanning are active; finish or cancel them before updating");
            return;
        }
    }
    respond(client, 202, "Accepted", "application/json; charset=utf-8",
            body, sizeof(body) - 1);
    server_shutdown_requested = 1;
}

/* ------------------------------------------------------------------ */
/* Request dispatch                                                     */
/* ------------------------------------------------------------------ */

static int path_id(const char *path, const char *prefix, int *id,
                   const char **suffix)
{
    size_t prefix_length = strlen(prefix);
    const char *cursor;
    char *end = NULL;
    long value;

    if (strncmp(path, prefix, prefix_length) != 0) {
        return 0;
    }
    cursor = path + prefix_length;
    if (*cursor < '0' || *cursor > '9') {
        return 0;
    }
    value = strtol(cursor, &end, 10);
    if (end == cursor || value <= 0 || value > 1000000000L) {
        return 0;
    }
    *id = (int)value;
    *suffix = end;
    return 1;
}

static void serve_client(int client)
{
    char header[REQUEST_HEADER_CAPACITY];
    char body[REQUEST_BODY_CAPACITY + 1];
    char method[8] = {0};
    char path[512] = {0};
    const char *header_end = NULL;
    const char *content_length_value;
    size_t used = 0;
    size_t body_length = 0;

    memset(body, 0, sizeof(body));

    while (used < sizeof(header) - 1) {
        ssize_t count = recv(client, header + used, sizeof(header) - used - 1, 0);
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
        header[used] = '\0';
        header_end = strstr(header, "\r\n\r\n");
        if (header_end != NULL) {
            break;
        }
        header_end = strstr(header, "\n\n");
        if (header_end != NULL) {
            break;
        }
    }

    if (header_end == NULL) {
        respond_text(client, 400, "Bad Request", "Bad request\n");
        return;
    }

    if (sscanf(header, "%7s %511s", method, path) != 2) {
        respond_text(client, 400, "Bad Request", "Bad request\n");
        return;
    }

    {
        char *query = strchr(path, '?');
        if (query != NULL) {
            *query = '\0';
        }
    }

    /* Optional request body (JSON) for POST. */
    content_length_value = find_header(header, "Content-Length:");
    if (content_length_value != NULL) {
        char *end = NULL;
        unsigned long value = strtoul(content_length_value, &end, 10);
        if (end == content_length_value || value > REQUEST_BODY_CAPACITY) {
            respond_text(client, 413, "Payload Too Large",
                         "request body too large\n");
            return;
        }        body_length = (size_t)value;
    }

    if (body_length > 0) {
        const char *body_start = strstr(header, "\r\n\r\n");
        size_t already;

        if (body_start == NULL) {
            body_start = strstr(header, "\n\n");
        }
        if (body_start == NULL) {
            respond_text(client, 400, "Bad Request", "Bad request\n");
            return;
        }
        body_start += (*body_start == '\r') ? 4 : 2;
        already = (size_t)(header + used - body_start);
        if (already > body_length) {
            already = body_length;
        }
        if (already > 0) {
            memcpy(body, body_start, already);
        }
        while (already < body_length) {
            ssize_t count = recv(client, body + already,
                                 body_length - already, 0);
            if (count < 0) {
                if (errno == EINTR) {
                    continue;
                }
                respond_text(client, 400, "Bad Request", "Bad request\n");
                return;
            }
            if (count == 0) {
                respond_text(client, 400, "Bad Request", "Bad request\n");
                return;
            }
            already += (size_t)count;
        }
        body[body_length] = '\0';
    }

    /* Exact UI paths. */
    if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        if (strcmp(method, "GET") != 0) {
            respond_text(client, 405, "Method Not Allowed",
                         "Only GET is supported for the dashboard.\n");
            return;
        }
        respond(client, 200, "OK", "text/html; charset=utf-8",
                rnsf_index_html, rnsf_index_html_length);
        return;
    }

    if (strcmp(path, "/api/health") == 0) {
        if (strcmp(method, "GET") != 0) {
            respond_text(client, 405, "Method Not Allowed",
                         "Only GET is supported here.\n");
            return;
        }
        handle_health(client);
        return;
    }

    if (strcmp(path, "/favicon.ico") == 0) {
        respond(client, 204, "No Content", "image/x-icon", NULL, 0);
        return;
    }

    if (strcmp(path, "/api/replace") == 0) {
        if (strcmp(method, "POST") != 0) {
            respond_text(client, 405, "Method Not Allowed", "Use POST to replace the running payload.\n");
            return;
        }
        handle_replace(client);
        return;
    }

    if (strcmp(path, "/api/storage") == 0) {
        if (strcmp(method, "GET") != 0) {
            respond_text(client, 405, "Method Not Allowed", "Use GET to list storage volumes.\n");
            return;
        }
        handle_storage(client);
        return;
    }

    if (strcmp(path, "/api/library") == 0) {
        if (strcmp(method, "GET") != 0) {
            respond_text(client, 405, "Method Not Allowed", "Use GET to list library items.\n");
            return;
        }
        handle_library(client);
        return;
    }

    if (strcmp(path, "/api/library/scan") == 0) {
        if (strcmp(method, "POST") != 0) {
            respond_text(client, 405, "Method Not Allowed", "Use POST to start a library scan.\n");
            return;
        }
        handle_scan_start(client);
        return;
    }

    if (strcmp(path, "/api/library/cancel") == 0) {
        if (strcmp(method, "POST") != 0) {
            respond_text(client, 405, "Method Not Allowed", "Use POST to cancel a library scan.\n");
            return;
        }
        handle_scan_cancel(client);
        return;
    }

    if (strcmp(path, "/api/catalog") == 0) {
        if (strcmp(method, "GET") != 0) {
            respond_text(client, 405, "Method Not Allowed",
                         "Only GET is supported for the catalog.\n");
            return;
        }
        handle_catalog(client);
        return;
    }

    if (strcmp(path, "/api/archive/jobs") == 0) {
        if (strcmp(method, "GET") != 0) {
            respond_text(client, 405, "Method Not Allowed", "Use GET to list archive jobs.\n");
            return;
        }
        handle_archive_jobs(client);
        return;
    }

    if (strcmp(path, "/api/archive/extract") == 0) {
        if (strcmp(method, "POST") != 0) {
            respond_text(client, 405, "Method Not Allowed", "Use POST to queue archive extraction.\n");
            return;
        }
        handle_archive_extract(client, body);
        return;
    }

    {
        int id = 0;
        const char *suffix = NULL;
        if (path_id(path, "/api/archive/jobs/", &id, &suffix) &&
            strcmp(suffix, "/cancel") == 0) {
            if (strcmp(method, "POST") != 0) {
                respond_text(client, 405, "Method Not Allowed", "Use POST to cancel archive extraction.\n");
                return;
            }
            handle_archive_cancel(client, id);
            return;
        }
    }

    if (strcmp(path, "/api/downloads/proxy") == 0) {
        if (strcmp(method, "GET") == 0) {
            handle_proxy_get(client);
            return;
        }
        if (strcmp(method, "POST") == 0) {
            handle_proxy_set(client, body, body_length);
            return;
        }
        respond_text(client, 405, "Method Not Allowed",
                     "Use GET to read or POST to set the download proxy.\n");
        return;
    }

    if (strcmp(path, "/api/downloads") == 0) {
        if (strcmp(method, "GET") == 0) {
            handle_list(client);
            return;
        }
        if (strcmp(method, "POST") == 0) {
            handle_start(client, body, body_length);
            return;
        }
        respond_text(client, 405, "Method Not Allowed",
                     "Use GET to list or POST to start a download.\n");
        return;
    }

    {
        int id = 0;
        const char *suffix = NULL;

        if (path_id(path, "/api/downloads/", &id, &suffix)) {
            if (strcmp(suffix, "/cancel") == 0) {
                if (strcmp(method, "POST") != 0) {
                    respond_text(client, 405, "Method Not Allowed",
                                 "Use POST to cancel a download.\n");
                    return;
                }
                handle_cancel(client, id);
                return;
            }
            if (strcmp(suffix, "/extract") == 0) {
                if (strcmp(method, "POST") != 0) {
                    respond_text(client, 405, "Method Not Allowed",
                                 "Use POST to trigger archive extraction.\n");
                    return;
                }
                handle_extract(client, id);
                return;
            }
            if (suffix[0] == '\0') {
                if (strcmp(method, "DELETE") != 0) {
                    respond_text(client, 405, "Method Not Allowed",
                                 "Use DELETE to remove a finished download.\n");
                    return;
                }
                handle_remove(client, id);
                return;
            }
        }
    }

    respond_text(client, 404, "Not Found", "Not found\n");
}

int http_server_open(unsigned short port)
{
    int server = socket(AF_INET, SOCK_STREAM, 0);
    if (server < 0) {
        int socket_error = errno;
        rnsf_startup_log("could not create the HTTP socket: %s", strerror(socket_error));
        errno = socket_error;
        perror("socket");
        return -1;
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

    if (rnsf_singleton_bind(server, port) != 0) {
        close(server);
        return -1;
    }

    if (listen(server, 8) < 0) {
        int listen_error = errno;
        rnsf_startup_log("could not listen on port %u: %s",
                         (unsigned int)port, strerror(listen_error));
        errno = listen_error;
        perror("listen");
        close(server);
        return -1;
    }

    return server;
}

int http_server_serve(int server, unsigned short port)
{
    char lan_ip[64];

    printf("RomNotSoFun v%s (%s) listening on port %u\n", RNSF_VERSION,
           RNSF_BUILD_COMMIT, (unsigned int)port);
    printf("HTTPS downloads: %s\n",
           rnsf_downloads_https_supported() ? "enabled" : "disabled (make deps)");
    printf("Download root: %s\n", rnsf_downloads_root());
    if (rnsf_lan_ipv4(lan_ip, sizeof(lan_ip)) == 0) {
        printf("Open http://%s:%u from a device on the same network.\n",
               lan_ip, (unsigned int)port);
        rnsf_startup_log("open http://%s:%u (plain HTTP, not HTTPS)",
                         lan_ip, (unsigned int)port);
        rnsf_notify("RomNotSoFun ready: http://%s:%u", lan_ip,
                    (unsigned int)port);
    } else {
        printf("Open http://<PS5-LAN-IP>:%u from a device on the same network.\n",
               (unsigned int)port);
        rnsf_startup_log("HTTP server listening on port %u (LAN address unavailable)",
                         (unsigned int)port);
        rnsf_notify("RomNotSoFun ready on port %u (use http, not https)",
                    (unsigned int)port);
    }
    rnsf_startup_log("HTTP server listening on port %u", (unsigned int)port);

    for (;;) {
        int client = accept(server, NULL, NULL);
        if (client < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("accept");
            continue;
        }
        /*
         * The server is intentionally single-threaded. Bound each accepted
         * client's blocking I/O so an idle or stalled LAN client cannot hold
         * the request loop indefinitely.
         */
        {
            struct timeval timeout;
            timeout.tv_sec = 5;
            timeout.tv_usec = 0;
            (void)setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                             &timeout, sizeof(timeout));
            (void)setsockopt(client, SOL_SOCKET, SO_SNDTIMEO,
                             &timeout, sizeof(timeout));
        }
        serve_client(client);
        close(client);
        if (server_shutdown_requested) {
            close(server);
            return 0;
        }
    }
}
