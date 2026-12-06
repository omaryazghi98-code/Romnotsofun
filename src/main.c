#include "downloads.h"
#include "http_server.h"

#include <stdio.h>

int main(void)
{
    if (rnsf_downloads_init() != 0) {
        fprintf(stderr,
                "warning: download storage unavailable; "
                "the dashboard will still run\n");
    }
    return http_server_run(7070);
}
