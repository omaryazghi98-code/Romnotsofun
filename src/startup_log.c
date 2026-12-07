#include "startup_log.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define RNSF_STARTUP_LOG_LINE 640

static FILE *startup_log_file;
static char startup_log_name[512];

static int open_startup_log(const char *path)
{
    FILE *file = fopen(path, "a");
    size_t length;

    if (file == NULL) {
        return -1;
    }

    startup_log_file = file;
    length = strlen(path);
    if (length >= sizeof(startup_log_name)) {
        length = sizeof(startup_log_name) - 1;
    }
    memcpy(startup_log_name, path, length);
    startup_log_name[length] = '\0';
    return 0;
}

void rnsf_startup_log_init(void)
{
    const char *override = getenv("RNSF_STARTUP_LOG");

    startup_log_file = NULL;
    startup_log_name[0] = '\0';

    if (override != NULL && override[0] != '\0') {
        if (open_startup_log(override) == 0) {
            return;
        }
    }

    /*
     * /data is the only persistent writable location on the console. The
     * download root already lives under the same directory, so prefer it for
     * the startup log as well. If it is not writable, keep the diagnostic
     * fallbacks so a failed launch still leaves evidence somewhere.
     */
    if (mkdir("/data/RomNotSoFun", 0755) == 0 || errno == EEXIST) {
        if (open_startup_log("/data/RomNotSoFun/startup.log") == 0) {
            return;
        }
    }

    if (open_startup_log("/tmp/romnotsofun-startup.log") == 0) {
        return;
    }

    (void)open_startup_log("startup.log");
}

const char *rnsf_startup_log_path(void)
{
    return startup_log_name[0] != '\0' ? startup_log_name : "(unavailable)";
}

void rnsf_startup_log(const char *format, ...)
{
    char message[RNSF_STARTUP_LOG_LINE];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(message, sizeof(message), format, arguments);
    va_end(arguments);

    if (startup_log_file != NULL) {
        fprintf(startup_log_file, "[%ld] %s\n", (long)time(NULL), message);
        fflush(startup_log_file);
    }

    fprintf(stderr, "[startup] %s\n", message);
}
