#include "rnsf_archive.h"
#include "downloads.h"
#include "startup_log.h"

#include <archive.h>
#include <archive_entry.h>
#include <dirent.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <stdint.h>
#include <sys/types.h>
#include <unistd.h>

#define RNSF_ARCHIVE_MAX_ENTRIES 50000U
#define RNSF_ARCHIVE_MAX_BYTES (64ULL * 1024ULL * 1024ULL * 1024ULL)
#define RNSF_ARCHIVE_IO_CHUNK (64U * 1024U)

static pthread_mutex_t g_archive_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_archive_cond = PTHREAD_COND_INITIALIZER;
static rnsf_archive_job g_archive_jobs[RNSF_ARCHIVE_JOBS_MAX];
static pthread_t g_archive_worker;
static int g_archive_initialized;
static int g_archive_worker_started;
static int g_archive_next_id = 1;

const char *rnsf_archive_state_name(rnsf_archive_state state)
{
    switch (state) {
    case RNSF_ARCHIVE_QUEUED: return "queued";
    case RNSF_ARCHIVE_RUNNING: return "running";
    case RNSF_ARCHIVE_DONE: return "done";
    case RNSF_ARCHIVE_ERROR: return "error";
    case RNSF_ARCHIVE_CANCELED: return "canceled";
    default: return "none";
    }
}

int rnsf_archive_available(void)
{
    int available;
    pthread_mutex_lock(&g_archive_lock);
    available = g_archive_initialized;
    pthread_mutex_unlock(&g_archive_lock);
    return available;
}

int rnsf_archive_worker_started(void)
{
    int started;
    pthread_mutex_lock(&g_archive_lock);
    started = g_archive_worker_started;
    pthread_mutex_unlock(&g_archive_lock);
    return started;
}

const char *rnsf_archive_version(void)
{
    return archive_version_string();
}

static int path_has_parent_component(const char *path)
{
    const char *cursor = path;
    while (*cursor) {
        const char *start;
        size_t length;
        while (*cursor == '/') cursor++;
        start = cursor;
        while (*cursor && *cursor != '/') cursor++;
        length = (size_t)(cursor - start);
        if (length == 2 && start[0] == '.' && start[1] == '.') return 1;
    }
    return 0;
}

static int path_under_download_root(const char *path)
{
    const char *root = rnsf_downloads_root();
    size_t length;
    if (!root || !root[0] || !path || !path[0]) return 0;
    length = strlen(root);
    while (length > 1 && root[length - 1] == '/') length--;
    if (strncmp(path, root, length) != 0) return 0;
    if (path[length] != '/' && path[length] != '\0') return 0;
    return !path_has_parent_component(path);
}

static int open_download_file_secure(const char *path, struct stat *file_info)
{
    const char *root = rnsf_downloads_root();
    size_t root_length;
    const char *relative;
    int directory_fd;
    int result_fd = -1;

    if (!path_under_download_root(path)) return -1;
    root_length = strlen(root);
    while (root_length > 1 && root[root_length - 1] == '/') root_length--;
    directory_fd = open(root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (directory_fd < 0) return -1;

    relative = path + root_length;
    while (*relative == '/') relative++;
    if (!*relative) {
        close(directory_fd);
        return -1;
    }

    while (*relative) {
        const char *start = relative;
        size_t length;
        char component[RNSF_ARCHIVE_NAME_MAX];
        const char *next;
        while (*relative && *relative != '/') relative++;
        length = (size_t)(relative - start);
        while (*relative == '/') relative++;
        next = relative;
        if (!length || length >= sizeof(component) ||
            (length == 1 && start[0] == '.') ||
            (length == 2 && start[0] == '.' && start[1] == '.')) {
            close(directory_fd);
            return -1;
        }
        memcpy(component, start, length);
        component[length] = '\0';

        if (*next) {
            int next_fd = openat(directory_fd, component,
                                 O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
            close(directory_fd);
            if (next_fd < 0) return -1;
            directory_fd = next_fd;
        } else {
            struct stat info;
            result_fd = openat(directory_fd, component,
                               O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
            close(directory_fd);
            if (result_fd < 0) return -1;
            if (fstat(result_fd, &info) != 0 || !S_ISREG(info.st_mode) ||
                info.st_size <= 0) {
                close(result_fd);
                return -1;
            }
            if (file_info) *file_info = info;
            return result_fd;
        }
    }
    close(directory_fd);
    return -1;
}

static int suffix_equal_ci(const char *value, const char *suffix)
{
    size_t value_length = strlen(value);
    size_t suffix_length = strlen(suffix);
    if (suffix_length > value_length) return 0;
    value += value_length - suffix_length;
    for (size_t i = 0; i < suffix_length; i++) {
        if (tolower((unsigned char)value[i]) !=
            tolower((unsigned char)suffix[i])) return 0;
    }
    return 1;
}

static void strip_archive_extension(char *name)
{
    static const char *extensions[] = {
        ".tar.gz", ".tar.xz", ".tar.bz2", ".tar.zst",
        ".tgz", ".txz", ".tbz2", ".tzst",
        ".zip", ".rar", ".7z", ".tar", ".gz", ".xz", ".bz2", ".zst"
    };
    for (size_t i = 0; i < sizeof(extensions) / sizeof(extensions[0]); i++) {
        if (suffix_equal_ci(name, extensions[i])) {
            name[strlen(name) - strlen(extensions[i])] = '\0';
            return;
        }
    }
}

static int path_join(char *out, size_t capacity, const char *parent,
                     const char *child)
{
    int written;
    size_t length = strlen(parent);
    if (length && parent[length - 1] == '/')
        written = snprintf(out, capacity, "%s%s", parent, child);
    else
        written = snprintf(out, capacity, "%s/%s", parent, child);
    return written > 0 && (size_t)written < capacity ? 0 : -1;
}

/*
 * Normalize harmless "." components commonly emitted by TAR tools (for
 * example "./folder/file") while rejecting absolute paths, "..", drive
 * separators and control characters. Return 1 for a root-only directory
 * entry such as "./"; callers may safely skip that entry.
 */
static int normalize_member_path(const char *path, char *out, size_t capacity)
{
    const char *cursor;
    size_t written = 0;

    if (!path || !path[0] || !out || capacity == 0 ||
        path[0] == '/' || path[0] == '\\' ||
        strchr(path, '\\') || strchr(path, ':')) return -1;
    for (cursor = path; *cursor; cursor++) {
        unsigned char value = (unsigned char)*cursor;
        if (value < 0x20 || value == 0x7f) return -1;
    }

    cursor = path;
    while (*cursor) {
        const char *start;
        size_t length;
        while (*cursor == '/') cursor++;
        start = cursor;
        while (*cursor && *cursor != '/') cursor++;
        length = (size_t)(cursor - start);
        if (length == 0) break;
        if (length == 2 && start[0] == '.' && start[1] == '.') return -1;
        if (length == 1 && start[0] == '.') continue;

        if (written != 0) {
            if (written + 1 >= capacity) return -1;
            out[written++] = '/';
        }
        if (length >= capacity - written) return -1;
        memcpy(out + written, start, length);
        written += length;
    }

    out[written] = '\\0';
    return written == 0 ? 1 : 0;
}

static int make_directory(const char *path)
{
    struct stat info;
    if (mkdir(path, 0755) == 0) return 0;
    if (errno != EEXIST) return -1;
    if (lstat(path, &info) != 0 || !S_ISDIR(info.st_mode)) return -1;
    return 0;
}

static int make_parent_directories(const char *root, const char *relative)
{
    char path[RNSF_ARCHIVE_PATH_MAX];
    size_t root_length = strlen(root);
    int written = snprintf(path, sizeof(path), "%s/%s", root, relative);
    if (written <= 0 || (size_t)written >= sizeof(path)) return -1;
    for (char *cursor = path + root_length + 1; *cursor; cursor++) {
        if (*cursor == '/') {
            *cursor = '\0';
            if (make_directory(path) != 0) return -1;
            *cursor = '/';
        }
    }
    return 0;
}

static unsigned long long available_space(const char *path)
{
    struct statvfs info;
    unsigned long long unit;
    unsigned long long blocks;
    if (statvfs(path, &info) != 0) return 0;
    unit = info.f_frsize ? (unsigned long long)info.f_frsize :
                           (unsigned long long)info.f_bsize;
    blocks = (unsigned long long)info.f_bavail;
    if (unit && blocks > (~0ULL) / unit) return ~0ULL;
    return blocks * unit;
}

static int write_all(int fd, const void *buffer, size_t length)
{
    const unsigned char *cursor = (const unsigned char *)buffer;
    size_t written = 0;
    while (written < length) {
        ssize_t count = write(fd, cursor + written, length - written);
        if (count < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (count == 0) return -1;
        written += (size_t)count;
    }
    return 0;
}

static void remove_tree(const char *path)
{
    DIR *directory = opendir(path);
    if (!directory) {
        (void)unlink(path);
        return;
    }
    for (;;) {
        struct dirent *entry = readdir(directory);
        char child[RNSF_ARCHIVE_PATH_MAX];
        struct stat info;
        if (!entry) break;
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        if (path_join(child, sizeof(child), path, entry->d_name) != 0) continue;
        if (lstat(child, &info) != 0) continue;
        if (S_ISDIR(info.st_mode)) remove_tree(child);
        else (void)unlink(child);
    }
    closedir(directory);
    (void)rmdir(path);
}

static int job_canceled(int id)
{
    int canceled = 0;
    pthread_mutex_lock(&g_archive_lock);
    for (int i = 0; i < RNSF_ARCHIVE_JOBS_MAX; i++) {
        if (g_archive_jobs[i].id == id) {
            canceled = g_archive_jobs[i].cancel_requested;
            break;
        }
    }
    pthread_mutex_unlock(&g_archive_lock);
    return canceled;
}

static void update_progress(int id, const char *path,
                            unsigned int entries, unsigned long long bytes)
{
    pthread_mutex_lock(&g_archive_lock);
    for (int i = 0; i < RNSF_ARCHIVE_JOBS_MAX; i++) {
        if (g_archive_jobs[i].id == id) {
            if (path) snprintf(g_archive_jobs[i].current_path,
                               sizeof(g_archive_jobs[i].current_path), "%s", path);
            g_archive_jobs[i].entries_done = entries;
            g_archive_jobs[i].bytes_done = bytes;
            break;
        }
    }
    pthread_mutex_unlock(&g_archive_lock);
}

static void finish_job(int id, rnsf_archive_state state,
                       const char *destination, const char *error)
{
    pthread_mutex_lock(&g_archive_lock);
    for (int i = 0; i < RNSF_ARCHIVE_JOBS_MAX; i++) {
        if (g_archive_jobs[i].id == id) {
            g_archive_jobs[i].state = state;
            g_archive_jobs[i].cancel_requested = 0;
            if (destination)
                snprintf(g_archive_jobs[i].destination,
                         sizeof(g_archive_jobs[i].destination), "%s", destination);
            if (error)
                snprintf(g_archive_jobs[i].error,
                         sizeof(g_archive_jobs[i].error), "%s", error);
            g_archive_jobs[i].current_path[0] = '\0';
            break;
        }
    }
    pthread_mutex_unlock(&g_archive_lock);
}

static int extract_archive(const rnsf_archive_job *job, char *error,
                           size_t error_size, char *destination,
                           size_t destination_size)
{
    int source_fd = -1;
    int result = -1;
    int destination_reserved = 0;
    struct stat source_info;
    struct archive *reader = NULL;
    struct archive_entry *entry = NULL;
    char staging[RNSF_ARCHIVE_PATH_MAX];
    char final_path[RNSF_ARCHIVE_PATH_MAX];
    char source_name[RNSF_ARCHIVE_NAME_MAX];
    const char *base;
    unsigned int entries = 0;
    unsigned long long bytes = 0;
    unsigned long long free_bytes = 0;

    error[0] = '\0';
    destination[0] = '\0';
    staging[0] = '\0';
    final_path[0] = '\0';

    if (!path_under_download_root(job->source)) {
        snprintf(error, error_size, "source must be inside the configured Downloads directory");
        goto done;
    }
    source_fd = open_download_file_secure(job->source, &source_info);
    if (source_fd < 0) {
        snprintf(error, error_size, "source must be a regular file inside Downloads with no symlink path components");
        goto done;
    }

    base = strrchr(job->source, '/');
    base = base ? base + 1 : job->source;
    if (strlen(base) >= sizeof(source_name)) {
        snprintf(error, error_size, "archive filename is too long");
        goto done;
    }
    memcpy(source_name, base, strlen(base) + 1);
    strip_archive_extension(source_name);
    if (!source_name[0]) snprintf(source_name, sizeof(source_name), "archive");

    {
        int n = snprintf(final_path, sizeof(final_path), "%s/%s_extracted",
                         rnsf_downloads_root(), source_name);
        int m = snprintf(staging, sizeof(staging), "%s/.rnsf-extract-%d-%d.tmp",
                         rnsf_downloads_root(), (int)getpid(), job->id);
        if (n <= 0 || (size_t)n >= sizeof(final_path) ||
            m <= 0 || (size_t)m >= sizeof(staging)) {
            snprintf(error, error_size, "extraction path is too long");
            goto done;
        }
    }
    if (mkdir(staging, 0700) != 0) {
        snprintf(error, error_size, "cannot create staging directory: %s", strerror(errno));
        goto done;
    }
    if (mkdir(final_path, 0700) != 0) {
        snprintf(error, error_size, "destination already exists or cannot be reserved");
        goto done;
    }
    destination_reserved = 1;
    free_bytes = available_space(rnsf_downloads_root());
    if (free_bytes == 0) {
        snprintf(error, error_size, "cannot determine free space in Downloads");
        goto done;
    }

    reader = archive_read_new();
    if (!reader) {
        snprintf(error, error_size, "cannot allocate archive reader");
        goto done;
    }
    (void)archive_read_support_filter_all(reader);
    (void)archive_read_support_format_all(reader);
    if (archive_read_open_fd(reader, source_fd, 64 * 1024) != ARCHIVE_OK) {
        snprintf(error, error_size, "cannot open archive: %.140s",
                 archive_error_string(reader) ? archive_error_string(reader) : "unknown format");
        goto done;
    }

    for (;;) {
        int header_result;
        const char *member;
        char normalized_member[RNSF_ARCHIVE_PATH_MAX];
        mode_t type;
        int normalized_status;
        char output_path[RNSF_ARCHIVE_PATH_MAX];

        if (job_canceled(job->id)) {
            snprintf(error, error_size, "extraction canceled");
            result = -2;
            goto done;
        }
        header_result = archive_read_next_header(reader, &entry);
        if (header_result == ARCHIVE_EOF) break;
        if (header_result != ARCHIVE_OK) {
            snprintf(error, error_size, "archive read error: %.140s",
                     archive_error_string(reader) ? archive_error_string(reader) : "unknown");
            goto done;
        }
        if (++entries > RNSF_ARCHIVE_MAX_ENTRIES) {
            snprintf(error, error_size, "archive contains too many entries");
            goto done;
        }

        member = archive_entry_pathname_utf8(entry);
        if (!member) member = archive_entry_pathname(entry);
        type = archive_entry_filetype(entry);
        if (archive_entry_symlink(entry) || archive_entry_hardlink(entry)) {
            snprintf(error, error_size, "archive links are not allowed");
            goto done;
        }
        if (type != AE_IFDIR && type != AE_IFREG && type != 0) {
            snprintf(error, error_size, "archive contains a special file");
            goto done;
        }
        normalized_status = normalize_member_path(
            member, normalized_member, sizeof(normalized_member));
        if (normalized_status < 0 || (normalized_status > 0 && type != AE_IFDIR)) {
            snprintf(error, error_size, "unsafe archive path rejected");
            goto done;
        }
        if (normalized_status > 0) continue; /* harmless root directory entry */
        member = normalized_member;

        if (path_join(output_path, sizeof(output_path), staging, member) != 0) {
            snprintf(error, error_size, "archive entry path is too long");
            goto done;
        }
        update_progress(job->id, member, entries, bytes);

        if (type == AE_IFDIR) {
            size_t length = strlen(output_path);
            while (length > 0 && output_path[length - 1] == '/') output_path[--length] = '\0';
            if (make_parent_directories(staging, member) != 0 ||
                make_directory(output_path) != 0) {
                snprintf(error, error_size, "cannot create archive directory");
                goto done;
            }
            continue;
        }

        if (make_parent_directories(staging, member) != 0) {
            snprintf(error, error_size, "cannot create archive parent directory");
            goto done;
        }
        {
            int output_fd = open(output_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW,
                                  0600);
            char buffer[RNSF_ARCHIVE_IO_CHUNK];
            if (output_fd < 0) {
                snprintf(error, error_size, "cannot create extracted file: %s", strerror(errno));
                goto done;
            }
            for (;;) {
                la_ssize_t count;
                if (job_canceled(job->id)) {
                    close(output_fd);
                    snprintf(error, error_size, "extraction canceled");
                    result = -2;
                    goto done;
                }
                count = archive_read_data(reader, buffer, sizeof(buffer));
                if (count == 0) break;
                if (count < 0) {
                    close(output_fd);
                    snprintf(error, error_size, "archive data error: %.130s",
                             archive_error_string(reader) ? archive_error_string(reader) : "unknown");
                    goto done;
                }
                if ((unsigned long long)count > RNSF_ARCHIVE_MAX_BYTES - bytes) {
                    close(output_fd);
                    snprintf(error, error_size, "expanded archive exceeds 64 GiB limit");
                    goto done;
                }
                if (bytes > free_bytes ||
                    (unsigned long long)count > free_bytes - bytes) {
                    close(output_fd);
                    snprintf(error, error_size, "not enough free space in Downloads");
                    goto done;
                }
                if (write_all(output_fd, buffer, (size_t)count) != 0) {
                    close(output_fd);
                    snprintf(error, error_size, "disk write failed: %s", strerror(errno));
                    goto done;
                }
                bytes += (unsigned long long)count;
                update_progress(job->id, member, entries, bytes);
            }
            {
                mode_t mode = archive_entry_perm(entry) & 0755;
                mode &= (mode_t)~0022;
                if (mode == 0) mode = 0644;
                (void)fchmod(output_fd, mode);
            }
            close(output_fd);
        }
    }

    if (job_canceled(job->id)) {
        snprintf(error, error_size, "extraction canceled");
        result = -2;
        goto done;
    }
    if (entries == 0) {
        snprintf(error, error_size, "archive contains no entries");
        goto done;
    }
    if (archive_read_close(reader) != ARCHIVE_OK) {
        snprintf(error, error_size, "archive did not close cleanly");
        goto done;
    }
    if (rename(staging, final_path) != 0) {
        snprintf(error, error_size, "cannot finalize extraction: %s", strerror(errno));
        goto done;
    }
    staging[0] = '\0';
    destination_reserved = 0;
    snprintf(destination, destination_size, "%s", final_path);
    result = 0;

done:
    if (reader) archive_read_free(reader);
    if (source_fd >= 0) close(source_fd);
    if (staging[0]) remove_tree(staging);
    if (destination_reserved && final_path[0]) (void)rmdir(final_path);
    return result;
}

static void *archive_worker(void *unused)
{
    (void)unused;
    for (;;) {
        int index = -1;
        rnsf_archive_job job;

        pthread_mutex_lock(&g_archive_lock);
        for (;;) {
            for (int i = 0; i < RNSF_ARCHIVE_JOBS_MAX; i++) {
                if (g_archive_jobs[i].state == RNSF_ARCHIVE_QUEUED) {
                    index = i;
                    break;
                }
            }
            if (index >= 0) break;
            pthread_cond_wait(&g_archive_cond, &g_archive_lock);
        }
        g_archive_jobs[index].state = RNSF_ARCHIVE_RUNNING;
        job = g_archive_jobs[index];
        pthread_mutex_unlock(&g_archive_lock);

        {
            char error[RNSF_ARCHIVE_ERROR_MAX];
            char destination[RNSF_ARCHIVE_PATH_MAX];
            int result = extract_archive(&job, error, sizeof(error),
                                         destination, sizeof(destination));
            if (result == 0) finish_job(job.id, RNSF_ARCHIVE_DONE, destination, NULL);
            else if (result == -2) finish_job(job.id, RNSF_ARCHIVE_CANCELED, NULL, error);
            else finish_job(job.id, RNSF_ARCHIVE_ERROR, NULL, error);
        }
    }
    return NULL;
}

/*
 * Mark the engine available without starting a background thread. On PS5 the
 * worker is created only when the first extraction is requested, keeping
 * archive startup out of the payload's critical startup path.
 */
int rnsf_archive_init(void)
{
    pthread_mutex_lock(&g_archive_lock);
    g_archive_initialized = 1;
    pthread_mutex_unlock(&g_archive_lock);
    return 0;
}

int rnsf_archive_active_count(void)
{
    int active = 0;
    pthread_mutex_lock(&g_archive_lock);
    for (int i = 0; i < RNSF_ARCHIVE_JOBS_MAX; i++) {
        if (g_archive_jobs[i].state == RNSF_ARCHIVE_QUEUED ||
            g_archive_jobs[i].state == RNSF_ARCHIVE_RUNNING) active++;
    }
    pthread_mutex_unlock(&g_archive_lock);
    return active;
}

int rnsf_archive_queue(const char *source, char *error, size_t error_size)
{
    struct stat info;
    rnsf_archive_job *slot = NULL;
    int oldest = 0;

    if (!rnsf_archive_available()) {
        snprintf(error, error_size, "archive engine is not initialized");
        return -1;
    }
    if (!rnsf_downloads_available()) {
        snprintf(error, error_size, "download storage is unavailable");
        return -1;
    }
    {
        int fd = open_download_file_secure(source, &info);
        if (fd < 0) {
            snprintf(error, error_size, "choose a regular file inside Downloads with no symlink path components");
            return -1;
        }
        close(fd);
    }

    pthread_mutex_lock(&g_archive_lock);
    for (int i = 0; i < RNSF_ARCHIVE_JOBS_MAX; i++) {
        if (g_archive_jobs[i].state == RNSF_ARCHIVE_NONE) {
            slot = &g_archive_jobs[i];
            break;
        }
        if (g_archive_jobs[i].state != RNSF_ARCHIVE_QUEUED &&
            g_archive_jobs[i].state != RNSF_ARCHIVE_RUNNING &&
            (!slot || g_archive_jobs[i].id < oldest)) {
            slot = &g_archive_jobs[i];
            oldest = g_archive_jobs[i].id;
        }
    }
    if (!slot) {
        pthread_mutex_unlock(&g_archive_lock);
        snprintf(error, error_size, "archive job queue is full");
        return -1;
    }
    memset(slot, 0, sizeof(*slot));
    slot->id = g_archive_next_id++;
    slot->state = RNSF_ARCHIVE_QUEUED;
    snprintf(slot->source, sizeof(slot->source), "%s", source);
    if (!g_archive_worker_started) {
        pthread_attr_t attributes;
        int thread_result;
        if (pthread_attr_init(&attributes) == 0) {
            /* Match the scanner's bounded worker stack instead of reserving
             * the platform's potentially large default thread stack. */
            (void)pthread_attr_setstacksize(&attributes, 1024U * 1024U);
            thread_result = pthread_create(&g_archive_worker, &attributes,
                                           archive_worker, NULL);
            pthread_attr_destroy(&attributes);
        } else {
            thread_result = pthread_create(&g_archive_worker, NULL,
                                           archive_worker, NULL);
        }
        if (thread_result != 0) {
            memset(slot, 0, sizeof(*slot));
            pthread_mutex_unlock(&g_archive_lock);
            snprintf(error, error_size, "could not start archive worker: %s",
                     strerror(thread_result));
            rnsf_startup_log("archive worker could not start on first extraction: %s",
                             strerror(thread_result));
            return -2;
        }
        g_archive_worker_started = 1;
        rnsf_startup_log("archive worker started on first extraction request");
    } else {
        pthread_cond_signal(&g_archive_cond);
    }
    {
        int id = slot->id;
        pthread_mutex_unlock(&g_archive_lock);
        return id;
    }
}

int rnsf_archive_cancel(int id)
{
    int found = 0;
    pthread_mutex_lock(&g_archive_lock);
    for (int i = 0; i < RNSF_ARCHIVE_JOBS_MAX; i++) {
        if (g_archive_jobs[i].id != id || g_archive_jobs[i].state == RNSF_ARCHIVE_NONE)
            continue;
        found = 1;
        if (g_archive_jobs[i].state == RNSF_ARCHIVE_QUEUED) {
            g_archive_jobs[i].state = RNSF_ARCHIVE_CANCELED;
            snprintf(g_archive_jobs[i].error, sizeof(g_archive_jobs[i].error),
                     "canceled before extraction started");
        } else if (g_archive_jobs[i].state == RNSF_ARCHIVE_RUNNING) {
            g_archive_jobs[i].cancel_requested = 1;
        }
        break;
    }
    pthread_mutex_unlock(&g_archive_lock);
    return found ? 0 : -1;
}

size_t rnsf_archive_snapshot(rnsf_archive_job *out, size_t capacity)
{
    size_t count = 0;
    pthread_mutex_lock(&g_archive_lock);
    for (int i = 0; i < RNSF_ARCHIVE_JOBS_MAX && count < capacity; i++) {
        if (g_archive_jobs[i].state != RNSF_ARCHIVE_NONE) out[count++] = g_archive_jobs[i];
    }
    pthread_mutex_unlock(&g_archive_lock);
    return count;
}
