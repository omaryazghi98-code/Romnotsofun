#include "build_info.h"
#include "downloads.h"
#include "rnsf_archive.h"
#include "http_server.h"
#include "library.h"
#include "notify.h"
#include "startup_log.h"

#include <unistd.h>

#ifdef RNSF_PS5
#include <pthread.h>

typedef struct {
    int server;
    int result;
} rnsf_http_thread_args;

static void *rnsf_http_thread(void *opaque)
{
    rnsf_http_thread_args *args = (rnsf_http_thread_args *)opaque;
    args->result = http_server_serve(args->server, 7070);
    return NULL;
}
#endif

static void initialize_downloads(void)
{
    rnsf_startup_log("initializing download storage and worker");
    if (rnsf_downloads_init() != 0) {
        rnsf_startup_log("download subsystem unavailable; dashboard will remain online");
    } else {
        rnsf_startup_log("download subsystem ready; root: %s", rnsf_downloads_root());
    }
}

static void initialize_archive(void)
{
    rnsf_startup_log("initializing archive engine; worker will start on first extraction");
    if (rnsf_archive_init() != 0) {
        rnsf_startup_log("archive engine could not be initialized");
    } else {
        rnsf_startup_log("archive engine ready: %s; worker deferred until first extraction",
                         rnsf_archive_version());
    }
}

static void initialize_library(void)
{
    rnsf_library_init();
    rnsf_startup_log("library scanner ready; initial scan deferred until requested");
}

int main(void)
{
    rnsf_startup_log_init();
    rnsf_startup_log("%s v%s (%s) starting, pid %ld",
                     RNSF_APP_NAME, RNSF_VERSION, RNSF_BUILD_COMMIT,
                     (long)getpid());
    rnsf_startup_log("startup log: %s", rnsf_startup_log_path());
    rnsf_notify("RomNotSoFun %s starting", RNSF_VERSION);

    /*
     * Bind before touching storage or starting background work. This also
     * makes single-instance handover deterministic.
     */
    int server = http_server_open(7070);
    if (server < 0) {
        rnsf_startup_log("startup aborted: port 7070 is unavailable");
        rnsf_notify("RomNotSoFun failed to start; see /data/RomNotSoFun/startup.log");
        return 2;
    }
    rnsf_notify("RomNotSoFun: port 7070 is open");
    /* Engine setup is lightweight; only the first extraction creates a worker. */
    initialize_archive();

#ifdef RNSF_PS5
    /*
     * Start accepting HTTP requests independently from storage initialization.
     * A slow or unavailable mount must not prevent the dashboard from coming
     * online. Download and archive readiness are exposed through /api/health.
     * The archive engine is configured here, but its worker starts only when
     * the first extraction is requested.
     */
    rnsf_http_thread_args args = { server, -1 };
    pthread_t http_thread;
    int thread_result = pthread_create(&http_thread, NULL, rnsf_http_thread, &args);
    if (thread_result == 0) {
        rnsf_startup_log("HTTP request loop launched on dedicated thread");
        initialize_downloads();
        initialize_library();
        thread_result = pthread_join(http_thread, NULL);
        if (thread_result != 0) {
            rnsf_startup_log("could not join HTTP thread: %d", thread_result);
            return 3;
        }
        rnsf_startup_log("HTTP server exited with status %d", args.result);
        return args.result;
    }

    rnsf_startup_log("could not create HTTP thread (%d); using synchronous fallback",
                     thread_result);
    initialize_downloads();
    initialize_library();
#else
    initialize_downloads();
    initialize_library();
#endif

    rnsf_startup_log("entering the HTTP request loop");
    int result = http_server_serve(server, 7070);
    rnsf_startup_log("HTTP server exited with status %d", result);
    return result;
}
