#include "tls.h"

#if RNSF_TLS_ENABLED

#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/error.h"
#include "mbedtls/net_sockets.h" /* MBEDTLS_ERR_NET_* error codes only */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/random.h>
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

struct rnsf_tls {
    int fd;
    int verified;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_x509_crt ca;
};

/* Cryptographic randomness for the TLS handshake. */
static int rnsf_rng(void *context, unsigned char *output, size_t length)
{
    (void)context;
#if defined(__linux__)
    size_t filled = 0;
    while (filled < length) {
        ssize_t count = getrandom(output + filled, length - filled, 0);
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        filled += (size_t)count;
    }
    return 0;
#else
    arc4random_buf(output, length);
    return 0;
#endif
}

static const char *const ca_candidates[] = {
    "/etc/ssl/certs/ca-certificates.crt",
    "/etc/ssl/cert.pem",
    "/etc/pki/tls/certs/ca-bundle.crt",
    "/etc/ssl/certs/ca-bundle.crt",
    "/usr/local/share/certs/ca-root-nss.crt",
    "/data/RomNotSoFun/ca-bundle.pem",
    NULL
};

/*
 * Load trust anchors.
 * Returns 1 when a bundle was loaded,0 when verification must be skipped
 * (with an explanation in `note`), and -1 when an explicitly configured
 * bundle could not be read.
 */
static int load_ca(mbedtls_x509_crt *ca, char *note, size_t note_size)
{
    const char *env = getenv("RNSF_CA_BUNDLE");

    if (env != NULL && env[0] != '\0') {
        if (strcmp(env, "none") == 0) {
            if (note != NULL && note_size > 0) {
                snprintf(note, note_size,
                         "certificate verification disabled (RNSF_CA_BUNDLE=none)");
            }
            return 0;
        }
        if (mbedtls_x509_crt_parse_file(ca, env) == 0) {
            return 1;
        }
        return -1;
    }

    for (int i = 0; ca_candidates[i] != NULL; i++) {
        if (mbedtls_x509_crt_parse_file(ca, ca_candidates[i]) == 0) {
            return 1;
        }
    }

    if (note != NULL && note_size > 0) {
        snprintf(note, note_size,
                 "no CA bundle found; certificate not verified "
                 "(set RNSF_CA_BUNDLE to enable verification)");
    }
    return 0;
}

static int bio_send(void *context, const unsigned char *buffer, size_t length)
{
    rnsf_tls *tls = (rnsf_tls *)context;
    for (;;) {
        ssize_t count = send(tls->fd, buffer, length, MSG_NOSIGNAL);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count < 0) {
            return MBEDTLS_ERR_NET_SEND_FAILED;
        }
        return (int)count;
    }
}

static int bio_recv(void *context, unsigned char *buffer, size_t length)
{
    rnsf_tls *tls = (rnsf_tls *)context;
    for (;;) {
        ssize_t count = recv(tls->fd, buffer, length, 0);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count < 0) {
            return MBEDTLS_ERR_NET_RECV_FAILED;
        }
        return (int)count;
    }
}

static void fill_error(char *err, size_t err_size, int code, const char *fallback)
{
    if (err == NULL || err_size == 0) {
        return;
    }
    if (code == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED) {
        snprintf(err, err_size, "certificate verification failed");
        return;
    }
    if (code == MBEDTLS_ERR_SSL_TIMEOUT ||
        code == MBEDTLS_ERR_NET_RECV_FAILED ||
        code == MBEDTLS_ERR_NET_SEND_FAILED) {
        snprintf(err, err_size, "%s", fallback);
        return;
    }
    mbedtls_strerror(code, err, err_size);
}

rnsf_tls *rnsf_tls_client(int fd, const char *host, int insecure,
                          char *err, size_t err_size,
                          char *note, size_t note_size)
{
    rnsf_tls *tls;
    int want_verify = !insecure;
    int loaded;
    int ret;

    if (note != NULL && note_size > 0) {
        note[0] = '\0';
    }
    if (err != NULL && err_size > 0) {
        err[0] = '\0';
    }

    tls = (rnsf_tls *)calloc(1, sizeof(*tls));
    if (tls == NULL) {
        if (err != NULL && err_size > 0) {
            snprintf(err, err_size, "out of memory");
        }
        return NULL;
    }
    tls->fd = fd;

    mbedtls_ssl_init(&tls->ssl);
    mbedtls_ssl_config_init(&tls->conf);
    mbedtls_x509_crt_init(&tls->ca);

    ret = mbedtls_ssl_config_defaults(&tls->conf, MBEDTLS_SSL_IS_CLIENT,
                                      MBEDTLS_SSL_TRANSPORT_STREAM,
                                      MBEDTLS_SSL_PRESET_DEFAULT);
    if (ret != 0) {
        fill_error(err, err_size, ret, "TLS configuration failed");
        goto fail;
    }

    mbedtls_ssl_conf_rng(&tls->conf, rnsf_rng, NULL);

    if (want_verify) {
        loaded = load_ca(&tls->ca, note, note_size);
        if (loaded < 0) {
            if (err != NULL && err_size > 0) {
                snprintf(err, err_size, "configured CA bundle could not be read");
            }
            goto fail;
        }
        if (loaded > 0) {
            mbedtls_ssl_conf_ca_chain(&tls->conf, &tls->ca, NULL);
            mbedtls_ssl_conf_authmode(&tls->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
            tls->verified = 1;
        } else {
            mbedtls_ssl_conf_authmode(&tls->conf, MBEDTLS_SSL_VERIFY_NONE);
            tls->verified = 0;
        }
    } else {
        mbedtls_ssl_conf_authmode(&tls->conf, MBEDTLS_SSL_VERIFY_NONE);
        tls->verified = 0;
        if (note != NULL && note_size > 0 && note[0] == '\0') {
            snprintf(note, note_size,
                     "certificate verification disabled (RNSF_TLS_INSECURE=1)");
        }
    }

    ret = mbedtls_ssl_setup(&tls->ssl, &tls->conf);
    if (ret != 0) {
        fill_error(err, err_size, ret, "TLS setup failed");
        goto fail;
    }

    mbedtls_ssl_set_bio(&tls->ssl, tls, bio_send, bio_recv, NULL);

    ret = mbedtls_ssl_set_hostname(&tls->ssl, host);
    if (ret != 0) {
        fill_error(err, err_size, ret, "TLS hostname setup failed");
        goto fail;
    }

    ret = mbedtls_ssl_handshake(&tls->ssl);
    if (ret != 0) {
        fill_error(err, err_size, ret, "TLS handshake failed");
        goto fail;
    }

    if (tls->verified && mbedtls_ssl_get_verify_result(&tls->ssl) != 0) {
        if (err != NULL && err_size > 0) {
            snprintf(err, err_size, "certificate verification failed");
        }
        goto fail;
    }

    return tls;

fail:
    rnsf_tls_free(tls);
    return NULL;
}

ssize_t rnsf_tls_read(rnsf_tls *tls, void *buffer, size_t length,
                      char *err, size_t err_size)
{
    int ret;

    if (err != NULL && err_size > 0) {
        err[0] = '\0';
    }
    ret = mbedtls_ssl_read(&tls->ssl, (unsigned char *)buffer, length);
    if (ret > 0) {
        return (ssize_t)ret;
    }
    if (ret == 0 || ret == MBEDTLS_ERR_SSL_CONN_EOF) {
        return 0;
    }
    if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE ||
        ret == MBEDTLS_ERR_SSL_TIMEOUT) {
        return -2;
    }
    if (ret == MBEDTLS_ERR_NET_RECV_FAILED) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ETIMEDOUT) {
            return -2;
        }
        if (errno != 0) {
            if (err != NULL && err_size > 0) {
                snprintf(err, err_size, "socket read failed");
            }
            return -1;
        }
    }
    fill_error(err, err_size, ret, "TLS read failed");
    return -1;
}

ssize_t rnsf_tls_write(rnsf_tls *tls, const void *buffer, size_t length,
                       char *err, size_t err_size)
{
    size_t sent = 0;

    if (err != NULL && err_size > 0) {
        err[0] = '\0';
    }
    while (sent < length) {
        int ret = mbedtls_ssl_write(&tls->ssl,
                                    (const unsigned char *)buffer + sent,
                                    length - sent);
        if (ret > 0) {
            sent += (size_t)ret;
            continue;
        }
        if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
            continue;
        }
        if (ret == MBEDTLS_ERR_SSL_TIMEOUT ||
            (ret == MBEDTLS_ERR_NET_SEND_FAILED &&
             (errno == EAGAIN || errno == EWOULDBLOCK || errno == ETIMEDOUT))) {
            return -2;
        }
        fill_error(err, err_size, ret, "TLS write failed");
        return -1;
    }
    return (ssize_t)sent;
}

int rnsf_tls_peer_verified(const rnsf_tls *tls)
{
    return tls != NULL && tls->verified;
}

void rnsf_tls_free(rnsf_tls *tls)
{
    if (tls == NULL) {
        return;
    }
    mbedtls_ssl_free(&tls->ssl);
    mbedtls_ssl_config_free(&tls->conf);
    mbedtls_x509_crt_free(&tls->ca);
    free(tls);
}

#else

/* Keep the translation unit non-empty when TLS is disabled. */
typedef int rnsf_tls_disabled;

#endif /* RNSF_TLS_ENABLED */
