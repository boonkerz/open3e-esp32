#include "web_tls.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/md.h"
#include "mbedtls/pk.h"
#include "mbedtls/x509.h"
#include "mbedtls/x509_crt.h"
#include "psa/crypto.h"

#include "app_config.h"

static const char *TAG = "webtls";

/* The TLS server keeps pointers to these buffers for its whole lifetime, so
 * they live at file scope rather than on the stack of the start function. */
static web_cert_t certs;
static bool loaded;

static bool generate(void)
{
    psa_status_t status = psa_crypto_init();
    if (status != PSA_SUCCESS) {
        ESP_LOGE(TAG, "psa_crypto_init: %d", (int)status);
        return false;
    }

    /* ECC P-256 keeps the handshake fast and the private key small. The key
     * is only used for the signature of its own certificate and for the TLS
     * handshake, so SIGN_HASH and EXPORT are the only permissions it needs. */
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attr, 256);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_HASH | PSA_KEY_USAGE_EXPORT);
    psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(PSA_ALG_SHA_256));

    psa_key_id_t key_id = 0;
    status = psa_generate_key(&attr, &key_id);
    psa_reset_key_attributes(&attr);
    if (status != PSA_SUCCESS) {
        ESP_LOGE(TAG, "psa_generate_key: %d", (int)status);
        return false;
    }

    /* Copy the key material into a normal PK context instead of wrapping the
     * PSA key. mbedtls_pk_write_key_pem() on an opaque key is fragile (the
     * exported PEM is not reliably parseable again); a copied key is an
     * ordinary EC key and survives the round trip through NVS. */
    mbedtls_pk_context key;
    mbedtls_pk_init(&key);
    int rc = mbedtls_pk_copy_from_psa(key_id, &key);
    if (rc != 0) {
        ESP_LOGE(TAG, "mbedtls_pk_copy_from_psa: -0x%04x", (unsigned)-rc);
        mbedtls_pk_free(&key);
        psa_destroy_key(key_id);
        return false;
    }

    char not_before[16], not_after[16];
    time_t now = 0;
    time(&now);
    struct tm tm;
    if (now < 1680000000 || !gmtime_r(&now, &tm)) {
        /* SNTP has not answered yet, or the clock is nonsense. A fixed range
         * is better than a certificate that claims to be valid from 1970. */
        snprintf(not_before, sizeof(not_before), "20250101000000");
        snprintf(not_after, sizeof(not_after), "20350101000000");
    } else {
        strftime(not_before, sizeof(not_before), "%Y%m%d%H%M%S", &tm);
        time_t end = now + (time_t)10 * 365 * 24 * 60 * 60;
        if (!gmtime_r(&end, &tm)) {
            snprintf(not_after, sizeof(not_after), "20350101000000");
        } else {
            strftime(not_after, sizeof(not_after), "%Y%m%d%H%M%S", &tm);
        }
    }

    wifi_cfg_t wifi;
    wifi_cfg_get(&wifi);
    char dns_open3e[32] = "open3e.local";
    char dns_host[CFG_STR_MAX + 8];
    snprintf(dns_host, sizeof(dns_host), "%s.local",
             wifi.hostname[0] ? wifi.hostname : "open3e");

    /* The certificate name follows the mDNS name the interface advertises.
     * SANs are what current browsers actually look at; the CN stays fixed so
     * a hostname with a comma cannot break the DN. */
    char subject[64];
    snprintf(subject, sizeof(subject), "CN=open3e.local,O=open3e");

    unsigned char serial[8];
    esp_fill_random(serial, sizeof(serial));
    serial[0] &= 0x7F;
    if (serial[0] == 0) {
        serial[0] = 1;
    }

    mbedtls_x509write_cert crt;
    mbedtls_x509write_crt_init(&crt);
    mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
    bool ok = mbedtls_x509write_crt_set_serial_raw(&crt, serial, sizeof(serial)) == 0 &&
              mbedtls_x509write_crt_set_issuer_name(&crt, subject) == 0 &&
              mbedtls_x509write_crt_set_subject_name(&crt, subject) == 0 &&
              mbedtls_x509write_crt_set_validity(&crt, not_before, not_after) == 0 &&
              mbedtls_x509write_crt_set_basic_constraints(&crt, 0, 0) == 0 &&
              mbedtls_x509write_crt_set_key_usage(&crt,
                       MBEDTLS_X509_KU_DIGITAL_SIGNATURE) == 0 &&
              mbedtls_x509write_crt_set_ns_cert_type(&crt,
                       MBEDTLS_X509_NS_CERT_TYPE_SSL_SERVER) == 0;

    mbedtls_x509_san_list san_open3e = { 0 };
    mbedtls_x509_san_list san_host = { 0 };
    if (ok) {
        san_open3e.node.type = MBEDTLS_X509_SAN_DNS_NAME;
        san_open3e.node.san.unstructured_name.p = (unsigned char *)dns_open3e;
        san_open3e.node.san.unstructured_name.len = strlen(dns_open3e);

        if (strcmp(dns_host, dns_open3e) != 0) {
            san_host.node.type = MBEDTLS_X509_SAN_DNS_NAME;
            san_host.node.san.unstructured_name.p = (unsigned char *)dns_host;
            san_host.node.san.unstructured_name.len = strlen(dns_host);
            san_open3e.next = &san_host;
        }
        int san_rc = mbedtls_x509write_crt_set_subject_alternative_name(&crt,
                         &san_open3e);
        if (san_rc != 0) {
            /* Without a SAN the certificate still encrypts; current browsers
             * only show a warning instead of a matching name. Better than no
             * HTTPS at all. */
            ESP_LOGW(TAG, "could not add the DNS names to the certificate: -0x%04x",
                     (unsigned)-san_rc);
        }
    }

    if (ok) {
        mbedtls_x509write_crt_set_subject_key(&crt, &key);
        mbedtls_x509write_crt_set_issuer_key(&crt, &key);
        if (mbedtls_x509write_crt_pem(&crt, (unsigned char *)certs.cert,
                                      sizeof(certs.cert)) != 0) {
            ok = false;
        }
    }
    if (ok) {
        if (mbedtls_pk_write_key_pem(&key, (unsigned char *)certs.key,
                                     sizeof(certs.key)) != 0) {
            ok = false;
        }
    }

    mbedtls_x509write_crt_free(&crt);
    mbedtls_pk_free(&key);
    psa_destroy_key(key_id);

    if (!ok) {
        ESP_LOGE(TAG, "could not create the self-signed certificate");
        return false;
    }
    if (!web_cert_set(&certs)) {
        ESP_LOGE(TAG, "could not store the self-signed certificate");
        return false;
    }
    ESP_LOGI(TAG, "created a self-signed certificate for %s", dns_host);
    return true;
}

/* The PEM buffers are not only strings in RAM; make sure they are also valid
 * credentials before the server starts. A pair that does not parse is worse
 * than no HTTPS: the listener accepts TCP and then drops every handshake, so
 * the web interface looks dead instead of falling back to HTTP. */
static bool creds_usable(void)
{
    mbedtls_x509_crt crt;
    mbedtls_pk_context key;
    mbedtls_x509_crt_init(&crt);
    mbedtls_pk_init(&key);

    int rc = mbedtls_x509_crt_parse(&crt, (const unsigned char *)certs.cert,
                                    strlen(certs.cert) + 1);
    if (rc != 0) {
        ESP_LOGE(TAG, "certificate does not parse: -0x%04x", (unsigned)-rc);
    } else {
        rc = mbedtls_pk_parse_key(&key, (const unsigned char *)certs.key,
                                  strlen(certs.key) + 1, NULL, 0);
        if (rc != 0) {
            ESP_LOGE(TAG, "private key does not parse: -0x%04x", (unsigned)-rc);
        } else {
            rc = mbedtls_pk_check_pair(&crt.pk, &key);
            if (rc != 0) {
                ESP_LOGE(TAG, "certificate and key do not match: -0x%04x",
                         (unsigned)-rc);
            }
        }
    }

    mbedtls_pk_free(&key);
    mbedtls_x509_crt_free(&crt);
    return rc == 0;
}

static bool load_or_generate(void)
{
    if (!loaded) {
        loaded = web_cert_get(&certs);
        if (loaded && !creds_usable()) {
            ESP_LOGW(TAG, "stored TLS credentials are unusable - regenerating");
            web_cert_clear();
            loaded = false;
        }
    }
    if (!loaded) {
        loaded = generate();
    }
    return loaded && creds_usable();
}

/* mbedTLS's X.509 writer and the key check need about 10 KiB of stack, once
 * per server start. A task that ends afterwards gives that back, instead of
 * the main task and the transport watcher holding it for good. */
#define CERT_TASK_STACK 10240

typedef struct {
    SemaphoreHandle_t done;
    bool ok;
} cert_job_t;

static void cert_task(void *arg)
{
    cert_job_t *job = arg;
    job->ok = load_or_generate();
    xSemaphoreGive(job->done);
    vTaskDelete(NULL);
}

bool web_tls_ensure(web_tls_creds_t *out)
{
    cert_job_t job = { .done = xSemaphoreCreateBinary() };
    if (!job.done) {
        return false;
    }
    if (xTaskCreate(cert_task, "web-cert", CERT_TASK_STACK, &job,
                    uxTaskPriorityGet(NULL), NULL) != pdPASS) {
        ESP_LOGE(TAG, "no memory for the certificate task");
        vSemaphoreDelete(job.done);
        return false;
    }
    /* `job` is on this stack, so wait for as long as it takes. */
    xSemaphoreTake(job.done, portMAX_DELAY);
    vSemaphoreDelete(job.done);
    if (!job.ok) {
        return false;
    }
    /* esp_https_server copies exactly this many bytes and hands them to
     * mbedtls_x509_crt_parse()/mbedtls_pk_parse_key(). Both require the
     * terminating NUL to be part of the length; without it every session
     * fails before the first TLS record and looks like a TCP reset. */
    out->cert = certs.cert;
    out->cert_len = strlen(certs.cert) + 1;
    out->key = certs.key;
    out->key_len = strlen(certs.key) + 1;
    return true;
}

void web_tls_forget(void)
{
    /* Only the stored copy goes. The TLS server that may be running right now
     * keeps pointers into `certs` for the lifetime of its connections; zeroing
     * that buffer before the restart would break every handshake in between.
     * A reboot starts from an empty static buffer and generates a new pair. */
    web_cert_clear();
}
