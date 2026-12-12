/* Self-signed application certificates with mbedTLS (open62541 1.4 offers
 * UA_CreateCertificate only for its OpenSSL backend). Uses only the x509write
 * API common to mbedTLS 2.28 and 3.x; the subjectAltName and extendedKeyUsage
 * extensions are DER-encoded here. */
#define _GNU_SOURCE
#include "srv_log.h"
#include "srv_cert.h"

#include <cJSON.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/oid.h>
#include <mbedtls/pk.h>
#include <mbedtls/rsa.h>
#include <mbedtls/version.h>
#include <mbedtls/x509_crt.h>

/* ---------------------------------------------------------- tiny DER writer */

typedef struct {
    unsigned char buf[4096];
    size_t n;
    bool overflow;
} der;

static void der_bytes(der *d, const void *p, size_t len) {
    if (d->n + len > sizeof d->buf) {
        d->overflow = true;
        return;
    }
    memcpy(d->buf + d->n, p, len);
    d->n += len;
}

static void der_tlv(der *d, unsigned char tag, const void *p, size_t len) {
    unsigned char hdr[6];
    size_t h = 0;
    hdr[h++] = tag;
    if (len < 0x80) {
        hdr[h++] = (unsigned char)len;
    } else if (len < 0x100) {
        hdr[h++] = 0x81;
        hdr[h++] = (unsigned char)len;
    } else {
        hdr[h++] = 0x82;
        hdr[h++] = (unsigned char)(len >> 8);
        hdr[h++] = (unsigned char)len;
    }
    der_bytes(d, hdr, h);
    der_bytes(d, p, len);
}

/* SEQUENCE OF GeneralName */
static int encode_san(const char *const *san, size_t n, der *out, char *errbuf, size_t errlen) {
    der inner = {0};
    for (size_t i = 0; i < n; i++) {
        const char *e = san[i];
        if (!strncmp(e, "URI:", 4)) {
            der_tlv(&inner, 0x86, e + 4, strlen(e + 4));
        } else if (!strncmp(e, "DNS:", 4)) {
            der_tlv(&inner, 0x82, e + 4, strlen(e + 4));
        } else if (!strncmp(e, "IP:", 3)) {
            unsigned char a[16];
            if (inet_pton(AF_INET, e + 3, a) == 1) {
                der_tlv(&inner, 0x87, a, 4);
            } else if (inet_pton(AF_INET6, e + 3, a) == 1) {
                der_tlv(&inner, 0x87, a, 16);
            } else {
                snprintf(errbuf, errlen, "invalid IP address in subjectAltName entry '%s'", e);
                return -1;
            }
        } else {
            snprintf(errbuf, errlen, "subjectAltName entry '%s' must start with URI:, DNS: or IP:", e);
            return -1;
        }
    }
    der_tlv(out, 0x30, inner.buf, inner.n);
    if (inner.overflow || out->overflow) {
        snprintf(errbuf, errlen, "subjectAltName too long");
        return -1;
    }
    return 0;
}

static void encode_eku(der *out) {
    der inner = {0};
    der_tlv(&inner, 0x06, MBEDTLS_OID_SERVER_AUTH, MBEDTLS_OID_SIZE(MBEDTLS_OID_SERVER_AUTH));
    der_tlv(&inner, 0x06, MBEDTLS_OID_CLIENT_AUTH, MBEDTLS_OID_SIZE(MBEDTLS_OID_CLIENT_AUTH));
    der_tlv(out, 0x30, inner.buf, inner.n);
}

/* --------------------------------------------------------------- generate */

static void fmt_time(time_t t, char out[16]) {
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, 16, "%Y%m%d%H%M%S", &tm);
}

int srv_cert_generate(const char *subject, const char *const *san, size_t nsan, int key_bits, int days,
                      UA_ByteString *cert_der, UA_ByteString *key_der, char *errbuf, size_t errlen) {
    UA_ByteString_init(cert_der);
    UA_ByteString_init(key_der);
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_pk_context pk;
    mbedtls_x509write_cert crt;
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&drbg);
    mbedtls_pk_init(&pk);
    mbedtls_x509write_crt_init(&crt);
    unsigned char *buf = malloc(16384);
    int rc = -1, ret;
    const char *step = "";
#define STEP(name, call)                                                                                               \
    do {                                                                                                               \
        step = name;                                                                                                   \
        if ((ret = (call)) != 0) goto out;                                                                             \
    } while (0)

    ret = 0;
    if (!buf) goto out;
    STEP("seed", mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy, (const unsigned char *)"opcua-server", 12));
    STEP("pk setup", mbedtls_pk_setup(&pk, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)));
    STEP("key generation",
         mbedtls_rsa_gen_key(mbedtls_pk_rsa(pk), mbedtls_ctr_drbg_random, &drbg, (unsigned)key_bits, 65537));

    mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_subject_key(&crt, &pk);
    mbedtls_x509write_crt_set_issuer_key(&crt, &pk);
    STEP("subject", mbedtls_x509write_crt_set_subject_name(&crt, subject));
    STEP("issuer", mbedtls_x509write_crt_set_issuer_name(&crt, subject));

    unsigned char serial[16];
    STEP("serial", mbedtls_ctr_drbg_random(&drbg, serial, sizeof serial));
    serial[0] &= 0x7f; /* positive */
    serial[0] |= 0x01; /* no leading zero byte */
#if MBEDTLS_VERSION_NUMBER >= 0x03040000
    STEP("serial", mbedtls_x509write_crt_set_serial_raw(&crt, serial, sizeof serial));
#else
    {
        mbedtls_mpi s;
        mbedtls_mpi_init(&s);
        ret = mbedtls_mpi_read_binary(&s, serial, sizeof serial);
        if (!ret) ret = mbedtls_x509write_crt_set_serial(&crt, &s);
        mbedtls_mpi_free(&s);
        step = "serial";
        if (ret) goto out;
    }
#endif
    char from[16], to[16];
    time_t now = time(NULL);
    fmt_time(now - 3600, from); /* tolerate small clock skew between peers */
    fmt_time(now + (time_t)days * 86400, to);
    STEP("validity", mbedtls_x509write_crt_set_validity(&crt, from, to));
    STEP("basic constraints", mbedtls_x509write_crt_set_basic_constraints(&crt, 0, -1));
    STEP("key identifier", mbedtls_x509write_crt_set_subject_key_identifier(&crt));
    STEP("key identifier", mbedtls_x509write_crt_set_authority_key_identifier(&crt));
    STEP("key usage",
         mbedtls_x509write_crt_set_key_usage(&crt, MBEDTLS_X509_KU_DIGITAL_SIGNATURE | MBEDTLS_X509_KU_NON_REPUDIATION |
                                                       MBEDTLS_X509_KU_KEY_ENCIPHERMENT |
                                                       MBEDTLS_X509_KU_DATA_ENCIPHERMENT | MBEDTLS_X509_KU_KEY_CERT_SIGN));
    der eku = {0};
    encode_eku(&eku);
    STEP("extended key usage",
         mbedtls_x509write_crt_set_extension(&crt, MBEDTLS_OID_EXTENDED_KEY_USAGE,
                                             MBEDTLS_OID_SIZE(MBEDTLS_OID_EXTENDED_KEY_USAGE), 0, eku.buf, eku.n));
    if (nsan) {
        der s = {0};
        if (encode_san(san, nsan, &s, errbuf, errlen)) {
            mbedtls_x509write_crt_free(&crt);
            mbedtls_pk_free(&pk);
            mbedtls_ctr_drbg_free(&drbg);
            mbedtls_entropy_free(&entropy);
            free(buf);
            return -1;
        }
        STEP("subjectAltName", mbedtls_x509write_crt_set_extension(&crt, MBEDTLS_OID_SUBJECT_ALT_NAME,
                                                                   MBEDTLS_OID_SIZE(MBEDTLS_OID_SUBJECT_ALT_NAME), 0,
                                                                   s.buf, s.n));
    }

    /* both writers fill the end of the buffer and return the length */
    step = "write certificate";
    ret = mbedtls_x509write_crt_der(&crt, buf, 16384, mbedtls_ctr_drbg_random, &drbg);
    if (ret < 0) goto out;
    UA_ByteString_allocBuffer(cert_der, (size_t)ret);
    memcpy(cert_der->data, buf + 16384 - ret, (size_t)ret);
    step = "write key";
    ret = mbedtls_pk_write_key_der(&pk, buf, 16384);
    if (ret < 0) goto out;
    UA_ByteString_allocBuffer(key_der, (size_t)ret);
    memcpy(key_der->data, buf + 16384 - ret, (size_t)ret);
    ret = 0;
    rc = 0;
out:
    if (rc) {
        snprintf(errbuf, errlen, "certificate generation failed at %s (mbedtls -0x%04x)", step, (unsigned)-ret);
        UA_ByteString_clear(cert_der);
        UA_ByteString_clear(key_der);
    }
#undef STEP
    if (buf) {
        memset(buf, 0, 16384);
        free(buf);
    }
    mbedtls_x509write_crt_free(&crt);
    mbedtls_pk_free(&pk);
    mbedtls_ctr_drbg_free(&drbg);
    mbedtls_entropy_free(&entropy);
    return rc;
}

/* ------------------------------------------------------------- auto_cert */

static bool file_nonempty(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && st.st_size > 0;
}

static int write_file(const char *path, const UA_ByteString *b, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) return -1;
    ssize_t w = write(fd, b->data, b->length);
    int rc = (w == (ssize_t)b->length) ? 0 : -1;
    if (close(fd)) rc = -1;
    return rc;
}

static int mkdirs(const char *dir) {
    char *p = strdup(dir);
    for (char *s = p + 1; *s; s++) {
        if (*s != '/') continue;
        *s = 0;
        mkdir(p, 0700);
        *s = '/';
    }
    int rc = mkdir(p, 0700);
    free(p);
    return rc == 0 || errno == EEXIST ? 0 : -1;
}

int srv_cert_ensure(const cJSON *raw, const char *app_uri, const char *app_name, char **cert_path, char **key_path) {
    const cJSON *ac = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(raw, "security"), "auto_cert");
    const cJSON *en = cJSON_GetObjectItemCaseSensitive(ac, "enabled");
    if (cJSON_IsFalse(en)) {
        srv_printf("srv_cert: a secure policy is configured without security.cert_file/key_file, "
                        "and security.auto_cert.enabled is false\n");
        return -1;
    }
    const cJSON *d = cJSON_GetObjectItemCaseSensitive(ac, "dir");
    const char *dir = cJSON_IsString(d) ? d->valuestring : "/var/lib/opcua-server/pki/own";
    char cp[1024], kp[1024];
    snprintf(cp, sizeof cp, "%s/server.der", dir);
    snprintf(kp, sizeof kp, "%s/server.key.der", dir);
    if (file_nonempty(cp) && file_nonempty(kp)) {
        *cert_path = strdup(cp);
        *key_path = strdup(kp);
        return 0;
    }

    const cJSON *v = cJSON_GetObjectItemCaseSensitive(ac, "key_size");
    int bits = cJSON_IsNumber(v) ? v->valueint : 2048;
    v = cJSON_GetObjectItemCaseSensitive(ac, "days");
    int days = cJSON_IsNumber(v) ? v->valueint : 3650;
    char subject[512];
    v = cJSON_GetObjectItemCaseSensitive(ac, "subject");
    if (cJSON_IsString(v)) {
        snprintf(subject, sizeof subject, "%s", v->valuestring);
    } else {
        /* commas would split the distinguished name */
        char cn[256];
        snprintf(cn, sizeof cn, "%s", app_name ? app_name : "OPC UA Server");
        for (char *c = cn; *c; c++)
            if (*c == ',' || *c == '=') *c = ' ';
        snprintf(subject, sizeof subject, "CN=%s,O=opcua-server", cn);
    }
    const char **san = NULL;
    size_t nsan = 0;
    char **owned = NULL;
    size_t nowned = 0;
    v = cJSON_GetObjectItemCaseSensitive(ac, "san");
    if (cJSON_IsArray(v)) {
        san = calloc((size_t)cJSON_GetArraySize(v) + 1, sizeof *san);
        const cJSON *e;
        cJSON_ArrayForEach(e, v)
            if (cJSON_IsString(e)) san[nsan++] = e->valuestring;
    } else {
        char host[256] = "opcua-server";
        gethostname(host, sizeof host - 1);
        owned = calloc(4, sizeof *owned);
        if (asprintf(&owned[nowned], "URI:%s", app_uri ? app_uri : "urn:opcua-server:server") > 0) nowned++;
        owned[nowned++] = strdup("DNS:localhost");
        if (asprintf(&owned[nowned], "DNS:%s", host) > 0) nowned++;
        owned[nowned++] = strdup("IP:127.0.0.1");
        san = calloc(nowned, sizeof *san);
        for (size_t i = 0; i < nowned; i++) san[nsan++] = owned[i];
    }
    if (bits != 2048 && bits != 3072 && bits != 4096) {
        srv_printf("srv_cert: security.auto_cert.key_size must be 2048, 3072 or 4096\n");
        bits = -1;
    }

    UA_ByteString cert, key;
    char err[256] = "";
    int rc = -1;
    if (bits > 0 && mkdirs(dir) == 0 &&
        srv_cert_generate(subject, san, nsan, bits, days, &cert, &key, err, sizeof err) == 0) {
        if (write_file(kp, &key, 0600) == 0 && write_file(cp, &cert, 0644) == 0) {
            srv_printf("srv_cert: generated a self-signed certificate in %s (%s, RSA %d, %d days)\n", dir, subject,
                    bits, days);
            *cert_path = strdup(cp);
            *key_path = strdup(kp);
            rc = 0;
        } else {
            srv_printf("srv_cert: cannot write %s or %s: %s\n", cp, kp, strerror(errno));
        }
        UA_ByteString_clear(&cert);
        UA_ByteString_clear(&key);
    } else if (bits > 0) {
        srv_printf("srv_cert: %s\n", *err ? err : "cannot create the certificate directory");
    }
    for (size_t i = 0; i < nowned; i++) free(owned[i]);
    free(owned);
    free(san);
    return rc;
}
