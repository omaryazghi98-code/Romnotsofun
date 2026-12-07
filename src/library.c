#include "library.h"
#include "downloads.h"

#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#define RNSF_SCAN_MAX_DEPTH 4
#define RNSF_DOWNLOADS_SCAN_MAX_DEPTH 8
#define RNSF_SCAN_MAX_DIRECTORIES 20000UL
#define RNSF_PARAM_MAX_BYTES (64U * 1024U)

typedef struct {
    pthread_mutex_t lock;
    int running;
    int cancel_requested;
    unsigned long directories_scanned;
    unsigned long files_scanned;
    int item_count;
    long long completed_at;
    char current_path[RNSF_LIBRARY_PATH_MAX];
    char error[160];
    rnsf_library_item items[RNSF_LIBRARY_MAX_ITEMS];
    int volume_count;
    rnsf_storage_volume volumes[RNSF_STORAGE_MAX_VOLUMES];
} library_state;

static library_state g_library = {
    .lock = PTHREAD_MUTEX_INITIALIZER
};

typedef struct {
    rnsf_library_item *items;
    int item_count;
    rnsf_storage_volume *volumes;
    int volume_count;
    unsigned long directories_scanned;
    unsigned long files_scanned;
} scan_work;

static int is_regular_file(const char *path)
{
    struct stat info;
    return lstat(path, &info) == 0 && S_ISREG(info.st_mode);
}

static int is_directory(const char *path)
{
    struct stat info;
    return lstat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

static int path_join(char *out, size_t capacity, const char *parent,
                     const char *name)
{
    int written;
    size_t length = strlen(parent);

    if (capacity == 0 || length + 1 >= capacity) return -1;
    if (length > 0 && parent[length - 1] == '/') {
        written = snprintf(out, capacity, "%s%s", parent, name);
    } else {
        written = snprintf(out, capacity, "%s/%s", parent, name);
    }
    return written > 0 && (size_t)written < capacity ? 0 : -1;
}

static int has_suffix_ci(const char *value, const char *suffix)
{
    size_t value_length = strlen(value);
    size_t suffix_length = strlen(suffix);
    if (suffix_length > value_length) return 0;
    return strcasecmp(value + value_length - suffix_length, suffix) == 0;
}

static const char *file_format(const char *name)
{
    if (has_suffix_ci(name, ".ffpfsc")) return "ffpfsc";
    if (has_suffix_ci(name, ".ffpfs")) return "ffpfs";
    if (has_suffix_ci(name, ".ffpkg")) return "ffpkg";
    if (has_suffix_ci(name, ".exfat")) return "exfat";
    if (has_suffix_ci(name, ".pkg")) return "pkg";
    if (has_suffix_ci(name, ".zip")) return "zip";
    if (has_suffix_ci(name, ".rar") || has_suffix_ci(name, ".part1.rar") ||
        has_suffix_ci(name, ".part01.rar")) return "rar";
    if (has_suffix_ci(name, ".7z") || has_suffix_ci(name, ".7z.001")) return "7z";
    if (has_suffix_ci(name, ".tar") || has_suffix_ci(name, ".tar.gz") ||
        has_suffix_ci(name, ".tgz") || has_suffix_ci(name, ".tar.xz") ||
        has_suffix_ci(name, ".txz") || has_suffix_ci(name, ".tar.bz2") ||
        has_suffix_ci(name, ".tbz2") || has_suffix_ci(name, ".tar.zst") ||
        has_suffix_ci(name, ".tzst")) return "tar";
    if (has_suffix_ci(name, ".gz")) return "gzip";
    if (has_suffix_ci(name, ".xz")) return "xz";
    if (has_suffix_ci(name, ".bz2") || has_suffix_ci(name, ".tbz")) return "bzip2";
    if (has_suffix_ci(name, ".zst")) return "zstd";
    if (has_suffix_ci(name, ".chd")) return "chd";
    if (has_suffix_ci(name, ".iso")) return "iso";
    return NULL;
}

static int read_json_string(const char *json, const char *key, char *out,
                            size_t capacity)
{
    char pattern[64];
    const char *cursor;
    size_t used = 0;
    int written;

    if (!json || !key || !out || capacity == 0) return 0;
    out[0] = '\0';
    written = snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    if (written <= 0 || (size_t)written >= sizeof(pattern)) return 0;
    cursor = strstr(json, pattern);
    if (!cursor) return 0;
    cursor += (size_t)written;
    while (*cursor == ' ' || *cursor == '\t' || *cursor == '\r' ||
           *cursor == '\n') cursor++;
    if (*cursor++ != ':') return 0;
    while (*cursor == ' ' || *cursor == '\t' || *cursor == '\r' ||
           *cursor == '\n') cursor++;
    if (*cursor++ != '"') return 0;

    while (*cursor && *cursor != '"') {
        unsigned char value = (unsigned char)*cursor++;
        if (value == '\\' && *cursor) {
            value = (unsigned char)*cursor++;
            switch (value) {
            case '"': case '\\': case '/': break;
            case 'n': case 'r': case 't': value = ' '; break;
            default: return 0;
            }
        }
        if (value < 0x20) continue;
        if (used + 1 >= capacity) return 0;
        out[used++] = (char)value;
    }
    if (*cursor != '"') return 0;
    out[used] = '\0';
    return used > 0;
}

static int read_param_file(const char *path, char *title, size_t title_size,
                           char *title_id, size_t title_id_size)
{
    FILE *file;
    long length;
    char *buffer;
    size_t count;

    if (title_size) title[0] = '\0';
    if (title_id_size) title_id[0] = '\0';
    file = fopen(path, "rb");
    if (!file) return 0;
    if (fseek(file, 0, SEEK_END) != 0 || (length = ftell(file)) <= 0 ||
        (unsigned long)length > RNSF_PARAM_MAX_BYTES ||
        fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return 0;
    }
    buffer = (char *)malloc((size_t)length + 1);
    if (!buffer) {
        fclose(file);
        return 0;
    }
    count = fread(buffer, 1, (size_t)length, file);
    fclose(file);
    buffer[count] = '\0';

    if (title_id_size) {
        if (!read_json_string(buffer, "titleId", title_id, title_id_size))
            (void)read_json_string(buffer, "title_id", title_id, title_id_size);
    }
    if (title_size) {
        if (!read_json_string(buffer, "titleName", title, title_size))
            (void)read_json_string(buffer, "title", title, title_size);
    }
    free(buffer);
    return (title && title[0]) || (title_id && title_id[0]);
}

static int find_title_id(const char *text, char *out, size_t capacity)
{
    size_t length;
    if (!text || capacity < 10) return 0;
    length = strlen(text);
    for (size_t pos = 0; pos + 9 <= length; pos++) {
        size_t i;
        int valid = 1;
        for (i = 0; i < 4; i++) {
            unsigned char ch = (unsigned char)text[pos + i];
            if (!isalpha(ch) || !isupper(ch)) { valid = 0; break; }
        }
        if (!valid) continue;
        for (i = 4; i < 9; i++) {
            if (!isdigit((unsigned char)text[pos + i])) { valid = 0; break; }
        }
        if (valid) {
            memcpy(out, text + pos, 9);
            out[9] = '\0';
            return 1;
        }
    }
    return 0;
}

static void basename_without_extension(const char *path, char *out,
                                       size_t capacity)
{
    const char *base = strrchr(path, '/');
    const char *dot;
    size_t length;
    base = base ? base + 1 : path;
    length = strlen(base);
    dot = strrchr(base, '.');
    if (dot && dot > base) length = (size_t)(dot - base);
    if (length >= capacity) length = capacity - 1;
    memcpy(out, base, length);
    out[length] = '\0';
}

static int canceled(void)
{
    int result;
    pthread_mutex_lock(&g_library.lock);
    result = g_library.cancel_requested;
    pthread_mutex_unlock(&g_library.lock);
    return result;
}

static void progress_path(const char *path, int directory)
{
    pthread_mutex_lock(&g_library.lock);
    if (directory) g_library.directories_scanned++;
    else g_library.files_scanned++;
    snprintf(g_library.current_path, sizeof(g_library.current_path), "%s", path);
    pthread_mutex_unlock(&g_library.lock);
}

static int add_item(scan_work *work, const char *path, const char *storage,
                    const char *format, int is_dir, uint64_t size,
                    const char *title, const char *title_id)
{
    rnsf_library_item *item;
    if (work->item_count >= RNSF_LIBRARY_MAX_ITEMS) return -1;
    for (int i = 0; i < work->item_count; i++) {
        if (strcmp(work->items[i].path, path) == 0) return 0;
    }
    item = &work->items[work->item_count];
    memset(item, 0, sizeof(*item));
    item->id = work->item_count + 1;
    snprintf(item->path, sizeof(item->path), "%s", path);
    snprintf(item->storage, sizeof(item->storage), "%s", storage);
    snprintf(item->format, sizeof(item->format), "%s", format);
    if (title && title[0]) snprintf(item->title, sizeof(item->title), "%s", title);
    else basename_without_extension(path, item->title, sizeof(item->title));
    if (title_id && title_id[0]) snprintf(item->title_id, sizeof(item->title_id), "%s", title_id);
    else (void)find_title_id(path, item->title_id, sizeof(item->title_id));
    item->is_directory = is_dir;
    item->size_bytes = size;
    work->item_count++;
    return 0;
}

static int ignored_directory(const char *name)
{
    if (name[0] == '.') return 1;
    return strcmp(name, "System Volume Information") == 0 ||
           strcmp(name, "$RECYCLE.BIN") == 0 ||
           strcmp(name, "lost+found") == 0 ||
           strcmp(name, "user") == 0 ||
           strcmp(name, "system_data") == 0 ||
           strcmp(name, "shadowmount") == 0 ||
           strcmp(name, "game-library-manager") == 0 ||
           strcmp(name, "app") == 0 ||
           strcmp(name, "priv") == 0;
}

static int is_folder_game(const char *path, char *title, size_t title_size,
                          char *title_id, size_t title_id_size)
{
    char sce_sys_path[RNSF_LIBRARY_PATH_MAX];
    char param_path[RNSF_LIBRARY_PATH_MAX];
    char eboot_path[RNSF_LIBRARY_PATH_MAX];
    if (path_join(sce_sys_path, sizeof(sce_sys_path), path, "sce_sys") != 0 ||
        path_join(param_path, sizeof(param_path), sce_sys_path, "param.json") != 0 ||
        path_join(eboot_path, sizeof(eboot_path), path, "eboot.bin") != 0) {
        return 0;
    }
    if (!is_directory(sce_sys_path) || !is_regular_file(param_path) ||
        !is_regular_file(eboot_path)) return 0;
    (void)read_param_file(param_path, title, title_size, title_id, title_id_size);
    if (!title_id[0]) (void)find_title_id(path, title_id, title_id_size);
    if (!title[0]) basename_without_extension(path, title, title_size);
    return 1;
}

static int path_is_under_downloads(const char *path)
{
    const char *root = rnsf_downloads_root();
    size_t length;
    if (!root || !root[0] || !path) return 0;
    length = strlen(root);
    while (length > 1 && root[length - 1] == '/') length--;
    return strncmp(path, root, length) == 0 &&
           (path[length] == '/' || path[length] == '\0');
}

static void walk_directory(scan_work *work, const char *directory,
                           const char *storage, unsigned int depth,
                           dev_t root_device)
{
    DIR *handle;
    struct dirent *entry;
    if (depth > (path_is_under_downloads(directory) ?
                 RNSF_DOWNLOADS_SCAN_MAX_DEPTH : RNSF_SCAN_MAX_DEPTH) ||
        canceled() || work->directories_scanned >= RNSF_SCAN_MAX_DIRECTORIES) return;
    progress_path(directory, 1);
    work->directories_scanned++;
    handle = opendir(directory);
    if (!handle) return;

    while (!canceled() && (entry = readdir(handle)) != NULL) {
        char full_path[RNSF_LIBRARY_PATH_MAX];
        struct stat info;
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        if (path_join(full_path, sizeof(full_path), directory, entry->d_name) != 0)
            continue;
        if (lstat(full_path, &info) != 0) continue;

        if (S_ISREG(info.st_mode)) {
            const char *format = file_format(entry->d_name);
            progress_path(full_path, 0);
            work->files_scanned++;
            if (format || path_is_under_downloads(full_path)) {
                (void)add_item(work, full_path, storage,
                               format ? format : "file", 0,
                               (uint64_t)info.st_size, NULL, NULL);
            }
            continue;
        }

        if (!S_ISDIR(info.st_mode) || info.st_dev != root_device ||
            ignored_directory(entry->d_name)) continue;

        {
            char title[128] = "";
            char title_id[16] = "";
            if (is_folder_game(full_path, title, sizeof(title),
                               title_id, sizeof(title_id))) {
                (void)add_item(work, full_path, storage, "folder", 1, 0,
                               title, title_id);
                continue;
            }
        }
        if (depth < RNSF_SCAN_MAX_DEPTH) {
            walk_directory(work, full_path, storage, depth + 1, root_device);
        }
    }
    closedir(handle);
}

static uint64_t block_bytes(uint64_t blocks, uint64_t block_size)
{
    if (block_size && blocks > UINT64_MAX / block_size) return UINT64_MAX;
    return blocks * block_size;
}

static int add_volume(scan_work *work, const char *mount, const char *label,
                      const char *kind, int require_mountpoint)
{
    struct stat info;
    struct stat parent_info;
    struct statvfs vfs;
    rnsf_storage_volume *volume;
    const char *parent = strcmp(mount, "/data") == 0 ? "/" : "/mnt";
    if (work->volume_count >= RNSF_STORAGE_MAX_VOLUMES ||
        stat(mount, &info) != 0 || !S_ISDIR(info.st_mode)) return 0;
    if (require_mountpoint && stat(parent, &parent_info) == 0 &&
        info.st_dev == parent_info.st_dev) return 0;

    volume = &work->volumes[work->volume_count++];
    memset(volume, 0, sizeof(*volume));
    snprintf(volume->mount, sizeof(volume->mount), "%s", mount);
    snprintf(volume->label, sizeof(volume->label), "%s", label);
    snprintf(volume->kind, sizeof(volume->kind), "%s", kind);
    volume->present = 1;
    if (statvfs(mount, &vfs) == 0) {
        uint64_t unit = vfs.f_frsize ? (uint64_t)vfs.f_frsize :
                                       (uint64_t)vfs.f_bsize;
        volume->total_bytes = block_bytes((uint64_t)vfs.f_blocks, unit);
        volume->available_bytes = block_bytes((uint64_t)vfs.f_bavail, unit);
    }
    return 1;
}

static void detect_volumes(scan_work *work)
{
    const char *override = getenv("RNSF_SCAN_ROOTS");
    if (override && override[0]) {
        char buffer[2048];
        char *save = NULL;
        int index = 0;
        snprintf(buffer, sizeof(buffer), "%s", override);
        for (char *root = strtok_r(buffer, ";", &save);
             root && index < RNSF_STORAGE_MAX_VOLUMES;
             root = strtok_r(NULL, ";", &save)) {
            char label[48];
            while (*root == ' ') root++;
            snprintf(label, sizeof(label), "Test drive %d", index + 1);
            (void)add_volume(work, root, label, "test", 0);
            index++;
        }
        return;
    }

    (void)add_volume(work, "/data", "Internal SSD", "internal", 0);
    (void)add_volume(work, "/mnt/ext0", "Extended storage 0", "extended", 1);
    (void)add_volume(work, "/mnt/ext1", "Extended storage 1", "extended", 1);
    for (int i = 0; i < 8; i++) {
        char mount[32];
        char label[48];
        snprintf(mount, sizeof(mount), "/mnt/usb%d", i);
        snprintf(label, sizeof(label), "USB storage %d", i);
        (void)add_volume(work, mount, label, "usb", 1);
    }
}

static void scan_internal_roots(scan_work *work,
                                const rnsf_storage_volume *volume)
{
    struct stat info;
    if (stat(volume->mount, &info) == 0) {
        walk_directory(work, volume->mount, volume->label, 0, info.st_dev);
    }
}

static void *scan_worker(void *unused)
{
    scan_work *work;
    int was_canceled;
    (void)unused;
    work = (scan_work *)calloc(1, sizeof(*work));
    if (!work) {
        pthread_mutex_lock(&g_library.lock);
        snprintf(g_library.error, sizeof(g_library.error), "not enough memory for a scan");
        g_library.running = 0;
        g_library.completed_at = (long long)time(NULL);
        pthread_mutex_unlock(&g_library.lock);
        return NULL;
    }
    work->items = (rnsf_library_item *)calloc(RNSF_LIBRARY_MAX_ITEMS,
                                               sizeof(rnsf_library_item));
    work->volumes = (rnsf_storage_volume *)calloc(RNSF_STORAGE_MAX_VOLUMES,
                                                   sizeof(rnsf_storage_volume));
    if (!work->items || !work->volumes) {
        free(work->items);
        free(work->volumes);
        free(work);
        pthread_mutex_lock(&g_library.lock);
        snprintf(g_library.error, sizeof(g_library.error), "not enough memory for a scan");
        g_library.running = 0;
        g_library.completed_at = (long long)time(NULL);
        pthread_mutex_unlock(&g_library.lock);
        return NULL;
    }

    detect_volumes(work);
    pthread_mutex_lock(&g_library.lock);
    g_library.volume_count = work->volume_count;
    memcpy(g_library.volumes, work->volumes,
           sizeof(rnsf_storage_volume) * (size_t)work->volume_count);
    pthread_mutex_unlock(&g_library.lock);

    /*
     * Scan the configured Downloads directory first. This prevents a large
     * internal data tree from consuming the bounded inventory before files
     * explicitly managed by this application are indexed.
     */
    if (!canceled()) {
        const char *downloads_root = rnsf_downloads_root();
        struct stat downloads_info;
        if (downloads_root && downloads_root[0] &&
            stat(downloads_root, &downloads_info) == 0 &&
            S_ISDIR(downloads_info.st_mode)) {
            walk_directory(work, downloads_root, "Downloads", 0,
                           downloads_info.st_dev);
        }
    }

    for (int i = 0; i < work->volume_count && !canceled(); i++) {
        const rnsf_storage_volume *volume = &work->volumes[i];
        if (strcmp(volume->kind, "internal") == 0) {
            scan_internal_roots(work, volume);
        } else {
            struct stat info;
            if (stat(volume->mount, &info) == 0) {
                walk_directory(work, volume->mount, volume->label, 0, info.st_dev);
            }
        }
    }

    was_canceled = canceled();
    pthread_mutex_lock(&g_library.lock);
    memcpy(g_library.items, work->items,
           sizeof(rnsf_library_item) * (size_t)work->item_count);
    g_library.item_count = work->item_count;
    g_library.volume_count = work->volume_count;
    memcpy(g_library.volumes, work->volumes,
           sizeof(rnsf_storage_volume) * (size_t)work->volume_count);
    g_library.directories_scanned = work->directories_scanned;
    g_library.files_scanned = work->files_scanned;
    g_library.cancel_requested = 0;
    g_library.running = 0;
    g_library.completed_at = (long long)time(NULL);
    g_library.current_path[0] = '\0';
    if (was_canceled) {
        snprintf(g_library.error, sizeof(g_library.error), "Scan canceled; partial results retained");
    } else if (work->volume_count == 0) {
        snprintf(g_library.error, sizeof(g_library.error), "No accessible storage volumes found");
    } else {
        g_library.error[0] = '\0';
    }
    pthread_mutex_unlock(&g_library.lock);

    free(work->items);
    free(work->volumes);
    free(work);
    return NULL;
}

void rnsf_library_init(void)
{
    /* The static state and mutex are ready before the first scan. */
}

int rnsf_library_start_scan(void)
{
    pthread_attr_t attributes;
    pthread_t thread;
    int result;

    pthread_mutex_lock(&g_library.lock);
    if (g_library.running) {
        pthread_mutex_unlock(&g_library.lock);
        return 1;
    }
    g_library.running = 1;
    g_library.cancel_requested = 0;
    g_library.directories_scanned = 0;
    g_library.files_scanned = 0;
    g_library.completed_at = 0;
    g_library.error[0] = '\0';
    g_library.current_path[0] = '\0';
    pthread_mutex_unlock(&g_library.lock);

    if (pthread_attr_init(&attributes) != 0) {
        pthread_mutex_lock(&g_library.lock);
        g_library.running = 0;
        pthread_mutex_unlock(&g_library.lock);
        return -1;
    }
    (void)pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    (void)pthread_attr_setstacksize(&attributes, 1024U * 1024U);
    result = pthread_create(&thread, &attributes, scan_worker, NULL);
    pthread_attr_destroy(&attributes);
    if (result != 0) {
        pthread_mutex_lock(&g_library.lock);
        g_library.running = 0;
        snprintf(g_library.error, sizeof(g_library.error), "Could not start scan thread");
        pthread_mutex_unlock(&g_library.lock);
        return -1;
    }
    return 0;
}

void rnsf_library_cancel_scan(void)
{
    pthread_mutex_lock(&g_library.lock);
    if (g_library.running) g_library.cancel_requested = 1;
    pthread_mutex_unlock(&g_library.lock);
}

size_t rnsf_library_snapshot(rnsf_library_item *out, size_t capacity,
                             rnsf_library_status *status)
{
    size_t copied;
    pthread_mutex_lock(&g_library.lock);
    if (status) {
        memset(status, 0, sizeof(*status));
        status->running = g_library.running;
        status->cancel_requested = g_library.cancel_requested;
        status->directories_scanned = g_library.directories_scanned;
        status->files_scanned = g_library.files_scanned;
        status->item_count = g_library.item_count;
        status->completed_at = g_library.completed_at;
        snprintf(status->current_path, sizeof(status->current_path), "%s",
                 g_library.current_path);
        snprintf(status->error, sizeof(status->error), "%s", g_library.error);
    }
    copied = (size_t)g_library.item_count;
    if (copied > capacity) copied = capacity;
    if (out && copied)
        memcpy(out, g_library.items, sizeof(rnsf_library_item) * copied);
    pthread_mutex_unlock(&g_library.lock);
    return copied;
}

size_t rnsf_storage_snapshot(rnsf_storage_volume *out, size_t capacity)
{
    size_t copied;
    pthread_mutex_lock(&g_library.lock);
    copied = (size_t)g_library.volume_count;
    if (copied > capacity) copied = capacity;
    if (out && copied)
        memcpy(out, g_library.volumes, sizeof(rnsf_storage_volume) * copied);
    pthread_mutex_unlock(&g_library.lock);
    return copied;
}
