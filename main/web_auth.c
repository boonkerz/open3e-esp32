#include "web_auth.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "lwip/sockets.h"
#include "mbedtls/base64.h"
#include "mbedtls/md.h"
#include "psa/crypto.h"

#include "net_prov.h"

static const char *TAG = "webauth";

static auth_cfg_t cfg;

/* Five wrong passwords from one address are enough; after that the address
 * waits a minute. The table is small on purpose: a home network has a handful
 * of clients, and an attacker who rotates source addresses gains nothing from
 * a larger table that this device could not afford anyway. */
#define AUTH_FAIL_SLOTS   4
#define AUTH_MAX_FAILS    5
#define AUTH_FAIL_WINDOW  300000    /* forget old failures after five minutes */
#define AUTH_LOCK_MS       60000

typedef struct {
    bool     used;
    uint32_t ip;          /* raw network order, comparable only */
    uint8_t  fails;
    int64_t  last_ms;     /* 64 bit: a 32-bit millisecond count wraps after 49 days */
    int64_t  lock_until_ms;
} fail_slot_t;

static fail_slot_t fail_slots[AUTH_FAIL_SLOTS];

/* ------------------------------------------------------------------ */
/* Password verifier                                                   */

static bool hash_password(const uint8_t salt[CFG_AUTH_SALT_LEN],
                          const char *pass, size_t pass_len,
                          uint8_t out[CFG_AUTH_HASH_LEN])
{
    /* Keep the input in one buffer: mbedtls_md() hashes a contiguous block,
     * and the password length is checked by web_auth_set_password() before it
     * reaches this function. */
    unsigned char input[CFG_AUTH_SALT_LEN + 64];
    if (pass_len > sizeof(input) - CFG_AUTH_SALT_LEN) {
        return false;
    }
    memcpy(input, salt, CFG_AUTH_SALT_LEN);
    memcpy(input + CFG_AUTH_SALT_LEN, pass, pass_len);

    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    bool ok = info && mbedtls_md(info, input, CFG_AUTH_SALT_LEN + pass_len, out) == 0;

    /* The password sits in RAM for the duration of the hash; clear it rather
     * than leaving it behind in a stack frame that is about to be reused. */
    volatile unsigned char *p = input;
    for (size_t i = 0; i < sizeof(input); i++) {
        p[i] = 0;
    }
    return ok;
}

/* Constant-time comparison, so a wrong username cannot be told apart from a
 * wrong password by how long the answer takes. Length differences still
 * show, but only for the length itself, not for the contents. */
static bool equal_ct(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen)
{
    size_t n = alen > blen ? alen : blen;
    unsigned diff = (unsigned)(alen ^ blen);
    for (size_t i = 0; i < n; i++) {
        unsigned ca = i < alen ? a[i] : 0;
        unsigned cb = i < blen ? b[i] : 0;
        diff |= ca ^ cb;
    }
    return diff == 0;
}

bool web_auth_set_password(auth_cfg_t *c, const char *password,
                           char *err, size_t err_sz)
{
    size_t len = password ? strlen(password) : 0;
    if (len < 8) {
        snprintf(err, err_sz, "das Passwort braucht mindestens 8 Zeichen");
        return false;
    }
    if (len > 64) {
        snprintf(err, err_sz, "das Passwort darf höchstens 64 Zeichen haben");
        return false;
    }

    esp_fill_random(c->salt, sizeof(c->salt));
    if (!hash_password(c->salt, password, len, c->hash)) {
        snprintf(err, err_sz, "das Passwort konnte nicht gesichert werden");
        return false;
    }
    c->have_hash = true;
    return true;
}

/* ------------------------------------------------------------------ */
/* Hex form for the settings backup                                    */

static void bytes_to_hex(const uint8_t *in, size_t len, char *out, size_t out_sz)
{
    static const char digits[] = "0123456789abcdef";
    if (out_sz < len * 2 + 1) {
        if (out_sz) {
            out[0] = '\0';
        }
        return;
    }
    for (size_t i = 0; i < len; i++) {
        out[i * 2] = digits[in[i] >> 4];
        out[i * 2 + 1] = digits[in[i] & 0x0F];
    }
    out[len * 2] = '\0';
}

static bool hex_to_bytes(const char *hex, uint8_t *out, size_t len)
{
    if (!hex || strlen(hex) != len * 2) {
        return false;
    }
    for (size_t i = 0; i < len * 2; i++) {
        char c = hex[i];
        unsigned v;
        if (c >= '0' && c <= '9') {
            v = (unsigned)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            v = (unsigned)(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            v = (unsigned)(c - 'A' + 10);
        } else {
            return false;
        }
        if (i % 2 == 0) {
            out[i / 2] = (uint8_t)(v << 4);
        } else {
            out[i / 2] |= (uint8_t)v;
        }
    }
    return true;
}

void web_auth_export_hash(const auth_cfg_t *c, char *hash_hex, size_t hash_sz,
                          char *salt_hex, size_t salt_sz)
{
    if (c->have_hash) {
        bytes_to_hex(c->hash, sizeof(c->hash), hash_hex, hash_sz);
        bytes_to_hex(c->salt, sizeof(c->salt), salt_hex, salt_sz);
    } else {
        if (hash_sz) {
            hash_hex[0] = '\0';
        }
        if (salt_sz) {
            salt_hex[0] = '\0';
        }
    }
}

bool web_auth_import_hash(auth_cfg_t *c, const char *hash_hex, const char *salt_hex)
{
    if (!hash_hex || !salt_hex || !hash_hex[0] || !salt_hex[0]) {
        return false;
    }
    uint8_t hash[CFG_AUTH_HASH_LEN];
    uint8_t salt[CFG_AUTH_SALT_LEN];
    if (!hex_to_bytes(hash_hex, hash, sizeof(hash)) ||
        !hex_to_bytes(salt_hex, salt, sizeof(salt))) {
        return false;
    }
    memcpy(c->hash, hash, sizeof(hash));
    memcpy(c->salt, salt, sizeof(salt));
    c->have_hash = true;
    return true;
}

/* ------------------------------------------------------------------ */
/* Request handling                                                    */

static uint32_t peer_ip(httpd_req_t *r)
{
    int fd = httpd_req_to_sockfd(r);
    if (fd < 0) {
        return 0;
    }
    struct sockaddr_in sa;
    socklen_t len = sizeof(sa);
    if (getpeername(fd, (struct sockaddr *)&sa, &len) != 0 ||
        sa.sin_family != AF_INET) {
        return 0;
    }
    return sa.sin_addr.s_addr;
}

/* The setup AP is always 192.168.4.1/24. Checking the client address rather
 * than only "setup mode" matters after a fallback: the AP stays up while the
 * station reconnects, and a client on the LAN must not inherit the bypass just
 * because the AP is running alongside it. `s_addr` is in network order, so the
 * first three bytes are the address octets on every architecture. */
static bool peer_is_setup_ap(uint32_t ip_raw)
{
    const uint8_t *octets = (const uint8_t *)&ip_raw;
    return octets[0] == 192 && octets[1] == 168 && octets[2] == 4;
}

static fail_slot_t *slot_for(uint32_t ip, bool create)
{
    /* A free slot first, otherwise the one that has been quiet the longest. */
    fail_slot_t *oldest = &fail_slots[0];
    for (size_t i = 0; i < AUTH_FAIL_SLOTS; i++) {
        fail_slot_t *s = &fail_slots[i];
        if (s->used && s->ip == ip) {
            return s;
        }
        if (oldest->used && (!s->used || s->last_ms < oldest->last_ms)) {
            oldest = s;
        }
    }
    if (!create) {
        return NULL;
    }
    memset(oldest, 0, sizeof(*oldest));
    oldest->used = true;
    oldest->ip = ip;
    return oldest;
}

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static bool is_api(const httpd_req_t *r)
{
    return strncmp(r->uri, "/api/", 5) == 0 || strcmp(r->uri, "/api") == 0;
}

static bool deny(httpd_req_t *r, const char *status, const char *message,
                 const char *retry_after)
{
    httpd_resp_set_status(r, status);
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    if (retry_after) {
        httpd_resp_set_hdr(r, "Retry-After", retry_after);
    } else {
        /* Without this header a browser does not know it should ask for a
         * password; it would just show the empty 401 page. */
        httpd_resp_set_hdr(r, "WWW-Authenticate",
                           "Basic realm=\"open3e\", charset=\"UTF-8\"");
    }
    if (is_api(r)) {
        char body[96];
        snprintf(body, sizeof(body), "{\"error\":\"%s\"}", message);
        httpd_resp_set_type(r, "application/json");
        httpd_resp_sendstr(r, body);
    } else {
        httpd_resp_set_type(r, "text/plain; charset=utf-8");
        httpd_resp_sendstr(r, message);
    }
    return false;
}

/* An image that Home Assistant embeds in a dashboard cannot answer a login
 * prompt. These files contain no credentials and no control, so they stay
 * readable even in "only the interface is protected" mode. In full-protection
 * mode they are protected like everything else. */
static bool is_public_asset(const httpd_req_t *r)
{
    return strcmp(r->uri, "/plant.svg") == 0 ||
           strcmp(r->uri, "/plant_live.svg") == 0 ||
           strcmp(r->uri, "/favicon.svg") == 0;
}

void web_auth_init(void)
{
    if (psa_crypto_init() != PSA_SUCCESS) {
        ESP_LOGE(TAG, "PSA crypto could not be initialised; password hashing may fail");
    }
    auth_cfg_get(&cfg);
    if (cfg.enabled && !cfg.have_hash) {
        /* Fail-open is the lesser evil here: a gateway in a boiler room has
         * no reset button, and locking the owner out of a device whose NVS
         * lost the hash would mean a cable and a reflash. The boot log says
         * loudly that the stored login is incomplete. */
        ESP_LOGE(TAG, "login is enabled but no password verifier is stored; "
                      "starting without login until it is set again");
        cfg.enabled = false;
    }
    ESP_LOGI(TAG, "web login %s", cfg.enabled ? "enabled" : "disabled");
    if (cfg.enabled && !cfg.api_protected) {
        ESP_LOGW(TAG, "the interface and the admin endpoints are protected; the "
                      "rest of /api/* stays open for integrations without credentials");
    }
}

bool web_auth_enabled(void)
{
    return cfg.enabled;
}

void web_auth_get_config(auth_cfg_t *out)
{
    *out = cfg;
}

/* The only item of `obj`, if it has exactly one, under exactly this name.
 * cJSON_GetObjectItem() ignores case; the handler does too, so a second
 * spelling of the same key must not slip past this check either. */
static const cJSON *only_item(const cJSON *obj, const char *name)
{
    if (!cJSON_IsObject(obj) || !obj->child || obj->child->next ||
        !obj->child->string || strcmp(obj->child->string, name) != 0) {
        return NULL;
    }
    return obj->child;
}

bool web_auth_is_integration_settings(const cJSON *body)
{
    return cJSON_IsString(only_item(only_item(body, "system"), "rawCanIds"));
}

bool web_auth_allow(httpd_req_t *r, bool admin)
{
    if (!cfg.enabled) {
        return true;
    }
    uint32_t ip = peer_ip(r);
    /* The setup access point is already protected by its WPA2 password, and a
     * captive portal has no way to ask for HTTP Basic credentials. Locking it
     * would make the device unreachable after a forgotten WLAN password. */
    if (net_prov_is_setup_mode() && peer_is_setup_ap(ip)) {
        return true;
    }
    if (!admin && !cfg.api_protected && (is_api(r) || is_public_asset(r))) {
        return true;
    }

    /* No credentials is not a wrong password: every browser sends its first
     * request without them, and a dashboard may keep polling that way. Such a
     * request only gets the challenge; it neither counts as a failure nor
     * learns that the address is locked. */
    if (httpd_req_get_hdr_value_len(r, "Authorization") == 0) {
        return deny(r, "401 Unauthorized", "authentication required", NULL);
    }

    int64_t now = now_ms();
    fail_slot_t *slot = slot_for(ip, false);
    if (slot && slot->lock_until_ms > now) {
        char retry[16];
        snprintf(retry, sizeof(retry), "%u",
                 (unsigned)((slot->lock_until_ms - now + 999) / 1000));
        return deny(r, "429 Too Many Requests", "too many failed logins", retry);
    }

    char header[192];
    const char *b64 = NULL;
    if (httpd_req_get_hdr_value_str(r, "Authorization", header, sizeof(header)) == ESP_OK &&
        strncasecmp(header, "Basic ", 6) == 0) {
        b64 = header + 6;
        while (*b64 == ' ') {
            b64++;
        }
    }

    unsigned char decoded[160];
    size_t decoded_len = 0;
    bool parsed = b64 && *b64 &&
                  mbedtls_base64_decode(decoded, sizeof(decoded) - 1, &decoded_len,
                                        (const unsigned char *)b64, strlen(b64)) == 0;
    if (parsed) {
        decoded[decoded_len] = '\0';
    }

    const unsigned char *colon = parsed ? memchr(decoded, ':', decoded_len) : NULL;
    bool verified = false;
    if (colon) {
        size_t user_len = (size_t)(colon - decoded);
        const char *pass = (const char *)colon + 1;
        size_t pass_len = decoded_len - user_len - 1;

        /* Always hash, even if the username is already wrong: the timing of
         * the answer then does not reveal which half was incorrect. */
        uint8_t candidate[CFG_AUTH_HASH_LEN] = { 0 };
        bool hashed = hash_password(cfg.salt, pass, pass_len, candidate);
        bool user_ok = equal_ct((const uint8_t *)cfg.user, strlen(cfg.user),
                                decoded, user_len);
        bool pass_ok = hashed &&
                       equal_ct(cfg.hash, sizeof(cfg.hash),
                                candidate, sizeof(candidate));
        verified = hashed && user_ok && pass_ok;
        volatile unsigned char *p = candidate;
        for (size_t i = 0; i < sizeof(candidate); i++) {
            p[i] = 0;
        }
    }

    /* Clear both the decoded credentials and the header copy. The header
     * buffer is on the stack and is about to go away either way; this is only
     * so a later stack dump does not contain the password. */
    volatile unsigned char *p = decoded;
    for (size_t i = 0; i < sizeof(decoded); i++) {
        p[i] = 0;
    }
    memset(header, 0, sizeof(header));

    if (verified) {
        if (slot) {
            memset(slot, 0, sizeof(*slot));
        }
        return true;
    }

    slot = slot_for(ip, true);
    if (now - slot->last_ms > AUTH_FAIL_WINDOW) {
        slot->fails = 0;
    }
    slot->last_ms = now;
    if (slot->fails < UINT8_MAX) {
        slot->fails++;
    }
    if (slot->fails >= AUTH_MAX_FAILS) {
        slot->lock_until_ms = now + AUTH_LOCK_MS;
        ESP_LOGW(TAG, "too many failed logins from one client, locked for 60 s");
    }
    return deny(r, "401 Unauthorized", "authentication required", NULL);
}
