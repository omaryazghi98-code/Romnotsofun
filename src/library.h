#ifndef ROMNOTSOFUN_LIBRARY_H
#define ROMNOTSOFUN_LIBRARY_H

#include <stddef.h>
#include <stdint.h>

#define RNSF_LIBRARY_MAX_ITEMS 2048
#define RNSF_STORAGE_MAX_VOLUMES 16
#define RNSF_LIBRARY_PATH_MAX 512

typedef struct {
    int id;
    char title[128];
    char title_id[16];
    char format[16];
    char storage[40];
    char path[RNSF_LIBRARY_PATH_MAX];
    uint64_t size_bytes;
    int is_directory;
} rnsf_library_item;

typedef struct {
    char mount[64];
    char label[48];
    char kind[16];
    uint64_t total_bytes;
    uint64_t available_bytes;
    int present;
} rnsf_storage_volume;

typedef struct {
    int running;
    int cancel_requested;
    unsigned long directories_scanned;
    unsigned long files_scanned;
    int item_count;
    long long completed_at;
    char current_path[RNSF_LIBRARY_PATH_MAX];
    char error[160];
} rnsf_library_status;

void rnsf_library_init(void);
int rnsf_library_start_scan(void);
void rnsf_library_cancel_scan(void);
size_t rnsf_library_snapshot(rnsf_library_item *out, size_t capacity,
                             rnsf_library_status *status);
size_t rnsf_storage_snapshot(rnsf_storage_volume *out, size_t capacity);

#endif
