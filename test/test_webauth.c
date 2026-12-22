/* The login of the web interface, on a workstation.
 *
 * Which requests get through without a password is a handful of conditions
 * that depend on each other (login on, API left open, admin endpoint, setup
 * AP, address locked), and a mistake in them is invisible in normal use: the
 * page still works, it just protects nothing, or it locks out the owner.
 */
#include <arpa/inet.h>
#include <stdio.h>
#include <string.h>

#include "app_config.h"
#include "esp_http_server.h"
#include "mbedtls/base64.h"
#include "net_prov.h"
#include "web_auth.h"

static int fail;
static int count;

static void check(const char *what, int ok)
{
    count++;
    if (!ok) {
        fail++;
        printf("  FAIL %s\n", what);
    }
}

/* ---- the device around it ---- */

static auth_cfg_t stored;
static int64_t g_ms;
static bool g_setup;
static const char *g_ip;
static char g_header[256];
static char g_status[64];

void auth_cfg_get(auth_cfg_t *out) { *out = stored; }
bool net_prov_is_setup_mode(void) { return g_setup; }
int64_t esp_timer_get_time(void) { return g_ms * 1000; }
void esp_fill_random(void *buf, size_t len) { memset(buf, 0x5A, len); }
int httpd_req_to_sockfd(httpd_req_t *r) { (void)r; return 3; }

int getpeername(int fd, __SOCKADDR_ARG addr, socklen_t *restrict len)
{
    (void)fd;
    struct sockaddr_in sa = { .sin_family = AF_INET };
    inet_pton(AF_INET, g_ip, &sa.sin_addr);
    memcpy(*(struct sockaddr **)&addr, &sa, sizeof(sa));
    *len = sizeof(sa);
    return 0;
}

size_t httpd_req_get_hdr_value_len(httpd_req_t *r, const char *field)
{
    (void)r;
    return strcmp(field, "Authorization") == 0 ? strlen(g_header) : 0;
}

esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *r, const char *field, char *val, size_t sz)
{
    if (!httpd_req_get_hdr_value_len(r, field) || strlen(g_header) >= sz) {
        return ESP_FAIL;
    }
    strcpy(val, g_header);
    return ESP_OK;
}

esp_err_t httpd_resp_set_status(httpd_req_t *r, const char *status)
{
    (void)r;
    snprintf(g_status, sizeof(g_status), "%s", status);
    return ESP_OK;
}
esp_err_t httpd_resp_set_hdr(httpd_req_t *r, const char *f, const char *v)
{ (void)r; (void)f; (void)v; return ESP_OK; }
esp_err_t httpd_resp_set_type(httpd_req_t *r, const char *t) { (void)r; (void)t; return ESP_OK; }
esp_err_t httpd_resp_sendstr(httpd_req_t *r, const char *s) { (void)r; (void)s; return ESP_OK; }

/* ---- one request: 200 when let through, otherwise the status sent ---- */

static int ask(const char *ip, const char *uri, bool admin, const char *userpass)
{
    g_ip = ip;
    g_header[0] = '\0';
    if (userpass) {
        size_t n;
        strcpy(g_header, "Basic ");
        mbedtls_base64_encode((unsigned char *)g_header + 6, sizeof(g_header) - 6, &n,
                              (const unsigned char *)userpass, strlen(userpass));
    }
    httpd_req_t r = { .uri = uri };
    if (web_auth_allow(&r, admin)) {
        return 200;
    }
    int code = 0;
    sscanf(g_status, "%d", &code);
    return code;
}

static void login(bool enabled, bool api_protected)
{
    char err[80];
    memset(&stored, 0, sizeof(stored));
    strcpy(stored.user, "admin");
    stored.enabled = enabled;
    stored.api_protected = api_protected;
    web_auth_set_password(&stored, "richtig-1", err, sizeof(err));
    web_auth_init();
}

#define GOOD "admin:richtig-1"
#define BAD  "admin:falsch-123"
#define DAY  (24LL * 3600 * 1000)

int main(void)
{
    g_ms = 1000;

    login(false, false);
    check("login off: everything open", ask("10.0.0.1", "/api/export", true, NULL) == 200);

    login(true, false);
    check("API open: data endpoint", ask("10.0.0.1", "/api/rawread?x=1", false, NULL) == 200);
    check("API open: picture", ask("10.0.0.1", "/plant.svg", false, NULL) == 200);
    check("API open: page needs login", ask("10.0.0.1", "/", false, NULL) == 401);
    check("API open: admin needs login", ask("10.0.0.1", "/api/reset", true, NULL) == 401);
    check("API open: admin, wrong", ask("10.0.0.1", "/api/reset", true, BAD) == 401);
    check("API open: admin, right", ask("10.0.0.1", "/api/reset", true, GOOD) == 200);

    login(true, true);
    check("API protected: data endpoint", ask("10.0.0.1", "/api/rawread", false, NULL) == 401);
    check("API protected: right", ask("10.0.0.1", "/api/rawread", false, GOOD) == 200);

    /* Requests without credentials never lock an address. */
    for (int i = 0; i < 50; i++) {
        ask("10.0.0.2", "/plant.svg", false, NULL);
    }
    check("no credentials: not counted", ask("10.0.0.2", "/", false, GOOD) == 200);

    /* Five wrong ones do, for a minute, for that address only. */
    for (int i = 0; i < 5; i++) {
        check("wrong password", ask("10.0.0.3", "/", false, BAD) == 401);
    }
    check("locked, even with the right one", ask("10.0.0.3", "/", false, GOOD) == 429);
    check("locked, no credentials: challenge", ask("10.0.0.3", "/", false, NULL) == 401);
    check("other address not locked", ask("10.0.0.4", "/", false, GOOD) == 200);
    g_ms += 59000;
    check("still locked after 59 s", ask("10.0.0.3", "/", false, GOOD) == 429);
    g_ms += 1000;
    check("free after 60 s", ask("10.0.0.3", "/", false, GOOD) == 200);

    /* Uptime beyond 2^31 and 2^32 ms: one typo must not look like a lock, an
     * old lock must not come back, and a new one must still hold. */
    for (int days = 26; days <= 52; days += 26) {
        g_ms = days * DAY;
        ask("10.0.0.5", "/", false, BAD);
        check("long uptime: one typo", ask("10.0.0.5", "/", false, GOOD) == 200);
    }
    g_ms = 4294967296LL - 10000;
    for (int i = 0; i < 5; i++) {
        ask("10.0.0.6", "/", false, BAD);
    }
    check("lock across the 32-bit wrap", ask("10.0.0.6", "/", false, GOOD) == 429);
    g_ms += 20000;
    check("still locked after the wrap", ask("10.0.0.6", "/", false, GOOD) == 429);
    g_ms += 30 * DAY;
    check("old lock stays over", ask("10.0.0.6", "/", false, GOOD) == 200);

    /* The setup AP: no login, but only for its own clients. */
    g_setup = true;
    check("setup AP client", ask("192.168.4.2", "/api/wifi", true, NULL) == 200);
    check("LAN client in setup mode", ask("192.168.1.2", "/api/wifi", true, NULL) == 401);
    g_setup = false;
    check("192.168.4.x outside setup mode", ask("192.168.4.2", "/", false, NULL) == 401);

    /* PUT /api/settings: only ioBroker's one call stays open. */
    static const struct { const char *body; bool open; } puts[] = {
        { "{\"system\": {\"rawCanIds\": \"0x250,0x569\"}}", true },
        { "{\"system\": {\"rawCanIds\": \"\"}}", true },
        { "{\"system\": {\"rawCanIds\": 592}}", false },
        { "{\"system\": {\"rawCanIds\": \"0x250\", \"writeEnabled\": true}}", false },
        { "{\"system\": {\"rawCanIds\": \"0x250\"}, \"mqtt\": {\"host\": \"x\"}}", false },
        { "{\"system\": {\"RAWCANIDS\": \"0x250\"}}", false },
        { "{\"system\": {\"rawCanIds\": \"0x250\"}, \"system\": {\"writeEnabled\": true}}", false },
        { "{\"mqtt\": {\"host\": \"evil\"}}", false },
        { "{\"security\": {\"authEnabled\": false}}", false },
        { "{}", false },
        { "[]", false },
    };
    for (size_t i = 0; i < sizeof(puts) / sizeof(puts[0]); i++) {
        cJSON *j = cJSON_Parse(puts[i].body);
        bool open = web_auth_is_integration_settings(j);
        if (open != puts[i].open) {
            printf("  settings body: %s\n", puts[i].body);
        }
        check("settings body classified", open == puts[i].open);
        cJSON_Delete(j);
    }

    printf("web login: %d checks, %d failed\n", count, fail);
    return fail ? 1 : 0;
}
