#include "build_info.h"
#include "downloads.h"
#include "http_server.h"
#include "library.h"
#include "singleton.h"

#include <stdio.h>

int main(void)
{
    if (rnsf_singleton_prepare(7070) != 0) {
        return 2;
    }

    if (rnsf_downloads_init() != 0) {
        fprintf(stderr,
                "warning: download storage unavailable; "
                "the dashboard will still run\n");
    }

    rnsf_library_init();
    if (rnsf_library_start_scan() != 0) {
        fprintf(stderr, "warning: initial library scan could not start\n");
    }

    printf("%s v%s (%s) starting on port 7070\n",
           RNSF_APP_NAME, RNSF_VERSION, RNSF_BUILD_COMMIT);
    return http_server_run(7070);
}
