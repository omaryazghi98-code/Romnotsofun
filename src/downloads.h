#ifndef ROMNOTSOFUN_DOWNLOADS_H
#define ROMNOTSOFUN_DOWNLOADS_H

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#define RNSF_DOWNLOADS_MAX 32
#define RNSF_DOWNLOAD_URL_MAX 512
#define RNSF_DOWNLOAD_NAME_MAX 128
#define RNSF_DOWNLOAD_ERR_MAX 192
#define RNSF_DOWNLOAD_NOTE_MAX 160
#define RNSF_PROXY_MAX_ENTRIES 8
#define RNSF_PROXY_HOST_MAX 256
#define RNSF_PROXY_AUTH_MAX 344 /* base64 of "user:password" up to 255 bytes */

typedef enum {
    RNSF_DL_NONE = 0,
    RNSF_DL_QUEUED,
    RNSF_DL_RUNNING,
    RNSF_DL_DONE,
    RNSF_DL_ERROR,
    RNSF_DL_CANCELED
} rnsf_dl_state;

typedef struct {
    int id;
    rnsf_dl_state state;
    char url[RNSF_DOWNLOAD_URL_MAX];
    char filename[RNSF_DOWNLOAD_NAME_MAX];
    char error[RNSF_DOWNLOAD_ERR_MAX];
    char tls_note[RNSF_DOWNLOAD_NOTE_MAX];
    long long bytes_done;
    long long bytes_total; /* -1 when the server did not say */
    long long resumed_from; /* bytes already on disk when a Range resume began */
    int tls;               /* -1 plain http,0 https unverified,1 verified */
    time_t created_at;
    time_t finished_at;
    char part[RNSF_DOWNLOAD_NAME_MAX + 8]; /* staged .part name, journal only */
    int cancel_requested;  /* internal flag, guarded by the job lock */
} rnsf_dl_job;

/*
 * Choose a download root, prepare it, and start the background worker.
 * Returns0 on success. The service can still run when this fails; download
 * requests will report an error instead.
 */
int rnsf_downloads_init(void);

/* Whether download storage and its worker are available. */
int rnsf_downloads_available(void);

/* Number of queued or running jobs; used to block unsafe payload handovers. */
int rnsf_downloads_active_count(void);

/* Root directory used for completed files. Always a valid string. */
const char *rnsf_downloads_root(void);

/* Whether this build can fetch https:// URLs. */
bool rnsf_downloads_https_supported(void);

/*
 * Configure the HTTP proxy (or proxy pool) used for download traffic.
 *
 * `spec` is a comma- or newline-separated list of up to RNSF_PROXY_MAX_ENTRIES
 * entries, each of the form `http://[user:password@]host:port` (a bare
 * `host:port` also works). Each download is assigned one entry for its whole
 * lifetime, so a pool spreads jobs across several egress IPs while keeping a
 * single job's page resolution and file fetch on the same IP.
 *
 * An empty string, "none", "off" or "direct" clears the proxy and makes the
 * console connect directly. Returns 0 on success, -1 with a message in `err`.
 * The setting is persisted next to the job journal and also honours the
 * RNSF_DOWNLOAD_PROXY / RNSF_PROXY_LIST environment variables at startup.
 */
int rnsf_downloads_set_proxy(const char *spec, char *err, size_t err_size);

/* Number of configured proxy entries (0 means direct connections). */
int rnsf_downloads_proxy_count(void);

/*
 * Read one configured proxy for display. Credentials are never returned;
 * `has_auth` reports whether the entry carries Proxy-Authorization.
 * Returns 0 on success, -1 for an out-of-range index.
 */
int rnsf_downloads_proxy_get(int index, char *host, size_t host_cap,
                             char *port, size_t port_cap, int *has_auth);

/*
 * Queue a download. `filename` may be NULL or empty; a name is then derived
 * from the URL. Returns the job id (>=1) or -1 with a message in `err`.
 */
int rnsf_downloads_start(const char *url, const char *filename,
                         char *err, size_t err_size);

/* Request cancellation of a queued or running job. -1 when not found. */
int rnsf_downloads_cancel(int id);

/* Remove a finished job.0 ok, -1 not found, -2 still queued or running. */
int rnsf_downloads_remove(int id);

/* Copy the current jobs into `out`. Returns the number copied. */
size_t rnsf_downloads_snapshot(rnsf_dl_job *out, size_t capacity);

/* Find one job by id. Returns0 on success, -1 when not found. */
int rnsf_downloads_get(int id, rnsf_dl_job *out);

const char *rnsf_dl_state_name(rnsf_dl_state state);

#endif
