#ifndef ROMNOTSOFUN_STARTUP_LOG_H
#define ROMNOTSOFUN_STARTUP_LOG_H

void rnsf_startup_log_init(void);
void rnsf_startup_log(const char *format, ...);
const char *rnsf_startup_log_path(void);

#endif
