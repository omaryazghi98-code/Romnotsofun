#ifndef ROMNOTSOFUN_TLS_H
#define ROMNOTSOFUN_TLS_H

#include <stddef.h>
#include <sys/types.h>

/*
 * TLS is optional at build time. When the build links mbedTLS,
 * RNSF_HAVE_MBEDTLS is defined and the console/host can fetch https:// URLs.
 * Without it the download engine still works, but only plain http:// is allowed.
 */
#if defined(RNSF_HAVE_MBEDTLS)
#define RNSF_TLS_ENABLED 1
#else
#define RNSF_TLS_ENABLED 0
#endif

typedef struct rnsf_tls rnsf_tls;

#if RNSF_TLS_ENABLED

/*
 * Wrap an already-connected stream socket in a TLS client session.
 * `host` is used for SNI and certificate name checks. When `insecure` is
 * non-zero the certificate chain is not verified. If verification is skipped
 * for any other reason (for example no CA bundle was found), a human readable
 * explanation is written to `note`. Returns NULL on failure and fills `err`.
 */
rnsf_tls *rnsf_tls_client(int fd, const char *host, int insecure,
                          char *err, size_t err_size,
                          char *note, size_t note_size);

/*
 * Read/write through the session.
 *  >0 : bytes transferred
 *   0 : orderly close (read) or zero-length write
 *  -1 : fatal error, `err` is filled when err_size > 0
 *  -2 : timeout or would-block on the underlying socket
 */
ssize_t rnsf_tls_read(rnsf_tls *tls, void *buffer, size_t length,
                      char *err, size_t err_size);
ssize_t rnsf_tls_write(rnsf_tls *tls, const void *buffer, size_t length,
                       char *err, size_t err_size);

/* 1 when the peer certificate was verified during the handshake. */
int rnsf_tls_peer_verified(const rnsf_tls *tls);

void rnsf_tls_free(rnsf_tls *tls);

#else /* !RNSF_TLS_ENABLED: no-op stubs so callers need no ifdefs. */

static inline rnsf_tls *rnsf_tls_client(int fd, const char *host, int insecure,
                                        char *err, size_t err_size,
                                        char *note, size_t note_size)
{
    (void)fd;
    (void)host;
    (void)insecure;
    (void)err;
    (void)err_size;
    (void)note;
    (void)note_size;
    return NULL;
}

static inline ssize_t rnsf_tls_read(rnsf_tls *tls, void *buffer, size_t length,
                                    char *err, size_t err_size)
{
    (void)tls;
    (void)buffer;
    (void)length;
    (void)err;
    (void)err_size;
    return -1;
}

static inline ssize_t rnsf_tls_write(rnsf_tls *tls, const void *buffer,
                                     size_t length, char *err, size_t err_size)
{
    (void)tls;
    (void)buffer;
    (void)length;
    (void)err;
    (void)err_size;
    return -1;
}

static inline int rnsf_tls_peer_verified(const rnsf_tls *tls)
{
    (void)tls;
    return 0;
}

static inline void rnsf_tls_free(rnsf_tls *tls)
{
    (void)tls;
}

#endif /* RNSF_TLS_ENABLED */

#endif /* ROMNOTSOFUN_TLS_H */
