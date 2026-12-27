/* The MQTT client's transport; see gw_mqtt_io.h. */
#define _GNU_SOURCE
#include "gw_mqtt_io.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "gw_conns.h"
#include "gw_util.h"

struct gw_mqtt_io {
    int fd;
    SSL_CTX *ctx;
    SSL *ssl;
    bool wants_write;
    char why[160];
};

static long long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* ---------------------------------------------------------------- a socket BIO without SIGPIPE */

static int bio_write(BIO *b, const char *buf, int n) {
    BIO_clear_retry_flags(b);
    ssize_t r = send((int)BIO_get_fd(b, NULL), buf, (size_t)n, MSG_NOSIGNAL);
    if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) BIO_set_retry_write(b);
    return (int)r;
}

static int bio_read(BIO *b, char *buf, int n) {
    BIO_clear_retry_flags(b);
    ssize_t r = recv((int)BIO_get_fd(b, NULL), buf, (size_t)n, 0);
    if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) BIO_set_retry_read(b);
    return (int)r;
}

static BIO_METHOD *g_method;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

/* The socket BIO with our read and write: fd handling (BIO_get_fd, close) stays OpenSSL's. */
static void make_method(void) {
    g_method = BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK | BIO_TYPE_DESCRIPTOR, "gw_mqtt_socket");
    const BIO_METHOD *sock = BIO_s_socket();
    if (!g_method) return;
    BIO_meth_set_write(g_method, bio_write);
    BIO_meth_set_read(g_method, bio_read);
    BIO_meth_set_ctrl(g_method, BIO_meth_get_ctrl(sock));
    BIO_meth_set_create(g_method, BIO_meth_get_create(sock));
    BIO_meth_set_destroy(g_method, BIO_meth_get_destroy(sock));
}

/* ---------------------------------------------------------------- TCP */

static int tcp_connect(const char *host, int port, long long deadline, char *why, size_t whyn) {
    char ports[8];
    snprintf(ports, sizeof ports, "%d", port);
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM}, *res = NULL;
    int rc = getaddrinfo(host, ports, &hints, &res);
    if (rc) {
        snprintf(why, whyn, "%s", gai_strerror(rc));
        return -1;
    }
    int fd = -1;
    snprintf(why, whyn, "no address");
    for (struct addrinfo *a = res; a && fd < 0; a = a->ai_next) {
        fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, a->ai_protocol);
        if (fd < 0) continue;
        int err = 0;
        if (connect(fd, a->ai_addr, a->ai_addrlen) < 0) {
            err = errno;
            if (err == EINPROGRESS) {
                struct pollfd p = {fd, POLLOUT, 0};
                long long left = deadline - now_ms();
                int pr = left > 0 ? poll(&p, 1, (int)left) : 0;
                socklen_t sl = sizeof err;
                if (pr <= 0) err = pr == 0 ? ETIMEDOUT : errno;
                else if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &sl) < 0) err = errno;
            }
        }
        if (err) {
            snprintf(why, whyn, "%s", strerror(err));
            close(fd);
            fd = -1;
        }
    }
    freeaddrinfo(res);
    if (fd >= 0) {
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
    }
    return fd;
}

/* ---------------------------------------------------------------- TLS */

static const char *ssl_error(void) {
    static __thread char buf[160];
    unsigned long e = ERR_get_error();
    ERR_clear_error();
    if (!e) return "TLS error";
    ERR_error_string_n(e, buf, sizeof buf);
    return buf;
}

static bool tls_setup(gw_mqtt_io *io, const char *host, const cJSON *tls, gw_err *err) {
    pthread_once(&g_once, make_method);
    io->ctx = SSL_CTX_new(TLS_client_method());
    if (!io->ctx || !g_method) return gw_fail(err, GW_E_PERMANENT, 0, "TLS setup failed: %s", ssl_error());
    SSL_CTX_set_min_proto_version(io->ctx, TLS1_2_VERSION);
    /* A write that would block is repeated with the bytes still to send, which may have moved and grown. */
    SSL_CTX_set_mode(io->ctx, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    bool insecure = gw_json_bool(tls, "insecure_skip_verify", false);
    const char *ca = gw_json_str(tls, "ca_file", NULL), *cert = gw_json_str(tls, "client_cert", NULL),
               *key = gw_json_str(tls, "client_key", NULL);
    SSL_CTX_set_verify(io->ctx, insecure ? SSL_VERIFY_NONE : SSL_VERIFY_PEER, NULL);
    if (ca ? SSL_CTX_load_verify_locations(io->ctx, ca, NULL) != 1
           : SSL_CTX_set_default_verify_paths(io->ctx) != 1 && SSL_CTX_load_verify_locations(io->ctx, NULL, "/etc/ssl/certs") != 1)
        return gw_fail(err, GW_E_PERMANENT, 0, "TLS setup failed: cannot load CA certificates%s%s: %s", ca ? " from " : "",
                       ca ? ca : "", ssl_error());
    if (cert && *cert) {
        if (SSL_CTX_use_certificate_chain_file(io->ctx, cert) != 1)
            return gw_fail(err, GW_E_PERMANENT, 0, "TLS setup failed: client certificate %s: %s", cert, ssl_error());
        if (!key || SSL_CTX_use_PrivateKey_file(io->ctx, key, SSL_FILETYPE_PEM) != 1 || SSL_CTX_check_private_key(io->ctx) != 1)
            return gw_fail(err, GW_E_PERMANENT, 0, "TLS setup failed: client key %s: %s", key ? key : "(none)", ssl_error());
    }
    io->ssl = SSL_new(io->ctx);
    BIO *bio = io->ssl ? BIO_new(g_method) : NULL;
    if (!bio) return gw_fail(err, GW_E_PERMANENT, 0, "TLS setup failed: %s", ssl_error());
    BIO_set_fd(bio, io->fd, BIO_NOCLOSE);
    SSL_set_bio(io->ssl, bio, bio);
    unsigned char ip[16];
    bool is_ip = inet_pton(AF_INET, host, ip) == 1 || inet_pton(AF_INET6, host, ip) == 1;
    if (!is_ip) SSL_set_tlsext_host_name(io->ssl, host);
    if (!insecure) {
        X509_VERIFY_PARAM *vp = SSL_get0_param(io->ssl);
        if (is_ip ? X509_VERIFY_PARAM_set1_ip_asc(vp, host) != 1 : X509_VERIFY_PARAM_set1_host(vp, host, 0) != 1)
            return gw_fail(err, GW_E_PERMANENT, 0, "TLS setup failed: host name %s", host);
    }
    return true;
}

static bool tls_handshake(gw_mqtt_io *io, const char *host, int port, long long deadline, gw_err *err) {
    for (;;) {
        int r = SSL_connect(io->ssl);
        if (r == 1) return true;
        int e = SSL_get_error(io->ssl, r);
        if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) {
            long v = SSL_get_verify_result(io->ssl);
            if (v != X509_V_OK)
                return gw_fail(err, GW_E_PERMANENT, 0, "cannot connect to %s:%d: certificate verify failed: %s", host, port,
                               X509_verify_cert_error_string(v));
            return gw_fail(err, GW_E_IO, 0, "cannot connect to %s:%d: TLS handshake failed: %s", host, port,
                           e == SSL_ERROR_SYSCALL && !ERR_peek_error() ? "connection closed" : ssl_error());
        }
        struct pollfd p = {io->fd, e == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT, 0};
        long long left = deadline - now_ms();
        if (left <= 0 || poll(&p, 1, (int)left) == 0)
            return gw_fail(err, GW_E_IO, 0, "cannot connect to %s:%d: TLS handshake timed out", host, port);
    }
}

/* ---------------------------------------------------------------- API */

gw_mqtt_io *gw_mqtt_io_open(const char *host, int port, bool secure, const cJSON *tls, int timeout_ms, gw_err *err) {
    long long deadline = now_ms() + (timeout_ms > 0 ? timeout_ms : 10000);
    gw_mqtt_io *io = calloc(1, sizeof *io);
    if (!io) abort();
    char why[160];
    io->fd = tcp_connect(host, port, deadline, why, sizeof why);
    if (io->fd < 0) {
        gw_fail(err, GW_E_IO, 0, "cannot connect to %s:%d: %s", host, port, why);
        free(io);
        return NULL;
    }
    if (secure && (!tls_setup(io, host, tls, err) || !tls_handshake(io, host, port, deadline, err))) {
        gw_mqtt_io_close(io);
        return NULL;
    }
    return io;
}

void gw_mqtt_io_close(gw_mqtt_io *io) {
    if (!io) return;
    if (io->ssl) {
        SSL_shutdown(io->ssl); /* one close_notify, without waiting for the answer */
        SSL_free(io->ssl);
    }
    if (io->ctx) SSL_CTX_free(io->ctx);
    if (io->fd >= 0) close(io->fd);
    ERR_clear_error();
    free(io);
}

int gw_mqtt_io_fd(const gw_mqtt_io *io) { return io->fd; }

static ssize_t tls_result(gw_mqtt_io *io, int r, const char **why) {
    if (r > 0) return r;
    int e = SSL_get_error(io->ssl, r);
    if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
        io->wants_write = e == SSL_ERROR_WANT_WRITE;
        return 0;
    }
    snprintf(io->why, sizeof io->why, "%s",
             e == SSL_ERROR_ZERO_RETURN ? "connection closed by the broker"
             : e == SSL_ERROR_SYSCALL   ? (errno ? strerror(errno) : "connection closed by the broker")
                                        : ssl_error());
    *why = io->why;
    return -1;
}

ssize_t gw_mqtt_io_read(gw_mqtt_io *io, void *buf, size_t n, const char **why) {
    if (io->ssl) {
        io->wants_write = false;
        ERR_clear_error();
        return tls_result(io, SSL_read(io->ssl, buf, n > INT32_MAX ? INT32_MAX : (int)n), why);
    }
    ssize_t r = recv(io->fd, buf, n, 0);
    if (r > 0) return r;
    if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    snprintf(io->why, sizeof io->why, "%s", r == 0 ? "connection closed by the broker" : strerror(errno));
    *why = io->why;
    return -1;
}

ssize_t gw_mqtt_io_write(gw_mqtt_io *io, const void *buf, size_t n, const char **why) {
    if (io->ssl) {
        io->wants_write = false;
        ERR_clear_error();
        return tls_result(io, SSL_write(io->ssl, buf, n > INT32_MAX ? INT32_MAX : (int)n), why);
    }
    ssize_t r = send(io->fd, buf, n, MSG_NOSIGNAL);
    if (r >= 0) return r;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0;
    snprintf(io->why, sizeof io->why, "%s", strerror(errno));
    *why = io->why;
    return -1;
}

bool gw_mqtt_io_pending(const gw_mqtt_io *io) { return io->ssl && SSL_pending(io->ssl) > 0; }

bool gw_mqtt_io_wants_write(const gw_mqtt_io *io) { return io->wants_write; }
