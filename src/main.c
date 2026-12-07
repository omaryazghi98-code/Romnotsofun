#include "build_info.h"
#include "downloads.h"
#include "rnsf_archive.h"
#include "http_server.h"
#include "library.h"
#include "notify.h"
#include "startup_log.h"

#include <unistd.h>

int main(void)
{
    rnsf_startup_log_init();
    rnsf_startup_log("%s v%s (%s) starting, pid %ld",
                     RNSF_APP_NAME, RNSF_VERSION, RNSF_BUILD_COMMIT,
                     (long)getpid());
    rnsf_startup_log("startup log: %s", rnsf_startup_log_path());
    rnsf_notify("RomNotSoFun %s starting", RNSF_VERSION);

    /*
     * Bind before touching storage or starting background work. Once this
     * returns, the process owns the port, so an active payload can expose the
     * dashboard as early as possible.
     */
    int server = http_server_open(7070);
    if (server < 0) {
        rnsf_startup_log("startup aborted: port 7070 is unavailable");
        rnsf_notify("RomNotSoFun failed to start; see /data/RomNotSoFun/startup.log");
        return 2;
    }
    rnsf_notify("RomNotSoFun: port 7070 is open");

#ifdef RNSF_PS5
    /*
     * Temporary startup isolation build: the console log shows that rc.60
     * stops immediately before entering http_server_serve(). Do not create
     * either background worker here. If the dashboard remains reachable,
     * re-enable these workers individually to identify the failing init.
     */
    rnsf_startup_log("diagnostic mode: downloads and archive workers skipped");
    rnsf_startup_log("diagnostic mode: automatic storage scan skipped");
#else
    if (rnsf_downloads_init() != 0) {
        rnsf_startup_log("warning: download storage unavailable; the dashboard will still run");
    } else {
        rnsf_startup_log("download root: %s", rnsf_downloads_root());
    }

    if (rnsf_archive_init() != 0) {
        rnsf_startup_log("warning: archive worker could not start");
    } else {
        rnsf_startup_log("archive engine ready: %s", rnsf_archive_version());
    }

    rnsf_library_init();
    /*
     * Storage traversal is deliberately on-demand. Keep recursive mount
     * scanning out of the payload's critical startup path so the HTTP server
     * remains reachable even on firmware/mount layouts that stress scanning.
     * The dashboard's Scan downloads / Scan library buttons call the same
     * scanner through /api/library/scan.
     */
    rnsf_startup_log("library scanner ready; initial scan deferred until requested");
#endif

    rnsf_startup_log("entering the HTTP request loop");
    int result = http_server_serve(server, 7070);
    rnsf_startup_log("HTTP server exited with status %d", result);
    return result;
}
