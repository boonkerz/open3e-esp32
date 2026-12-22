/* Login for the web interface.
 *
 * Optional and off by default. When enabled, the browser is challenged with
 * HTTP Basic auth, so there is no session to maintain and no login endpoint
 * to protect -- every request carries its credentials. The password itself is
 * only ever stored as salted SHA-256.
 */
#ifndef O3E_WEB_AUTH_H
#define O3E_WEB_AUTH_H

#include <stdbool.h>
#include <stddef.h>

#include "app_config.h"
#include "cJSON.h"
#include "esp_http_server.h"

/* Load the stored settings into RAM. Called once before the server starts. */
void web_auth_init(void);

/* Whether a login is currently required at all (after the missing-hash
 * fallback has been applied). */
bool web_auth_enabled(void);

/* Copy the effective configuration (including that fallback) for the settings
 * page and the backup. */
void web_auth_get_config(auth_cfg_t *out);

/* Check one request. Returns true when it may proceed. When it may not, the
 * 401/429 response has already been sent and the caller must not send
 * anything else.
 *
 * `admin` marks a request that could switch the login off, read the stored
 * secrets or replace the firmware. It needs the login whenever one is set,
 * even while the rest of the REST API is left open. */
bool web_auth_allow(httpd_req_t *r, bool admin);

/* Whether a PUT /api/settings body is the one call an integration makes
 * without credentials: exactly {"system": {"rawCanIds": "<string>"}}, which is
 * how ioBroker.e3oncan tells the gateway which CAN IDs to relay. Every other
 * settings change is an admin request. */
bool web_auth_is_integration_settings(const cJSON *body);

/* Hash a new password into `cfg` and generate a fresh salt. Empty passwords
 * and ones outside 8..64 characters are refused with a message in `err`. */
bool web_auth_set_password(auth_cfg_t *cfg, const char *password,
                           char *err, size_t err_sz);

/* Hex form of the stored password verifier, for the settings backup. The
 * hash is 32 bytes (65 characters including NUL), the salt 16 bytes (33). */
void web_auth_export_hash(const auth_cfg_t *cfg, char *hash_hex, size_t hash_sz,
                          char *salt_hex, size_t salt_sz);
/* Restore a verifier from the two hex strings. False on a malformed value. */
bool web_auth_import_hash(auth_cfg_t *cfg, const char *hash_hex, const char *salt_hex);

#endif /* O3E_WEB_AUTH_H */
