/* Self-signed HTTPS certificate for the web interface.
 *
 * A fixed certificate shipped in the firmware would put the same private key
 * on every gateway, so this one is generated on the device the first time
 * HTTPS is switched on and kept in NVS. It is still self-signed: the browser
 * will warn, but the password no longer crosses the LAN in clear text.
 */
#ifndef O3E_WEB_TLS_H
#define O3E_WEB_TLS_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    const char *cert;
    size_t      cert_len;
    const char *key;
    size_t      key_len;
} web_tls_creds_t;

/* Load the stored certificate, generating one if there is none. Returns false
 * when neither worked; the caller then has to fall back to plain HTTP so the
 * device stays reachable. */
bool web_tls_ensure(web_tls_creds_t *out);

/* Drop the stored certificate. The next web_tls_ensure() creates a new one. */
void web_tls_forget(void);

#endif /* O3E_WEB_TLS_H */
