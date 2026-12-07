#ifndef ROMNOTSOFUN_ARCHIVE_H
#define ROMNOTSOFUN_ARCHIVE_H

#include <stddef.h>

#define RNSF_ARCHIVE_JOBS_MAX 8
#define RNSF_ARCHIVE_PATH_MAX 512
#define RNSF_ARCHIVE_NAME_MAX 256
#define RNSF_ARCHIVE_ERROR_MAX 192

typedef enum {
    RNSF_ARCHIVE_NONE = 0,
    RNSF_ARCHIVE_QUEUED,
    RNSF_ARCHIVE_RUNNING,
    RNSF_ARCHIVE_DONE,
    RNSF_ARCHIVE_ERROR,
    RNSF_ARCHIVE_CANCELED
} rnsf_archive_state;

typedef struct {
    int id;
    rnsf_archive_state state;
    char source[RNSF_ARCHIVE_PATH_MAX];
    char destination[RNSF_ARCHIVE_PATH_MAX];
    char current_path[RNSF_ARCHIVE_NAME_MAX];
    char error[RNSF_ARCHIVE_ERROR_MAX];
    unsigned int entries_done;
    unsigned long long bytes_done;
    int cancel_requested;
} rnsf_archive_job;

int rnsf_archive_init(void);
const char *rnsf_archive_state_name(rnsf_archive_state state);
int rnsf_archive_available(void);
int rnsf_archive_worker_started(void);
const char *rnsf_archive_version(void);
int rnsf_archive_active_count(void);
/* Returns a job id, -1 for invalid input, or -2 if the worker cannot start. */
int rnsf_archive_queue(const char *source, char *error, size_t error_size);
int rnsf_archive_cancel(int id);
size_t rnsf_archive_snapshot(rnsf_archive_job *out, size_t capacity);

#endif
