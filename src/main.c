#include "build_info.h"
#include "downloads.h"
#include "http_server.h"
#include "library.h"
#include "singleton.h"
#include "startup_log.h"

int main(void)
{
    rnsf_startup_log_init();
    rnsf_startup_log("%s v%s (%s) starting",
                     RNSF_APP_NAME, RNSF_VERSION, RNSF_BUILD_COMMIT);
    rnsf_startup_log("startup log: %s", rnsf_startup_log_path());

    if (rnsf_singleton_prepare(7070) != 0) {
        rnsf_startup_log("startup aborted by the single-instance check");
        return 2;
    }
    rnsf_startup_log("single-instance check passed");

    if (rnsf_downloads_init() != 0) {
        rnsf_startup_log("warning: download storage unavailable; the dashboard will still run");
    } else {
        rnsf_startup_log("download root: %s", rnsf_downloads_root());
    }

    rnsf_library_init();
    if (rnsf_library_start_scan() != 0) {
        rnsf_startup_log("warning: initial library scan could not start");
    } else {
        rnsf_startup_log("initial library scan started");
    }

    rnsf_startup_log("starting the HTTP server on port 7070");
    int result = http_server_run(7070);
    rnsf_startup_log("HTTP server exited with status %d", result);
    return result;
}
