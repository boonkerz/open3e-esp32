#include "httpd_api.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <time.h>
#include <string.h>
#include <sys/stat.h>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_https_server.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "app_config.h"
#include "can_port.h"
#include "cantrace.h"
#include "collect.h"
#include "collect_parse.h"
#include "contact.h"
#include "crashlog.h"
#include "derived.h"
#include "e3_scan.h"
#include "em380.h"
#include "hold.h"
#include "knx.h"
#include "ha_disco.h"
#include "mqtt_pub.h"
#include "net_prov.h"
#include "onewire.h"
#include "o3e_codec.h"
#include "o3e_db.h"
#include "o3e_json.h"
#include "ota.h"
#include "update.h"
#include "poller.h"
#include "raw_relay.h"
#include "sysinfo.h"
#include "web_auth.h"
#include "web_tls.h"
#include "wg_link.h"

static const char *TAG = "http";
static httpd_handle_t server;
static bool tls_server;
static bool transport_watch_started;

/* Restart after the handler has returned.
 *
 * Calling esp_restart() from inside a handler cuts the response off before the
 * server has finished writing it and closed the connection, so the browser
 * waits for an answer that never arrives -- the request simply hangs. Handing
 * the reboot to a timer lets the handler return, the response reach the client
 * and the socket close first. */
static void restart_cb(void *arg)
{
    (void)arg;
    ESP_LOGW(TAG, "restarting on request");
    esp_restart();
}

static void restart_soon(uint32_t delay_ms)
{
    static esp_timer_handle_t t;
    if (!t) {
        const esp_timer_create_args_t ta = { .callback = restart_cb, .name = "restart" };
        if (esp_timer_create(&ta, &t) != ESP_OK) {
            return;
        }
    }
    esp_timer_start_once(t, (uint64_t)delay_ms * 1000);
}

#define MAX_BODY 16384

/* Bumped whenever /api/rawread or /api/rawwrite's request/response shape
 * changes, so a caller can tell a firmware too old to have them apart from
 * one that simply answered "no" (see docs/raw-gateway-api.md upstream). */
#define RAW_API_VERSION 1

/* Counted here rather than in can_port.c: these are the external client's
 * reads, kept apart from the local poller's `poll.failures` so the status
 * page can say which of the two is losing values. */
static uint32_t s_rawread_reads, s_rawread_no_response, s_rawread_errors;
static uint32_t s_rawwrite_writes, s_rawwrite_errors;

/* ------------------------------------------------------------------ */
/* helpers                                                              */

/* Send a string literal as a chunk.
 *
 * Passing the length by hand invites exactly the mistake that made this
 * necessary: "{\"n\":{" was counted as five characters, so the opening brace of
 * the inner object never went out and every response was invalid JSON. The
 * browser then silently had no datapoint names and blamed the database. */
static esp_err_t send_chunk_str(httpd_req_t *r, const char *s)
{
    size_t n = strlen(s);
    /* A zero-length chunk is how the protocol says "response finished". Sent
     * by accident in the middle, it ends the body early and every later chunk
     * fails -- so an empty string is nothing, not a terminator. */
    return n ? httpd_resp_send_chunk(r, s, n) : ESP_OK;
}

static esp_err_t send_json(httpd_req_t *r, const char *json)
{
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_sendstr(r, json);
}

/* Revalidation by content. Files and the name list are sent "no-cache", so a
 * browser asks again every time -- and with an ETag the answer to a repeat is
 * an empty 304 instead of the whole body. That is what made the interface
 * slow over a slow LTE uplink (NerdyProjects, PR #17): 130 KB of names and
 * 75 KB of interface on every load, for content that changes with an update.
 *
 * `etag` must stay valid until the response is sent; the server keeps the
 * pointer, not a copy. */
static bool etag_fresh(httpd_req_t *r, const char *etag)
{
    char have[96];
    if (httpd_req_get_hdr_value_str(r, "If-None-Match", have, sizeof(have)) != ESP_OK) {
        return false;
    }
    return strstr(have, etag) != NULL;
}

static esp_err_t send_not_modified(httpd_req_t *r, const char *etag)
{
    httpd_resp_set_status(r, "304 Not Modified");
    httpd_resp_set_hdr(r, "ETag", etag);
    httpd_resp_set_hdr(r, "Cache-Control", "no-cache");
    return httpd_resp_send(r, NULL, 0);
}

/* Collects small pieces into one chunk per TCP segment or so. One chunk per
 * datapoint name meant about 3000 chunks for the name list, each with its own
 * framing and its own trip through lwIP: 2 s on the local network, far more
 * over a link with a long round trip. */
typedef struct {
    httpd_req_t *r;
    size_t       len;
    bool         failed;
    char         buf[1400];
} chunker_t;

static void chunker_add(chunker_t *c, const char *s, size_t n)
{
    if (c->failed) {
        return;
    }
    if (c->len + n > sizeof(c->buf)) {
        if (c->len && httpd_resp_send_chunk(c->r, c->buf, c->len) != ESP_OK) {
            c->failed = true;
            return;
        }
        c->len = 0;
        if (n > sizeof(c->buf)) {
            c->failed = httpd_resp_send_chunk(c->r, s, n) != ESP_OK;
            return;
        }
    }
    memcpy(c->buf + c->len, s, n);
    c->len += n;
}

static esp_err_t chunker_end(chunker_t *c)
{
    if (!c->failed && c->len &&
        httpd_resp_send_chunk(c->r, c->buf, c->len) != ESP_OK) {
        c->failed = true;
    }
    if (c->failed) {
        return ESP_FAIL;
    }
    return httpd_resp_send_chunk(c->r, NULL, 0);
}

static esp_err_t send_err(httpd_req_t *r, int code, const char *msg)
{
    o3e_buf_t b;
    o3e_buf_init(&b);
    o3e_buf_adds(&b, "{\"error\": ");
    o3e_buf_add_json_str(&b, msg);
    o3e_buf_addc(&b, '}');

    char status[32];
    snprintf(status, sizeof(status), "%d %s", code,
             code == 400 ? "Bad Request" : code == 404 ? "Not Found" :
             code == 409 ? "Conflict" : "Internal Server Error");
    httpd_resp_set_status(r, status);
    httpd_resp_set_type(r, "application/json");
    esp_err_t e = httpd_resp_sendstr(r, b.buf ? b.buf : "{\"error\":\"?\"}");
    o3e_buf_free(&b);
    return e;
}

/* Read the whole request body. Returns NULL and answers the client on error. */
static char *read_body(httpd_req_t *r)
{
    if (r->content_len <= 0 || r->content_len > MAX_BODY) {
        send_err(r, 400, "request body missing or too large");
        return NULL;
    }
    char *buf = malloc((size_t)r->content_len + 1);
    if (!buf) {
        send_err(r, 500, "out of memory");
        return NULL;
    }
    int got = 0;
    while (got < r->content_len) {
        int n = httpd_req_recv(r, buf + got, (size_t)(r->content_len - got));
        if (n <= 0) {
            free(buf);
            send_err(r, 400, "could not read the request body");
            return NULL;
        }
        got += n;
    }
    buf[got] = '\0';
    return buf;
}

static bool query_u16(httpd_req_t *r, const char *key, uint16_t *out)
{
    char q[128], val[16];
    if (httpd_req_get_url_query_str(r, q, sizeof(q)) != ESP_OK) {
        return false;
    }
    if (httpd_query_key_value(q, key, val, sizeof(val)) != ESP_OK) {
        return false;
    }
    *out = (uint16_t)strtol(val, NULL, 0);
    return true;
}

static bool query_str(httpd_req_t *r, const char *key, char *out, size_t out_sz)
{
    char q[128];
    if (httpd_req_get_url_query_str(r, q, sizeof(q)) != ESP_OK) {
        return false;
    }
    return httpd_query_key_value(q, key, out, out_sz) == ESP_OK;
}

/* Parse a hex string (upper- or lowercase) into bytes. False on an odd
 * length, a non-hex digit, or more bytes than `cap` holds -- `*out_len` is
 * only meaningful when this returns true. */
static bool hex_to_bytes(const char *hex, uint8_t *out, size_t cap, size_t *out_len)
{
    size_t hexlen = strlen(hex);
    if (hexlen % 2 != 0 || hexlen / 2 > cap) {
        return false;
    }
    for (size_t i = 0; i < hexlen / 2; i++) {
        char hi = hex[i * 2], lo = hex[i * 2 + 1];
        if (!isxdigit((unsigned char)hi) || !isxdigit((unsigned char)lo)) {
            return false;
        }
        char byte_str[3] = { hi, lo, '\0' };
        out[i] = (uint8_t)strtol(byte_str, NULL, 16);
    }
    *out_len = hexlen / 2;
    return true;
}

/* ------------------------------------------------------------------ */
/* status                                                               */

static esp_err_t h_status(httpd_req_t *r)
{
    net_status_t net;
    can_stats_t can;
    mqtt_stats_t mq;
    poll_stats_t poll;
    scan_status_t scan;
    sys_cfg_t sys;

    net_prov_status(&net);
    can_port_stats(&can);
    mqtt_pub_stats(&mq);
    int ha_sensors = 0, ha_controls = 0;
    ha_disco_counts(&ha_sensors, &ha_controls);
    grid_hold_status_t gh;
    grid_hold_status(&gh);
    storage_hold_status_t sh;
    storage_hold_status(&sh);
    poller_stats(&poll);
    e3_scan_status(&scan);
    sys_cfg_get(&sys);
    wg_link_status_t wg;
    wg_link_status(&wg);

    o3e_buf_t b;
    o3e_buf_init(&b);
    /* The first chunk below carries two version strings of up to 31 bytes
     * each plus the database version and the security flags; 768 leaves room
     * even for an unusually long build date. */
    char t[768];

    ota_info_t ota;
    ota_info(&ota);

    /* Local wall-clock time, so a trace can be lined up against anything
     * outside this device. Empty until SNTP has answered. */
    char clock_str[32] = "";
    if (net_time_valid()) {
        time_t now = 0;
        time(&now);
        struct tm tm_local;
        localtime_r(&now, &tm_local);
        strftime(clock_str, sizeof(clock_str), "%Y-%m-%d %H:%M:%S", &tm_local);
    }

    const esp_app_desc_t *app = esp_app_get_description();
    /* The ELF checksum is what actually identifies a build: the version string
     * only changes when someone remembers to change it, this changes whenever
     * a single byte of code does. Eight characters is plenty to compare
     * against what the local build reports. */
    char elf_sha[17] = "";
    for (int i = 0; i < 8; i++) {
        snprintf(elf_sha + i * 2, 3, "%02x", app->app_elf_sha256[i]);
    }
    /* "firmware" is the whole build string, "0.2.0+ec2f7f9". "version" is the
     * release number alone, so a client comparing against a minimum version
     * does not have to know about the build-metadata suffix (see
     * CMakeLists.txt for how the string is composed). */
    char version[sizeof(app->version)];
    snprintf(version, sizeof(version), "%s", app->version);
    char *plus = strchr(version, '+');
    if (plus) {
        *plus = '\0';
    }
    snprintf(t, sizeof(t),
             "{\"firmware\": \"%s\", \"version\": \"%s\", "
             "\"buildDate\": \"%s %s\", \"elfSha\": \"%s\", "
             "\"idfVersion\": \"%s\", "
             "\"dbVersion\": \"%s\", \"dbLoaded\": %s, \"dbCount\": %u, "
             "\"uptimeS\": %llu, "
             "\"heapFree\": %u, \"heapMin\": %u, \"writeEnabled\": %s, "
             "\"rawWriteEnabled\": %s, \"rawApiVersion\": %u, "
             "\"partition\": \"%s\", \"pendingVerify\": %s, "
             "\"clock\": \"%s\", \"clockValid\": %s, "
             "\"authEnabled\": %s, \"https\": %s, ",
             app->version, version, app->date, app->time, elf_sha, app->idf_ver,
             o3e_db_version(), o3e_db_is_open() ? "true" : "false",
             (unsigned)o3e_db_count(),
             (unsigned long long)(esp_timer_get_time() / 1000000),
             (unsigned)esp_get_free_heap_size(),
             (unsigned)esp_get_minimum_free_heap_size(),
             sys.write_enabled ? "true" : "false",
             sys.raw_write_enabled ? "true" : "false", RAW_API_VERSION,
             ota.running, ota.pending_verify ? "true" : "false",
             clock_str, net_time_valid() ? "true" : "false",
             web_auth_enabled() ? "true" : "false",
             tls_server ? "true" : "false");
    o3e_buf_adds(&b, t);

    snprintf(t, sizeof(t),
             "\"net\": {\"state\": \"%s\", \"rssi\": %d, \"setupMode\": %s, "
             "\"ssid\": ",
             net.state == NET_STA_CONNECTED ? "connected"
               : net.state == NET_STA_CONNECTING ? "connecting"
               : net.state == NET_AP_SETUP ? "setup" : "booting",
             net.rssi, net_prov_is_setup_mode() ? "true" : "false");
    o3e_buf_adds(&b, t);
    /* An SSID is arbitrary user data and can contain quotes. */
    o3e_buf_add_json_str(&b, net.ssid);
    o3e_buf_adds(&b, ", \"ip\": ");
    o3e_buf_add_json_str(&b, net.ip);
    o3e_buf_adds(&b, ", \"apSsid\": ");
    o3e_buf_add_json_str(&b, net.ap_ssid);
    o3e_buf_adds(&b, ", \"bssid\": ");
    o3e_buf_add_json_str(&b, net.bssid);
    snprintf(t, sizeof(t), ", \"channel\": %u", net.channel);
    o3e_buf_adds(&b, t);
    o3e_buf_adds(&b, "}, ");

    /* busErrors is the driver's total and includes lost arbitration and the
     * interrupts that captured no code; the breakdown that follows is what
     * it was made of. */
    snprintf(t, sizeof(t),
             "\"can\": {\"state\": \"%s\", \"txFailed\": %u, \"txRetries\": %u, "
             "\"txTimeouts\": %u, "
             "\"rxMissed\": %u, \"busErrors\": %u, \"arbLost\": %u, "
             "\"uncaptured\": %u, "
             "\"bitErrors\": %u, \"stuffErrors\": %u, \"formErrors\": %u, "
             "\"crcErrors\": %u, \"ackErrors\": %u, \"otherErrors\": %u, "
             "\"rxErrors\": %u, \"txErrors\": %u, ",
             can.state ? can.state : "stopped", (unsigned)can.tx_failed,
             (unsigned)can.tx_retries, (unsigned)can.tx_timeouts, (unsigned)can.rx_missed,
             (unsigned)can.bus_errors, (unsigned)can.arb_lost,
             (unsigned)can.uncaptured,
             (unsigned)can.bit_errors, (unsigned)can.stuff_errors,
             (unsigned)can.form_errors, (unsigned)can.crc_errors,
             (unsigned)can.ack_errors, (unsigned)can.other_errors,
             (unsigned)can.rx_errors, (unsigned)can.tx_errors);
    o3e_buf_adds(&b, t);
    {
        can_timing_t tm;
        can_port_timing(&tm);
        snprintf(t, sizeof(t),
                 "\"timing\": {\"known\": %s, \"quanta\": %u, \"samplePoint\": %u, "
                 "\"sjw\": %u, \"custom\": %s}, ",
                 tm.known ? "true" : "false", tm.quanta, tm.sp_actual, tm.sjw_actual,
                 (tm.sp_permill || tm.sjw) ? "true" : "false");
        o3e_buf_adds(&b, t);
    }
    /* Where in the frame the errors were seen; only segments that occurred,
     * and segments sharing a name (the ID bits) summed. */
    o3e_buf_adds(&b, "\"errSegments\": {");
    {
        bool first = true;
        for (int code = 0; code < 32; code++) {
            if (!can.err_segments[code]) {
                continue;
            }
            const char *name = can_port_err_segment_name(code);
            char raw[8];
            if (!name) {
                /* A code the header has no name for: shown by number so it
                 * is not silently missing. Nothing shares its name, so it
                 * is emitted directly; the merge below would not find it
                 * and showed it with a count of zero. */
                snprintf(raw, sizeof(raw), "seg%d", code);
                snprintf(t, sizeof(t), "%s\"%s\": %u", first ? "" : ", ",
                         raw, (unsigned)can.err_segments[code]);
                o3e_buf_adds(&b, t);
                first = false;
                continue;
            }
            /* Sum segments with the same name once, at their first code. */
            bool seen = false;
            for (int k = 0; k < code; k++) {
                const char *other = can_port_err_segment_name(k);
                if (other && strcmp(other, name) == 0 && can.err_segments[k]) {
                    seen = true;
                    break;
                }
            }
            if (seen) {
                continue;
            }
            unsigned total = 0;
            for (int k = code; k < 32; k++) {
                const char *other = can_port_err_segment_name(k);
                if (other && strcmp(other, name) == 0) {
                    total += can.err_segments[k];
                }
            }
            snprintf(t, sizeof(t), "%s\"%s\": %u", first ? "" : ", ", name, total);
            o3e_buf_adds(&b, t);
            first = false;
        }
    }
    snprintf(t, sizeof(t),
             "}, \"txErrCount\": %u, \"rxErrCount\": %u, "
             "\"recoveries\": %u, \"holder\": \"%s\", \"heldMs\": %u}, ",
             (unsigned)can.tx_err_count, (unsigned)can.rx_err_count,
             (unsigned)can.recovery_count, can.holder, (unsigned)can.held_ms);
    o3e_buf_adds(&b, t);

    /* Whether the gateway is keeping quiet for somebody else, see
     * bus_guard.h. lastId/lastSid name the frame that caused it. */
    bus_guard_stats_t bg;
    bus_guard_stats(&bg, (uint32_t)(esp_timer_get_time() / 1000));
    snprintf(t, sizeof(t),
             "\"guard\": {\"enabled\": %s, \"active\": %s, \"remainingS\": %u, "
             "\"holds\": %u, \"critical\": %u, \"foreign\": %u, "
             "\"refused\": %u, \"settled\": %u, "
             "\"lastId\": %u, \"lastSid\": %u}, ",
             bg.enabled ? "true" : "false", bg.active ? "true" : "false",
             (unsigned)bg.remaining_s, (unsigned)bg.holds, (unsigned)bg.critical,
             (unsigned)bg.foreign, (unsigned)bg.refused, (unsigned)bg.settled,
             bg.last_id, bg.last_sid);
    o3e_buf_adds(&b, t);

    snprintf(t, sizeof(t),
             "\"mqtt\": {\"connected\": %s, \"published\": %u, \"errors\": %u, "
             "\"haSensors\": %d, \"haControls\": %d}, "
             "\"grid\": {\"active\": %s, \"watts\": %d, \"remainingS\": %u, "
             "\"writes\": %u, \"failures\": %u, "
             "\"charge\": %u, \"gridPower\": %d, \"storagePower\": %d, "
             "\"adjusts\": %u, \"readings\": %s, \"storage\": \"%s\", "
             "\"storageRemainingS\": %u, \"storageWrites\": %u, "
             "\"storageFailures\": %u}, ",
             mq.connected ? "true" : "false", (unsigned)mq.published,
             (unsigned)mq.errors, ha_sensors, ha_controls,
             gh.active ? "true" : "false", gh.watts, (unsigned)gh.remaining_s,
             (unsigned)gh.writes, (unsigned)gh.failures,
             (unsigned)gh.charge_w, gh.grid_w, gh.storage_w,
             (unsigned)gh.adjusts, gh.readings ? "true" : "false",
             storage_mode_name(sh.mode), (unsigned)sh.remaining_s,
             (unsigned)sh.writes, (unsigned)sh.failures);
    o3e_buf_adds(&b, t);

    snprintf(t, sizeof(t),
             "\"poll\": {\"points\": %u, \"polls\": %u, \"failures\": %u, "
             "\"published\": %u}, ",
             poll.active_points, (unsigned)poll.polls, (unsigned)poll.failures,
             (unsigned)poll.published);
    o3e_buf_adds(&b, t);

    raw_relay_stats_t rl;
    raw_relay_stats(&rl);
    snprintf(t, sizeof(t),
             "\"raw\": {\"enabled\": %s, \"nIds\": %u, \"frames\": %u, "
             "\"published\": %u, \"dropped\": %u}, ",
             rl.enabled ? "true" : "false", rl.n_ids,
             (unsigned)rl.frames, (unsigned)rl.published, (unsigned)rl.dropped);
    o3e_buf_adds(&b, t);

    /* The external client's UDS traffic, apart from the local poller's. A
     * "no response" here is a deadline passing, not a frame lost on the
     * wire; the wire's own counters are under `can`. */
    snprintf(t, sizeof(t),
             "\"rawRead\": {\"reads\": %u, \"noResponse\": %u, \"errors\": %u, "
             "\"writes\": %u, \"writeErrors\": %u}, ",
             (unsigned)s_rawread_reads, (unsigned)s_rawread_no_response,
             (unsigned)s_rawread_errors, (unsigned)s_rawwrite_writes,
             (unsigned)s_rawwrite_errors);
    o3e_buf_adds(&b, t);

    knx_status_t kx;
    knx_status(&kx);
    snprintf(t, sizeof(t),
             "\"knx\": {\"enabled\": %s, \"connected\": %s, \"sent\": %u, "
             "\"failures\": %u, \"address\": \"%u.%u.%u\", \"error\": ",
             kx.enabled ? "true" : "false", kx.connected ? "true" : "false",
             (unsigned)kx.sent, (unsigned)kx.failures,
             (kx.assigned >> 12) & 0x0F, (kx.assigned >> 8) & 0x0F, kx.assigned & 0xFF);
    o3e_buf_adds(&b, t);
    o3e_buf_add_json_str(&b, kx.last_error);
    o3e_buf_adds(&b, "}, ");

    o3e_buf_adds(&b, "\"contacts\": [");
    for (int i = 0; i < CONTACT_COUNT; i++) {
        contact_status_t cs;
        contact_status(i, &cs);
        snprintf(t, sizeof(t),
                 "%s{\"pin\": %d, \"enabled\": %s, \"mode\": \"%s\", "
                 "\"active\": %s, \"edges\": %u, \"sinceS\": %u, \"name\": ",
                 i ? ", " : "", CONTACT_PINS[i],
                 cs.enabled ? "true" : "false",
                 contact_mode_str(cs.mode),
                 cs.active ? "true" : "false",
                 (unsigned)cs.edges, (unsigned)cs.since_s);
        o3e_buf_adds(&b, t);
        o3e_buf_add_json_str(&b, sys.contact[i].name);
        /* The probes on a pin in 1-Wire mode: address and last reading. */
        if (sys.contact[i].enabled && sys.contact[i].mode == CONTACT_MODE_ONEWIRE) {
            onewire_probe_t pr[ONEWIRE_MAX_PROBES];
            int n = onewire_probes(i, pr, ONEWIRE_MAX_PROBES);
            o3e_buf_adds(&b, ", \"probes\": [");
            for (int k = 0; k < n; k++) {
                char tv[24];
                if (pr[k].valid) {
                    snprintf(tv, sizeof(tv), "%.2f", (double)pr[k].temp_c);
                } else {
                    snprintf(tv, sizeof(tv), "null");
                }
                snprintf(t, sizeof(t), "%s{\"rom\": \"%016" PRIX64 "\", \"tempC\": %s}",
                         k ? ", " : "", pr[k].rom, tv);
                o3e_buf_adds(&b, t);
            }
            o3e_buf_adds(&b, "]");
        }
        o3e_buf_adds(&b, "}");
    }
    o3e_buf_adds(&b, "], ");

    const char *wg_state =
        wg.state == WG_LINK_UP ? "up"
        : wg.state == WG_LINK_CONNECTING ? "connecting"
        : wg.state == WG_LINK_WAITING ? "waiting"
        : wg.state == WG_LINK_ERROR ? "error" : "disabled";
    snprintf(t, sizeof(t),
             "\"wireguard\": {\"enabled\": %s, \"state\": \"%s\", "
             "\"peerUp\": %s, \"handshakeAgeS\": %u, \"endpointIp\": ",
             wg.enabled ? "true" : "false", wg_state,
             wg.peer_up ? "true" : "false", (unsigned)wg.handshake_age_s);
    o3e_buf_adds(&b, t);
    o3e_buf_add_json_str(&b, wg.endpoint_ip);
    o3e_buf_adds(&b, ", \"error\": ");
    o3e_buf_add_json_str(&b, wg.error);
    o3e_buf_adds(&b, "}, ");

    snprintf(t, sizeof(t),
             "\"scan\": {\"phase\": \"%s\", \"probed\": %u, \"total\": %u, "
             "\"ecus\": %u, \"curDid\": %u, \"ecuLimitHit\": %s, "
             "\"ecuLimit\": %u, \"stalledMs\": %u, "
             "\"cobFirst\": %u, \"cobLast\": %u, \"message\": ",
             scan.phase == SCAN_ECUS ? "ecus" : scan.phase == SCAN_DIDS ? "dids"
               : scan.phase == SCAN_DONE ? "done"
               : scan.phase == SCAN_FAILED ? "failed" : "idle",
             (unsigned)scan.probed, (unsigned)scan.total, scan.n_ecus, scan.cur_did,
             scan.ecu_limit_hit ? "true" : "false", SCAN_MAX_ECUS,
             (unsigned)(scan.last_progress_ms
                        ? (uint32_t)(esp_timer_get_time() / 1000) - scan.last_progress_ms
                        : 0),
             scan.cob_first, scan.cob_last);
    o3e_buf_adds(&b, t);
    o3e_buf_add_json_str(&b, scan.message);
    o3e_buf_adds(&b, "}}");

    esp_err_t e = send_json(r, b.buf ? b.buf : "{}");
    o3e_buf_free(&b);
    return e;
}

/* Per-task CPU share and stack headroom. Polled by the status page, so the
 * shares describe the interval between two polls. */
static esp_err_t h_sysinfo(httpd_req_t *r)
{
    sysinfo_t info;
    sysinfo_task_t tasks[SYSINFO_MAX_TASKS];
    size_t n = sysinfo_read(&info, tasks, SYSINFO_MAX_TASKS);

    o3e_buf_t b;
    o3e_buf_init(&b);
    char t[256];

    snprintf(t, sizeof(t),
             "{\"cpuAvailable\": %s, \"windowMs\": %u, \"tasks\": %u, "
             "\"heap\": {\"internalFree\": %u, \"internalMin\": %u, "
             "\"internalLargest\": %u, \"psramFree\": %u, \"psramMin\": %u}, "
             "\"taskList\": [",
             info.cpu_available ? "true" : "false", (unsigned)info.window_ms,
             (unsigned)info.n_tasks, (unsigned)info.heap_int_free,
             (unsigned)info.heap_int_min, (unsigned)info.heap_int_largest,
             (unsigned)info.heap_psram_free, (unsigned)info.heap_psram_min);
    o3e_buf_adds(&b, t);

    for (size_t i = 0; i < n; i++) {
        o3e_buf_adds(&b, i ? ", {\"name\": " : "{\"name\": ");
        o3e_buf_add_json_str(&b, tasks[i].name);
        snprintf(t, sizeof(t),
                 ", \"cpu\": %u, \"stackFree\": %u, \"prio\": %u, "
                 "\"core\": %d, \"state\": \"%c\"}",
                 tasks[i].cpu_permille, (unsigned)tasks[i].stack_free,
                 tasks[i].priority, tasks[i].core, tasks[i].state);
        o3e_buf_adds(&b, t);
    }
    o3e_buf_adds(&b, "]}");

    esp_err_t e = send_json(r, b.buf ? b.buf : "{}");
    o3e_buf_free(&b);
    return e;
}

/* ------------------------------------------------------------------ */
/* Wi-Fi setup                                                          */

static esp_err_t h_wifi_scan(httpd_req_t *r)
{
    char *json = net_prov_scan_json();
    esp_err_t e = send_json(r, json ? json : "[]");
    free(json);
    return e;
}

static esp_err_t h_wifi_save(httpd_req_t *r)
{
    char *body = read_body(r);
    if (!body) {
        return ESP_OK;
    }
    cJSON *j = cJSON_Parse(body);
    free(body);
    if (!j) {
        return send_err(r, 400, "not valid JSON");
    }

    wifi_cfg_t cfg;
    wifi_cfg_get(&cfg);
    const cJSON *ssid = cJSON_GetObjectItem(j, "ssid");
    const cJSON *pass = cJSON_GetObjectItem(j, "pass");
    const cJSON *host = cJSON_GetObjectItem(j, "hostname");
    const cJSON *appw = cJSON_GetObjectItem(j, "apPass");
    if (!cJSON_IsString(ssid) || !ssid->valuestring[0]) {
        cJSON_Delete(j);
        return send_err(r, 400, "an SSID is required");
    }
    snprintf(cfg.ssid, sizeof(cfg.ssid), "%s", ssid->valuestring);
    if (cJSON_IsString(pass)) {
        snprintf(cfg.pass, sizeof(cfg.pass), "%s", pass->valuestring);
    }
    if (cJSON_IsString(host) && host->valuestring[0]) {
        snprintf(cfg.hostname, sizeof(cfg.hostname), "%s", host->valuestring);
    }
    if (cJSON_IsString(appw) && strlen(appw->valuestring) >= 8) {
        snprintf(cfg.ap_pass, sizeof(cfg.ap_pass), "%s", appw->valuestring);
    }
    cJSON_Delete(j);

    if (!wifi_cfg_set(&cfg)) {
        return send_err(r, 500, "could not save the settings");
    }
    send_json(r, "{\"ok\": true, \"restarting\": true}");
    restart_soon(800);
    return ESP_OK;
}

static esp_err_t h_wifi_forget(httpd_req_t *r)
{
    wifi_cfg_clear();
    send_json(r, "{\"ok\": true, \"restarting\": true}");
    restart_soon(800);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* scan and datapoints                                                  */

static esp_err_t h_scan_start(httpd_req_t *r)
{
    char *body = read_body(r);
    scan_mode_t mode = SCAN_MODE_KNOWN;
    uint16_t first = 0, last = 0;
    if (body) {
        cJSON *j = cJSON_Parse(body);
        if (j) {
            const char *m = sel_str(j, "mode");
            if (m && strcmp(m, "full") == 0) {
                mode = SCAN_MODE_FULL;
            }
            first = sel_u16(j, "cobFirst", 0);
            last = sel_u16(j, "cobLast", 0);
        }
        cJSON_Delete(j);
        free(body);
    }
    if (!e3_scan_start(mode, first, last)) {
        return send_err(r, 409, "a scan is already running");
    }
    return send_json(r, "{\"ok\": true}");
}

static esp_err_t h_scan_abort(httpd_req_t *r)
{
    e3_scan_abort();
    return send_json(r, "{\"ok\": true}");
}

/* End a hold by hand: the person at the device knows the commissioning run
 * is over and does not want to wait out the silence. */
static esp_err_t h_guard_release(httpd_req_t *r)
{
    bus_guard_release();
    return send_json(r, "{\"ok\": true}");
}

static esp_err_t h_system(httpd_req_t *r)
{
    char *json = e3_scan_result_json();
    esp_err_t e = send_json(r, json ? json : "{\"devices\": []}");
    free(json);
    return e;
}

static esp_err_t h_devices_put(httpd_req_t *r)
{
    char *body = read_body(r);
    if (!body) {
        return ESP_OK;
    }
    cJSON *j = cJSON_Parse(body);
    free(body);
    if (!cJSON_IsArray(j)) {
        cJSON_Delete(j);
        return send_err(r, 400, "expected a JSON array of {addr, name}");
    }

    int renamed = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, j) {
        const cJSON *addr = cJSON_GetObjectItem(it, "addr");
        const cJSON *name = cJSON_GetObjectItem(it, "name");
        if (cJSON_IsNumber(addr) && cJSON_IsString(name) &&
            e3_scan_rename((uint16_t)addr->valuedouble, name->valuestring)) {
            renamed++;
        }
    }
    cJSON_Delete(j);

    /* Names feed the {device} placeholder, so the topics have to be rebuilt. */
    if (renamed) {
        poller_reload();
    }
    return send_json(r, "{\"ok\": true}");
}

/* Codec description for one DID, streamed straight from the database so the UI
 * can show field names, units, descriptions and the access flag. */
static esp_err_t h_datapoint(httpd_req_t *r)
{
    uint16_t did = 0, len = 0;
    if (!query_u16(r, "did", &did)) {
        return send_err(r, 400, "did parameter is required");
    }
    query_u16(r, "len", &len);

    char *json = o3e_db_json(did, len);
    if (!json) {
        return send_err(r, 404, "unknown DID");
    }
    esp_err_t e = send_json(r, json);
    free(json);
    return e;
}

/* The energy meter frames the database knows about, with whatever the meter
 * last broadcast for each. Frames never seen come back without a value, which
 * is how the UI tells "no meter on this bus" from "meter present". */
/* Bus diagnosis: a loopback self-test followed by a listen-only sweep across
 * the common bit rates. Together they say whether a silent bus is the
 * controller, the wiring, or the bit rate. */
static esp_err_t h_candiag(httpd_req_t *r)
{
    /* The sweep takes the bus for several seconds; polling has to stand
     * aside the same way it does for a scan. */
    bool was_paused = poller_is_paused();
    poller_pause(true);

    char err[192] = "";
    bool loop_ok = can_diag_loopback(err, sizeof(err));

    static const uint32_t rates[] = { 250000, 125000, 500000, 1000000 };
    can_diag_t res[sizeof(rates) / sizeof(rates[0])];
    memset(res, 0, sizeof(res));
    char lerr[192] = "";
    bool listened = can_diag_listen(rates, sizeof(rates) / sizeof(rates[0]),
                                    2000, res, lerr, sizeof(lerr));

    if (!was_paused) {
        poller_pause(false);
    }

    o3e_buf_t b;
    o3e_buf_init(&b);
    char t[160];
    snprintf(t, sizeof(t), "{\"loopback\": %s, \"loopbackError\": ",
             loop_ok ? "true" : "false");
    o3e_buf_adds(&b, t);
    o3e_buf_add_json_str(&b, loop_ok ? "" : err);
    snprintf(t, sizeof(t), ", \"listenOk\": %s, \"listenError\": ",
             listened ? "true" : "false");
    o3e_buf_adds(&b, t);
    o3e_buf_add_json_str(&b, listened ? "" : lerr);
    o3e_buf_adds(&b, ", \"rates\": [");

    for (size_t i = 0; i < sizeof(rates) / sizeof(rates[0]); i++) {
        snprintf(t, sizeof(t),
                 "%s{\"bitrate\": %u, \"frames\": %u, \"repeats\": %u, "
                 "\"errors\": %u, \"ids\": [",
                 i ? ", " : "", (unsigned)res[i].bitrate, (unsigned)res[i].frames,
                 (unsigned)res[i].repeats, (unsigned)res[i].errors);
        o3e_buf_adds(&b, t);
        for (uint8_t k = 0; k < res[i].n_ids; k++) {
            snprintf(t, sizeof(t), "%s\"0x%03X\"", k ? ", " : "",
                     (unsigned)res[i].ids[k]);
            o3e_buf_adds(&b, t);
        }
        o3e_buf_adds(&b, "]}");
    }
    o3e_buf_adds(&b, "]}");

    esp_err_t e = send_json(r, b.buf ? b.buf : "{}");
    o3e_buf_free(&b);
    return e;
}

static esp_err_t h_em380(httpd_req_t *r)
{
    em380_stats_t st;
    em380_stats(&st);

    o3e_buf_t b;
    o3e_buf_init(&b);
    char t[192];

    snprintf(t, sizeof(t),
             "{\"enabled\": %s, \"seen\": %s, \"frames\": %u, \"published\": %u, "
             "\"dropped\": %u, "
             "\"canFirst\": %u, \"canLast\": %u, \"frameList\": [",
             st.enabled ? "true" : "false", st.seen ? "true" : "false",
             (unsigned)st.frames, (unsigned)st.published, (unsigned)st.dropped,
             EM380_CAN_FIRST, EM380_CAN_LAST);
    o3e_buf_adds(&b, t);

    for (size_t i = 0; i < o3e_db_em_count(); i++) {
        const o3e_em_entry_t *e = o3e_db_em_at(i);
        if (!e) {
            continue;
        }
        char *desc = o3e_db_em_json(e->can_id);
        o3e_node_t *node = desc ? o3e_codec_compile(desc) : NULL;
        free(desc);

        snprintf(t, sizeof(t), "%s{\"canId\": %u, \"canIdHex\": \"0x%03X\", "
                 "\"len\": %u, \"address\": %u, \"name\": ",
                 i ? ", " : "", e->can_id, e->can_id, e->dlen,
                 /* Even IDs belong to the meter at CAN address 97, odd to 98. */
                 (e->can_id % 2) ? 98 : 97);
        o3e_buf_adds(&b, t);
        o3e_buf_add_json_str(&b, node && node->id ? node->id : "");
        o3e_codec_free(node);

        char *val = em380_last_json(e->can_id);
        if (val) {
            o3e_buf_adds(&b, ", \"value\": ");
            o3e_buf_adds(&b, val);
            free(val);
        }
        o3e_buf_addc(&b, '}');
    }
    o3e_buf_adds(&b, "]}");

    esp_err_t e = send_json(r, b.buf ? b.buf : "{}");
    o3e_buf_free(&b);
    return e;
}

/* did -> name and German label, for every datapoint the database knows.
 *
 * The scan result stores only numbers; names are resolved here, once, instead
 * of being repeated for every datapoint of every ECU. Streamed straight from
 * the resident index, so it costs no heap. */
/* Values the gateway works out itself (derived.h), for the plant picture in
 * the browser: null while there is none. */
static esp_err_t h_derived(httpd_req_t *r)
{
    double pct;
    char body[48];
    if (derived_efficiency(&pct)) {
        snprintf(body, sizeof(body), "{\"efficiency\": %.1f}", pct);
    } else {
        snprintf(body, sizeof(body), "{\"efficiency\": null}");
    }
    return send_json(r, body);
}

static esp_err_t h_names(httpd_req_t *r)
{
    /* The ETag is a checksum over every name it would send, so it changes
     * exactly when the list does -- with the database, or with a firmware
     * that brings other German labels -- and costs a pass over RAM. */
    uint32_t crc = 0;
    for (size_t i = 0; i < o3e_db_count(); i++) {
        const o3e_dp_entry_t *e = o3e_db_at(i);
        const char *name = o3e_db_name(e);
        const char *de = o3e_db_name_de(i);
        if (e && name) {
            crc = esp_rom_crc32_le(crc, (const uint8_t *)&e->did, sizeof(e->did));
            crc = esp_rom_crc32_le(crc, (const uint8_t *)name, strlen(name) + 1);
        }
        if (de) {
            crc = esp_rom_crc32_le(crc, (const uint8_t *)de, strlen(de) + 1);
        }
    }
    char etag[24];
    snprintf(etag, sizeof(etag), "\"n%08lx\"", (unsigned long)crc);
    if (etag_fresh(r, etag)) {
        return send_not_modified(r, etag);
    }

    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(r, "ETag", etag);

    /* On the heap: the server task's stack has other uses. */
    chunker_t *c = calloc(1, sizeof(*c));
    if (!c) {
        return send_err(r, 500, "out of memory");
    }
    c->r = r;
    chunker_add(c, "{\"n\":{", 6);

    char part[192];
    for (size_t i = 0; i < o3e_db_count(); i++) {
        const o3e_dp_entry_t *e = o3e_db_at(i);
        const char *name = o3e_db_name(e);
        if (!e || !name) {
            continue;
        }
        int n = snprintf(part, sizeof(part), "%s\"%u\":\"%s\"",
                         i ? "," : "", e->did, name);
        if (n > 0) {
            chunker_add(c, part, (size_t)n < sizeof(part) ? (size_t)n : sizeof(part) - 1);
        }
    }
    chunker_add(c, "},\"de\":{", 8);
    bool first = true;
    for (size_t i = 0; i < o3e_db_count(); i++) {
        const o3e_dp_entry_t *e = o3e_db_at(i);
        const char *de = o3e_db_name_de(i);
        if (!e || !de || !de[0]) {
            continue;
        }
        int n = snprintf(part, sizeof(part), "%s\"%u\":\"%s\"",
                         first ? "" : ",", e->did, de);
        first = false;
        if (n > 0) {
            chunker_add(c, part, (size_t)n < sizeof(part) ? (size_t)n : sizeof(part) - 1);
        }
    }
    chunker_add(c, "}}", 2);
    esp_err_t err = chunker_end(c);
    free(c);
    return err;
}

/* What the broadcast channel has announced, newest activity first. Each entry
 * is an ordinary open3e datapoint, so it is named and decoded like any other. */
static esp_err_t h_collect(httpd_req_t *r)
{
    collect_stats_t st;
    collect_stats(&st);

    /* Static rather than a fresh 1.5 KiB of internal RAM on every poll of the
     * page: the HTTP server runs one worker, so there is no second caller, and
     * internal RAM is the scarce kind here. A failed allocation used to turn
     * into a 500 that the page rendered as a dash. */
    static collect_entry_t e[COLLECT_MAX_DIDS];
    size_t n = collect_entries(e, COLLECT_MAX_DIDS);

    /* Streamed, not assembled.
     *
     * On a Vitocharge bus this answer is around fifteen kilobytes: 43
     * datapoints, one of them decoding to a value of 1.5 KiB on its own. A
     * doubling buffer reaches that through 1, 2, 4, 8, 16 KiB, and the last
     * step needs the old and the new alive at once -- some 24 KiB, all of it
     * internal RAM, because allocations below 16 KiB never go to PSRAM here.
     * The request simply died. Sent in pieces there is no large buffer at all,
     * and the peak is the longest single value. */
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-cache");

    char t[192];
    snprintf(t, sizeof(t),
             "{\"enabled\": %s, \"messages\": %u, \"incomplete\": %u, "
             "\"dropped\": %u, \"published\": %u, \"canIds\": [",
             st.enabled ? "true" : "false", (unsigned)st.messages,
             (unsigned)st.incomplete, (unsigned)st.dropped,
             (unsigned)st.published);
    send_chunk_str(r, t);
    for (uint8_t k = 0; k < st.n_ids; k++) {
        snprintf(t, sizeof(t), "%s\"0x%03X\"", k ? "," : "", st.can_ids[k]);
        send_chunk_str(r, t);
    }
    send_chunk_str(r, "], \"dids\": [");

    esp_err_t rc = ESP_OK;
    for (size_t i = 0; i < n && rc == ESP_OK; i++) {
        /* Name and value were produced when the message arrived; this handler
         * only formats them. */
        snprintf(t, sizeof(t), "%s{\"did\": %u, \"len\": %u, \"count\": %u, \"name\": \"%s\"",
                 i ? ", " : "", e[i].did, e[i].len, (unsigned)e[i].count,
                 e[i].name ? e[i].name : "");
        rc = send_chunk_str(r, t);
        if (rc == ESP_OK && e[i].json) {
            rc = send_chunk_str(r, ", \"value\": ");
            if (rc == ESP_OK) {
                rc = send_chunk_str(r, e[i].json);
            }
        }
        if (rc == ESP_OK) {
            rc = send_chunk_str(r, "}");
        }
    }
    collect_entries_free(e, n);
    if (rc != ESP_OK) {
        return ESP_FAIL;
    }
    send_chunk_str(r, "]}");
    return httpd_resp_send_chunk(r, NULL, 0);
}

/* Why the device last restarted, and where it crashed if it did. */
static esp_err_t h_crash(httpd_req_t *r)
{
    if (r->method == HTTP_DELETE) {
        return crashlog_clear() ? send_json(r, "{\"ok\": true}")
                                : send_err(r, 500, "cannot erase the core dump");
    }
    char out[768];
    crashlog_json(out, sizeof(out));
    return send_json(r, out);
}

static esp_err_t h_points_get(httpd_req_t *r)
{
    char *json = app_config_read_file(CFG_POINTS_PATH);
    esp_err_t e = send_json(r, json ? json : "[]");
    free(json);
    return e;
}

/* The plant probe: an opaque JSON object the web interface stores after it
 * has read the datapoints that tell one installation from another. Kept on
 * the device rather than in the browser so every browser, and the backup,
 * sees the same plant; the device itself never interprets it. */
static esp_err_t h_plant_get(httpd_req_t *r)
{
    char *json = app_config_read_file(CFG_PLANT_PATH);
    esp_err_t e = send_json(r, json ? json : "{}");
    free(json);
    return e;
}

static esp_err_t h_plant_put(httpd_req_t *r)
{
    char *body = read_body(r);
    if (!body) {
        return ESP_OK;
    }
    cJSON *j = cJSON_Parse(body);
    if (!cJSON_IsObject(j)) {
        cJSON_Delete(j);
        free(body);
        return send_err(r, 400, "expected a JSON object");
    }
    cJSON_Delete(j);
    bool ok = app_config_write_file(CFG_PLANT_PATH, body, strlen(body));
    free(body);
    if (!ok) {
        return send_err(r, 500, "could not save the plant profile");
    }
    return send_json(r, "{\"ok\": true}");
}

/* The schematic without values, drawn by the browser from the profile and
 * stored next to the web files, so Home Assistant's picture-elements card can
 * use http://<gateway>/plant.svg as its background. Served by serve_file()
 * like any other asset; a new storage image drops it, and the card button
 * puts it back. */
static esp_err_t h_plant_svg_put(httpd_req_t *r)
{
    char *body = read_body(r);
    if (!body) {
        return ESP_OK;
    }
    if (strncmp(body, "<svg", 4) != 0) {
        free(body);
        return send_err(r, 400, "expected an SVG document");
    }
    bool ok = app_config_write_file(CFG_WWW_DIR "/plant.svg", body, strlen(body));
    free(body);
    if (!ok) {
        return send_err(r, 500, "could not save the picture");
    }
    ha_disco_plant_image(false);
    return send_json(r, "{\"ok\": true}");
}

/* The same picture as a template with {{id}} in place of every value, plus
 * the list of datapoints behind the ids: plant_image.c fills it every minute
 * and publishes the result, for dashboards that want a finished image. */
static esp_err_t h_plant_live_put(httpd_req_t *r)
{
    char *body = read_body(r);
    if (!body) {
        return ESP_OK;
    }
    if (strncmp(body, "<svg", 4) != 0) {
        free(body);
        return send_err(r, 400, "expected an SVG document");
    }
    bool ok = app_config_write_file(CFG_WWW_DIR "/plant_live.svg", body, strlen(body));
    free(body);
    return ok ? send_json(r, "{\"ok\": true}") : send_err(r, 500, "could not save the template");
}

static esp_err_t h_plant_slots_put(httpd_req_t *r)
{
    char *body = read_body(r);
    if (!body) {
        return ESP_OK;
    }
    cJSON *j = cJSON_Parse(body);
    if (!cJSON_IsArray(j)) {
        cJSON_Delete(j);
        free(body);
        return send_err(r, 400, "expected a JSON array of slots");
    }
    cJSON_Delete(j);
    bool ok = app_config_write_file(CFG_MOUNT "/plant_slots.json", body, strlen(body));
    free(body);
    return ok ? send_json(r, "{\"ok\": true}") : send_err(r, 500, "could not save the slots");
}

static esp_err_t h_points_put(httpd_req_t *r)
{
    char *body = read_body(r);
    if (!body) {
        return ESP_OK;
    }
    cJSON *j = cJSON_Parse(body);
    if (!cJSON_IsArray(j)) {
        cJSON_Delete(j);
        free(body);
        return send_err(r, 400, "expected a JSON array of datapoints");
    }
    cJSON_Delete(j);

    /* Clear the old discovery topics before the selection changes, so entities
     * that were just removed do not linger in Home Assistant. */
    ha_disco_clear_all();

    bool ok = app_config_write_file(CFG_POINTS_PATH, body, strlen(body));
    free(body);
    if (!ok) {
        return send_err(r, 500, "could not save the selection");
    }
    poller_reload();
    return send_json(r, "{\"ok\": true}");
}

/* ------------------------------------------------------------------ */
/* manual read / write                                                  */

/* Several datapoints of one device in one call, read back to back: the
 * "Anlage" tab refreshes its whole picture in one round instead of one value
 * a second (NerdyProjects, discussion #22). The bus still carries one request
 * at a time; what this saves is the HTTP round trip and the pause between.
 *
 * Every read holds this server's only task, so the batch is bounded twice:
 * by its length, and by giving up on the rest once a device stops answering
 * -- two timeouts in a row would otherwise turn into a dozen seconds in
 * which not even a status poll gets through. */
#define READ_MAX_BATCH     24
#define READ_MAX_TIMEOUTS  2

static esp_err_t read_batch(httpd_req_t *r, uint16_t ecu, char *dids)
{
    o3e_buf_t b;
    o3e_buf_init(&b);
    char t[48];
    snprintf(t, sizeof(t), "{\"ecu\": \"0x%03x\", \"values\": [", ecu);
    o3e_buf_adds(&b, t);

    int count = 0, timeouts = 0;
    char *save = NULL;
    for (char *tok = strtok_r(dids, ",", &save); tok && count < READ_MAX_BATCH;
         tok = strtok_r(NULL, ",", &save), count++) {
        uint16_t did = (uint16_t)strtol(tok, NULL, 0);
        snprintf(t, sizeof(t), "%s{\"did\": %u, ", count ? ", " : "", did);
        o3e_buf_adds(&b, t);
        if (timeouts >= READ_MAX_TIMEOUTS) {
            o3e_buf_adds(&b, "\"error\": \"skipped: device stopped answering\"}");
            continue;
        }
        char err[160] = "";
        char *json = poller_read_now(ecu, did, err, sizeof(err));
        if (json) {
            timeouts = 0;
            o3e_buf_adds(&b, "\"value\": ");
            o3e_buf_adds(&b, json);
            free(json);
        } else {
            /* Only silence counts towards giving up: a refusal is an answer. */
            timeouts = strcmp(err, "no response") == 0 ? timeouts + 1 : 0;
            o3e_buf_adds(&b, "\"error\": ");
            o3e_buf_add_json_str(&b, err);
        }
        o3e_buf_addc(&b, '}');
    }
    o3e_buf_adds(&b, "]}");
    esp_err_t e = b.oom ? send_err(r, 500, "out of memory")
                        : send_json(r, b.buf);
    o3e_buf_free(&b);
    return e;
}

static esp_err_t h_read(httpd_req_t *r)
{
    /* Wider than query_u16()'s buffer: a batch of READ_MAX_BATCH DIDs is
     * about 120 characters on its own. */
    char q[256], ecu_s[16], did_s[200];
    uint16_t ecu = 0, did = 0;
    if (httpd_req_get_url_query_str(r, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "ecu", ecu_s, sizeof(ecu_s)) != ESP_OK ||
        httpd_query_key_value(q, "did", did_s, sizeof(did_s)) != ESP_OK) {
        return send_err(r, 400, "ecu and did parameters are required");
    }
    ecu = (uint16_t)strtol(ecu_s, NULL, 0);
    if (strchr(did_s, ',')) {
        return read_batch(r, ecu, did_s);
    }
    did = (uint16_t)strtol(did_s, NULL, 0);
    char err[160] = "";
    char *json = poller_read_now(ecu, did, err, sizeof(err));
    if (!json) {
        return send_err(r, 400, err);
    }
    o3e_buf_t b;
    o3e_buf_init(&b);
    o3e_buf_adds(&b, "{\"value\": ");
    o3e_buf_adds(&b, json);
    o3e_buf_addc(&b, '}');
    free(json);
    esp_err_t e = send_json(r, b.buf ? b.buf : "{}");
    o3e_buf_free(&b);
    return e;
}

/* Hold the grid setpoint. The caps live in grid_hold.c, not here: a limit
 * that only the web interface enforces is not a limit. */
/* Switch a relay output: {"gpio": 1, "on": true}. The number is the GPIO as
 * printed on the board and in the settings, not an index. */
static esp_err_t h_output(httpd_req_t *r)
{
    char *body = read_body(r);
    if (!body) {
        return ESP_OK;
    }
    cJSON *j = cJSON_Parse(body);
    free(body);
    if (!j) {
        return send_err(r, 400, "not valid JSON");
    }
    const cJSON *jg = cJSON_GetObjectItem(j, "gpio");
    const cJSON *jo = cJSON_GetObjectItem(j, "on");
    if (!cJSON_IsNumber(jg) || !cJSON_IsBool(jo)) {
        cJSON_Delete(j);
        return send_err(r, 400, "gpio (number) and on (bool) are required");
    }
    int gpio = (int)jg->valuedouble;
    bool on = cJSON_IsTrue(jo);
    cJSON_Delete(j);
    for (int i = 0; i < CONTACT_COUNT; i++) {
        if (CONTACT_PINS[i] == gpio) {
            if (!contact_output_set(i, on)) {
                return send_err(r, 400, "that pin is not an enabled output");
            }
            return send_json(r, "{\"ok\": true}");
        }
    }
    return send_err(r, 400, "no such pin");
}

static esp_err_t h_grid(httpd_req_t *r)
{
    char *body = read_body(r);
    if (!body) {
        return ESP_OK;
    }
    cJSON *j = cJSON_Parse(body);
    free(body);
    if (!j) {
        return send_err(r, 400, "not valid JSON");
    }
    if (sel_bool(j, "stop", false)) {
        cJSON_Delete(j);
        grid_hold_stop();
        return send_json(r, "{\"ok\": true}");
    }
    /* The storage's own limits ride on the same endpoint: same target, same
       deadline, same way of ending. */
    const cJSON *jsm = cJSON_GetObjectItem(j, "storage");
    if (cJSON_IsString(jsm)) {
        storage_mode_t mode;
        if (!storage_mode_parse(jsm->valuestring, &mode)) {
            cJSON_Delete(j);
            return send_err(r, 400, "unknown storage mode");
        }
        uint16_t secu = sel_u16(j, "ecu", 0);
        uint32_t ssec = sel_u32(j, "seconds", 0);
        cJSON_Delete(j);
        char serr[128] = "";
        if (!storage_hold_start(secu, mode, ssec ? ssec : 900, serr, sizeof(serr))) {
            return send_err(r, 400, serr[0] ? serr : "cannot set the storage mode");
        }
        return send_json(r, "{\"ok\": true}");
    }

    /* {"charge": 2000, "ecu": ..., "seconds": ...}: power into the storage,
     * the grid setpoint follows (hold.h, CHARGE_DID_GRID). */
    const cJSON *jc = cJSON_GetObjectItem(j, "charge");
    const cJSON *jw = cJSON_GetObjectItem(j, "watts");
    if (!cJSON_IsNumber(jw) && !cJSON_IsNumber(jc)) {
        cJSON_Delete(j);
        return send_err(r, 400, "watts or charge is required");
    }
    uint16_t ecu = sel_u16(j, "ecu", 0);
    bool charge = cJSON_IsNumber(jc);
    double wd = charge ? jc->valuedouble : jw->valuedouble;
    if (charge && wd < 0) {
        wd = -wd;
    }
    int16_t watts = (int16_t)wd;
    uint32_t seconds = sel_u32(j, "seconds", 0);
    cJSON_Delete(j);
    if (!ecu) {
        return send_err(r, 400, "ecu is required");
    }

    char err[128] = "";
    bool started = charge
        ? charge_hold_start(ecu, (uint16_t)watts, seconds, err, sizeof(err))
        : grid_hold_start(ecu, watts, seconds, err, sizeof(err));
    if (!started) {
        return send_err(r, 400, err[0] ? err : "cannot start the hold");
    }
    /* Remember what was asked for, so the Home Assistant switch and this form
     * mean the same thing. Stored positive: the sign belongs to the datapoint,
     * not to the operator. */
    sys_cfg_t sys;
    sys_cfg_get(&sys);
    sys.grid_ecu = ecu;
    sys.grid_watts = (uint16_t)(watts < 0 ? -watts : watts);
    sys.grid_minutes = (uint16_t)((seconds + 59) / 60);
    sys_cfg_set(&sys);
    hold_publish();
    return send_json(r, "{\"ok\": true}");
}

static esp_err_t h_write(httpd_req_t *r)
{
    char *body = read_body(r);
    if (!body) {
        return ESP_OK;
    }
    cJSON *j = cJSON_Parse(body);
    free(body);
    if (!j) {
        return send_err(r, 400, "not valid JSON");
    }
    const cJSON *jecu = cJSON_GetObjectItem(j, "ecu");
    const cJSON *jdid = cJSON_GetObjectItem(j, "did");
    const cJSON *jval = cJSON_GetObjectItem(j, "value");
    if (!cJSON_IsNumber(jecu) || !cJSON_IsNumber(jdid) || !jval) {
        cJSON_Delete(j);
        return send_err(r, 400, "ecu, did and value are required");
    }
    char *value = cJSON_PrintUnformatted(jval);
    uint16_t ecu = (uint16_t)jecu->valuedouble;
    uint16_t did = (uint16_t)jdid->valuedouble;
    /* Read before the tree goes: everything below outlives it. Only the web
       interface may force, and only when the request asks -- a person ticking
       a labelled box is a decision, an automation sending the same JSON every
       minute is not. */
    bool force = sel_bool(j, "force", false);
    cJSON_Delete(j);

    char err[192] = "";
    bool ok = value && poller_write_now(ecu, did, value, force, err, sizeof(err));
    free(value);
    if (!ok) {
        return send_err(r, 400, err[0] ? err : "write failed");
    }
    return send_json(r, "{\"ok\": true}");
}

/* ------------------------------------------------------------------ */
/* raw read / write                                                     */
/*
 * The counterparts to h_read()/h_write() above that skip the open3e codec
 * entirely -- see docs/raw-gateway-api.md. Deliberately calling can_read_did()
 * /can_write_did() directly rather than going through poller_read_now()/
 * poller_write_now(): those also enforce "DID known to our database" and
 * "marked rw in our database", which is exactly the coupling a caller with
 * its own datapoint definitions (e.g. ioBroker.e3oncan) needs to not have.
 */

#define RAWREAD_MAX_BATCH 10

/* How long a raw read waits for the ECU's first frame. The local poller uses
 * UDS_P2_MS (1 s); an external client gets more by default, and may ask for
 * its own via `timeout=<ms>`. ioBroker.e3oncan waits 7.5 s for a UDS answer
 * on its own CAN interface, and the HMU of a busy installation does take more
 * than a second now and then. Answering "no response" after one second where
 * a Raspberry Pi would have waited on turned a slow answer into a lost value
 * (ioBroker.e3oncan #262). The ceiling stays below e3oncan's own deadline so
 * the HTTP request is answered before the client gives up on it; the floor
 * keeps a scan from making the ECU look empty. One rawread call from e3oncan
 * carries one DID, so even the ceiling holds the bus for a bounded time. */
#define RAWREAD_P2_MS      2500
#define RAWREAD_P2_MIN_MS   200
#define RAWREAD_P2_MAX_MS  7000

static uint32_t rawread_timeout(httpd_req_t *r)
{
    char t[16];
    if (!query_str(r, "timeout", t, sizeof(t))) {
        return RAWREAD_P2_MS;
    }
    long ms = strtol(t, NULL, 10);
    if (ms < RAWREAD_P2_MIN_MS) {
        return RAWREAD_P2_MIN_MS;
    }
    if (ms > RAWREAD_P2_MAX_MS) {
        return RAWREAD_P2_MAX_MS;
    }
    return (uint32_t)ms;
}

static esp_err_t h_rawread(httpd_req_t *r)
{
    char ecu_str[16], did_str[128];
    if (!query_str(r, "ecu", ecu_str, sizeof(ecu_str)) ||
        !query_str(r, "did", did_str, sizeof(did_str))) {
        return send_err(r, 400, "ecu and did parameters are required");
    }
    uint16_t ecu = (uint16_t)strtol(ecu_str, NULL, 0);
    uint32_t p2_ms = rawread_timeout(r);

    uint8_t *buf = malloc(ISOTP_MAX_PAYLOAD);
    if (!buf) {
        return send_err(r, 500, "out of memory");
    }

    o3e_buf_t b;
    o3e_buf_init(&b);
    char t[32];
    snprintf(t, sizeof(t), "0x%03x", ecu);
    o3e_buf_adds(&b, "{\"ecu\": ");
    o3e_buf_add_json_str(&b, t);
    o3e_buf_adds(&b, ", \"results\": [");

    int count = 0;
    char *save = NULL;
    for (char *tok = strtok_r(did_str, ",", &save); tok && count < RAWREAD_MAX_BATCH;
         tok = strtok_r(NULL, ",", &save), count++) {
        uint16_t did = (uint16_t)strtol(tok, NULL, 0);
        size_t n = 0;
        uds_result_t res = can_read_did(ecu, did, buf, ISOTP_MAX_PAYLOAD, &n, p2_ms);
        s_rawread_reads++;
        if (res.err == UDS_ERR_TIMEOUT) {
            s_rawread_no_response++;
        } else if (res.err != UDS_OK) {
            s_rawread_errors++;
        }

        snprintf(t, sizeof(t), "%u", did);
        o3e_buf_adds(&b, count ? ", {\"did\": " : "{\"did\": ");
        o3e_buf_adds(&b, t);
        if (res.err == UDS_OK) {
            o3e_buf_adds(&b, ", \"data\": \"");
            for (size_t i = 0; i < n; i++) {
                char hx[3];
                snprintf(hx, sizeof(hx), "%02x", buf[i]);
                o3e_buf_adds(&b, hx);
            }
            snprintf(t, sizeof(t), "\", \"len\": %u}", (unsigned)n);
            o3e_buf_adds(&b, t);
        } else {
            o3e_buf_adds(&b, ", \"error\": ");
            o3e_buf_add_json_str(&b, uds_strerror(res));
            o3e_buf_addc(&b, '}');
        }
    }
    free(buf);
    o3e_buf_adds(&b, "]}");

    esp_err_t e = send_json(r, b.buf ? b.buf : "{}");
    o3e_buf_free(&b);
    return e;
}

static esp_err_t h_rawwrite(httpd_req_t *r)
{
    sys_cfg_t sys;
    sys_cfg_get(&sys);
    if (!sys.raw_write_enabled) {
        return send_err(r, 403, "raw writing is disabled in the system settings");
    }

    char *body = read_body(r);
    if (!body) {
        return ESP_OK;
    }
    cJSON *j = cJSON_Parse(body);
    free(body);
    if (!j) {
        return send_err(r, 400, "not valid JSON");
    }
    const cJSON *jecu = cJSON_GetObjectItem(j, "ecu");
    const cJSON *jdid = cJSON_GetObjectItem(j, "did");
    const cJSON *jsvc = cJSON_GetObjectItem(j, "svc");
    const cJSON *jdata = cJSON_GetObjectItem(j, "data");
    if ((!cJSON_IsNumber(jecu) && !cJSON_IsString(jecu)) || !cJSON_IsNumber(jdid) ||
        !cJSON_IsString(jsvc) || !cJSON_IsString(jdata)) {
        cJSON_Delete(j);
        return send_err(r, 400, "ecu, did, svc and data are required");
    }
    /* Service 0x77 is deliberately not implemented -- see uds.h. */
    if (strcasecmp(jsvc->valuestring, "0x2E") != 0) {
        cJSON_Delete(j);
        return send_err(r, 400, "svc must be \"0x2E\" (0x77 is not supported yet)");
    }
    uint16_t ecu = cJSON_IsNumber(jecu) ? (uint16_t)jecu->valuedouble
                                        : (uint16_t)strtol(jecu->valuestring, NULL, 0);
    uint16_t did = (uint16_t)jdid->valuedouble;

    uint8_t payload[UDS_MAX_WRITE];
    size_t len = 0;
    bool parsed = hex_to_bytes(jdata->valuestring, payload, sizeof(payload), &len);
    cJSON_Delete(j);
    if (!parsed) {
        return send_err(r, 400, "data must be an even-length hex string");
    }

    uds_result_t res = can_write_did(ecu, did, payload, len, RAWREAD_P2_MS);
    s_rawwrite_writes++;
    if (res.err != UDS_OK) {
        s_rawwrite_errors++;
        return send_err(r, 400, uds_strerror(res));
    }
    ESP_LOGI(TAG, "raw wrote 0x%03X.%u (%u bytes)", ecu, did, (unsigned)len);
    return send_json(r, "{\"ok\": true}");
}

/* ------------------------------------------------------------------ */
/* CAN trace                                                             */

static esp_err_t h_trace_ctl(httpd_req_t *r)
{
    char *body = read_body(r);
    cJSON *j = body ? cJSON_Parse(body) : NULL;
    free(body);

    const char *action = j ? sel_str(j, "action") : NULL;
    uint32_t frames = j ? sel_u32(j, "frames", CANTRACE_DEFAULT_FRAMES) : CANTRACE_DEFAULT_FRAMES;
    uint16_t lo = j ? sel_u16(j, "idLow", 0) : 0;
    uint16_t hi = j ? sel_u16(j, "idHigh", 0x7FF) : 0x7FF;
    bool start = action && strcmp(action, "start") == 0;
    const char *trig = j ? sel_str(j, "trigger") : NULL;
    cantrace_trigger_t tmode = CANTRACE_TRIG_NONE;
    if (trig && strcmp(trig, "write") == 0) {
        tmode = CANTRACE_TRIG_WRITE;
    } else if (trig && strcmp(trig, "novel") == 0) {
        tmode = CANTRACE_TRIG_NOVEL;
    } else if (trig && strcmp(trig, "control") == 0) {
        tmode = CANTRACE_TRIG_CONTROL;
    }
    uint32_t post = j ? sel_u32(j, "postFrames", 0) : 0;
    uint32_t learn = j ? sel_u32(j, "learnS", 300) : 300;
    bool skip_own = j ? sel_bool(j, "excludeOwn", true) : true;
    cJSON_Delete(j);

    if (start) {
        if (!cantrace_start(frames, lo, hi, tmode, post, learn, skip_own)) {
            return send_err(r, 500, "not enough memory for the requested ring size");
        }
    } else {
        cantrace_stop();
    }
    return send_json(r, "{\"ok\": true}");
}

static esp_err_t h_trace_status(httpd_req_t *r)
{
    cantrace_stats_t st;
    cantrace_stats(&st);

    char t[512];
    int o = snprintf(t, sizeof(t),
             "{\"running\": %s, \"captured\": %u, \"stored\": %u, "
             "\"capacity\": %u, \"dropped\": %u, \"elapsedMs\": %u, "
             "\"idLow\": %u, \"idHigh\": %u, \"trigger\": \"%s\", "
             "\"triggered\": %s, \"postRemaining\": %u",
             st.running ? "true" : "false", (unsigned)st.captured,
             (unsigned)st.stored, (unsigned)st.capacity, (unsigned)st.dropped,
             (unsigned)st.elapsed_ms, st.filter_lo, st.filter_hi,
             st.trigger == CANTRACE_TRIG_WRITE ? "write"
             : st.trigger == CANTRACE_TRIG_NOVEL ? "novel"
             : st.trigger == CANTRACE_TRIG_CONTROL ? "control" : "none",
             st.triggered ? "true" : "false", (unsigned)st.post_remaining);
    uint32_t learn_left = 0;
    bool learning = cantrace_learning(&learn_left);
    o += snprintf(t + o, sizeof(t) - o,
                  ", \"learning\": %s, \"learnLeftS\": %u, "
                  "\"excludeOwn\": %s, \"skippedOwn\": %u",
                  learning ? "true" : "false", (unsigned)learn_left,
                  st.exclude_own ? "true" : "false", (unsigned)st.skipped_own);
    if (st.event.fired) {
        o += snprintf(t + o, sizeof(t) - o,
                      ", \"event\": {\"kind\": \"%s\", \"us\": %u, \"canId\": %u, "
                      "\"did\": %u, \"byte\": %u, \"was\": %u, \"now\": %u, \"data\": \"",
                      st.event.kind == CANTRACE_EV_NEW_ID ? "newId"
                      : st.event.kind == CANTRACE_EV_BYTE_CHANGE ? "byteChange" : "write",
                      (unsigned)st.event.us, st.event.can_id, st.event.did,
                      st.event.byte_index, st.event.was, st.event.now);
        for (uint8_t i = 0; i < st.event.dlc && o < (int)sizeof(t) - 4; i++) {
            o += snprintf(t + o, sizeof(t) - o, "%02X", st.event.data[i]);
        }
        o += snprintf(t + o, sizeof(t) - o, "\"}");
    }
    snprintf(t + o, sizeof(t) - o, "}");
    return send_json(r, t);
}

/* Frames as JSON, for the live view. `from` continues a previous read. */
static esp_err_t h_trace_frames(httpd_req_t *r)
{
    uint16_t from = 0, want = 200;
    query_u16(r, "from", &from);
    query_u16(r, "count", &want);
    if (want > 500) {
        want = 500;
    }

    cantrace_frame_t *buf = malloc(sizeof(*buf) * want);
    if (!buf) {
        return send_err(r, 500, "out of memory");
    }
    size_t n = cantrace_read(from, buf, want);

    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    send_chunk_str(r, "[");
    for (size_t i = 0; i < n; i++) {
        char t[96];
        int o = snprintf(t, sizeof(t), "%s[%u,%u,%u,\"", i ? "," : "",
                         (unsigned)buf[i].us, buf[i].id,
                         (buf[i].flags & CANTRACE_FLAG_TX) ? 1 : 0);
        for (uint8_t k = 0; k < buf[i].dlc; k++) {
            o += snprintf(t + o, sizeof(t) - o, "%02X", buf[i].data[k]);
        }
        o += snprintf(t + o, sizeof(t) - o, "\"]");
        httpd_resp_send_chunk(r, t, o);
    }
    send_chunk_str(r, "]");
    free(buf);
    return httpd_resp_send_chunk(r, NULL, 0);
}

/* The per-identifier map: which identifiers this bus carries, how busy each
 * is, and which payload bytes actually vary. Worth reading before hunting for
 * anything specific. */
static esp_err_t h_trace_ids(httpd_req_t *r)
{
    cantrace_id_stat_t *ids = malloc(sizeof(*ids) * CANTRACE_MAX_IDS);
    if (!ids) {
        return send_err(r, 500, "out of memory");
    }
    size_t n = cantrace_ids(ids, CANTRACE_MAX_IDS);

    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    send_chunk_str(r, "[");
    for (size_t i = 0; i < n; i++) {
        char t[200];
        int o = snprintf(t, sizeof(t),
                         "%s{\"id\": %u, \"count\": %u, \"varying\": %u, "
                         "\"firstUs\": %u, \"lastUs\": %u, \"last\": \"",
                         i ? "," : "", ids[i].id, (unsigned)ids[i].count,
                         ids[i].varying, (unsigned)ids[i].first_us,
                         (unsigned)ids[i].last_us);
        for (uint8_t k = 0; k < ids[i].dlc; k++) {
            o += snprintf(t + o, sizeof(t) - o, "%02X", ids[i].last[k]);
        }
        o += snprintf(t + o, sizeof(t) - o, "\"}");
        httpd_resp_send_chunk(r, t, o);
    }
    send_chunk_str(r, "]");
    free(ids);
    return httpd_resp_send_chunk(r, NULL, 0);
}

/* candump log format, as `candump -l` writes it and canplayer, open3e's
 * candump2msgbus.py and Wireshark all read:
 *   (1699999999.123456) can0 680#2201000000000000
 * Downloading rather than viewing means the analysis can continue in whatever
 * tool is already set up for it. */
static esp_err_t h_trace_dump(httpd_req_t *r)
{
    httpd_resp_set_type(r, "text/plain");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    httpd_resp_set_hdr(r, "Content-Disposition",
                       "attachment; filename=\"open3e-can.log\"");

    cantrace_frame_t chunk[64];
    size_t from = 0, n;
    while ((n = cantrace_read(from, chunk, 64)) > 0) {
        for (size_t i = 0; i < n; i++) {
            char line[96];
            int o = snprintf(line, sizeof(line), "(%u.%06u) can0 %03X#",
                             (unsigned)(chunk[i].us / 1000000),
                             (unsigned)(chunk[i].us % 1000000), chunk[i].id);
            for (uint8_t k = 0; k < chunk[i].dlc; k++) {
                o += snprintf(line + o, sizeof(line) - o, "%02X", chunk[i].data[k]);
            }
            o += snprintf(line + o, sizeof(line) - o, "\n");
            if (httpd_resp_send_chunk(r, line, o) != ESP_OK) {
                return ESP_FAIL;
            }
        }
        from += n;
    }
    return httpd_resp_send_chunk(r, NULL, 0);
}

/* ------------------------------------------------------------------ */
/* Backup and restore                                                    */

/* Stream a file's contents into the response, or `dflt` when it is missing. */
static void copy_str(const cJSON *o, const char *key, char *dst, size_t dst_sz);

static bool stream_file_inline(httpd_req_t *r, const char *path, const char *dflt)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return httpd_resp_send_chunk(r, dflt, strlen(dflt)) == ESP_OK;
    }
    char chunk[512];
    size_t n;
    bool ok = true;
    while (ok && (n = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        ok = httpd_resp_send_chunk(r, chunk, n) == ESP_OK;
    }
    fclose(f);
    return ok;
}

/* Everything needed to put a replacement device into the same state.
 *
 * Credentials are included: a backup that cannot restore the Wi-Fi password
 * leaves the device unreachable after a restore, which defeats the point. The
 * UI says so plainly next to the download.
 *
 * The scan result is optional because it is the bulky part -- hundreds of
 * kilobytes -- but also the expensive one to recreate, so it defaults to
 * included. Both files are streamed rather than assembled in memory. */
static void copy_str(const cJSON *o, const char *key, char *dst, size_t dst_sz);
static void contacts_to_json(o3e_buf_t *b, const sys_cfg_t *sys);
static void contacts_from_json(const cJSON *arr, sys_cfg_t *sys);
static void knx_to_json(o3e_buf_t *b, const sys_cfg_t *sys);
static void knx_from_json(const cJSON *o, sys_cfg_t *sys);

static esp_err_t h_export(httpd_req_t *r)
{
    uint16_t with_scan = 1;
    query_u16(r, "scan", &with_scan);

    wifi_cfg_t wifi;
    mqtt_cfg_t mq;
    sys_cfg_t sys;
    wg_cfg_t wg;
    auth_cfg_t auth;
    wifi_cfg_get(&wifi);
    mqtt_cfg_get(&mq);
    sys_cfg_get(&sys);
    wg_cfg_get(&wg);
    web_auth_get_config(&auth);

    char hash_hex[CFG_AUTH_HASH_LEN * 2 + 1];
    char salt_hex[CFG_AUTH_SALT_LEN * 2 + 1];
    web_auth_export_hash(&auth, hash_hex, sizeof(hash_hex),
                         salt_hex, sizeof(salt_hex));

    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    httpd_resp_set_hdr(r, "Content-Disposition",
                       "attachment; filename=\"open3e-settings.json\"");

    o3e_buf_t b;
    o3e_buf_init(&b);
    char t[128];

    const esp_app_desc_t *app = esp_app_get_description();
    o3e_buf_adds(&b, "{\"format\": 1, \"firmware\": ");
    o3e_buf_add_json_str(&b, app->version);
    o3e_buf_adds(&b, ", \"dbVersion\": ");
    o3e_buf_add_json_str(&b, o3e_db_version());

    o3e_buf_adds(&b, ", \"wifi\": {\"ssid\": ");
    o3e_buf_add_json_str(&b, wifi.ssid);
    o3e_buf_adds(&b, ", \"pass\": ");
    o3e_buf_add_json_str(&b, wifi.pass);
    o3e_buf_adds(&b, ", \"hostname\": ");
    o3e_buf_add_json_str(&b, wifi.hostname);
    o3e_buf_adds(&b, ", \"apPass\": ");
    o3e_buf_add_json_str(&b, wifi.ap_pass);

    o3e_buf_adds(&b, "}, \"mqtt\": {\"enabled\": ");
    o3e_buf_adds(&b, mq.enabled ? "true" : "false");
    o3e_buf_adds(&b, ", \"host\": ");
    o3e_buf_add_json_str(&b, mq.host);
    snprintf(t, sizeof(t), ", \"port\": %u, \"user\": ", mq.port);
    o3e_buf_adds(&b, t);
    o3e_buf_add_json_str(&b, mq.user);
    o3e_buf_adds(&b, ", \"pass\": ");
    o3e_buf_add_json_str(&b, mq.pass);
    o3e_buf_adds(&b, ", \"baseTopic\": ");
    o3e_buf_add_json_str(&b, mq.base_topic);
    o3e_buf_adds(&b, ", \"format\": ");
    o3e_buf_add_json_str(&b, mq.format);
    o3e_buf_adds(&b, ", \"cmndTopic\": ");
    o3e_buf_add_json_str(&b, mq.cmnd_topic);
    o3e_buf_adds(&b, ", \"haDiscovery\": ");
    o3e_buf_adds(&b, mq.ha_discovery ? "true" : "false");
    o3e_buf_adds(&b, ", \"haPerEcu\": ");
    o3e_buf_adds(&b, mq.ha_per_ecu ? "true" : "false");
    o3e_buf_adds(&b, ", \"haPrefix\": ");
    o3e_buf_add_json_str(&b, mq.ha_prefix);

    o3e_buf_adds(&b, "}, \"wireguard\": {\"enabled\": ");
    o3e_buf_adds(&b, wg.enabled ? "true" : "false");
    o3e_buf_adds(&b, ", \"endpoint\": ");
    o3e_buf_add_json_str(&b, wg.endpoint);
    snprintf(t, sizeof(t), ", \"port\": %u, \"address\": ", wg.port);
    o3e_buf_adds(&b, t);
    o3e_buf_add_json_str(&b, wg.address);
    o3e_buf_adds(&b, ", \"netmask\": ");
    o3e_buf_add_json_str(&b, wg.netmask);
    snprintf(t, sizeof(t), ", \"keepalive\": %u, \"privateKey\": ", wg.keepalive);
    o3e_buf_adds(&b, t);
    o3e_buf_add_json_str(&b, wg.private_key);
    o3e_buf_adds(&b, ", \"publicKey\": ");
    o3e_buf_add_json_str(&b, wg.public_key);
    o3e_buf_adds(&b, ", \"presharedKey\": ");
    o3e_buf_add_json_str(&b, wg.preshared_key);
    o3e_buf_adds(&b, ", \"defaultRoute\": ");
    o3e_buf_adds(&b, wg.default_route ? "true" : "false");

    o3e_buf_adds(&b, "}, \"system\": {\"writeEnabled\": ");
    o3e_buf_adds(&b, sys.write_enabled ? "true" : "false");
    o3e_buf_adds(&b, ", \"rawWriteEnabled\": ");
    o3e_buf_adds(&b, sys.raw_write_enabled ? "true" : "false");
    o3e_buf_adds(&b, ", \"em380Enabled\": ");
    o3e_buf_adds(&b, sys.em380_enabled ? "true" : "false");
    o3e_buf_adds(&b, ", \"busGuard\": ");
    o3e_buf_adds(&b, sys.bus_guard_off ? "false" : "true");
    o3e_buf_adds(&b, ", \"collectEnabled\": ");
    o3e_buf_adds(&b, sys.collect_enabled ? "true" : "false");
    o3e_buf_adds(&b, ", \"collectCanIds\": ");
    o3e_buf_add_json_str(&b, sys.collect_canids);
    o3e_buf_adds(&b, ", \"rawCanIds\": ");
    o3e_buf_add_json_str(&b, sys.raw_canids);
    snprintf(t, sizeof(t), ", \"canSamplePoint\": %u, \"canSjw\": %u",
             sys.can_sample_permill, sys.can_sjw);
    o3e_buf_adds(&b, t);
    o3e_buf_adds(&b, ", \"tz\": ");
    o3e_buf_add_json_str(&b, sys.tz);
    o3e_buf_adds(&b, ", \"contacts\": ");
    contacts_to_json(&b, &sys);
    o3e_buf_adds(&b, ", \"knx\": ");
    knx_to_json(&b, &sys);
    o3e_buf_adds(&b, "}, \"security\": {\"authEnabled\": ");
    o3e_buf_adds(&b, auth.enabled ? "true" : "false");
    o3e_buf_adds(&b, ", \"apiProtected\": ");
    o3e_buf_adds(&b, auth.api_protected ? "true" : "false");
    o3e_buf_adds(&b, ", \"user\": ");
    o3e_buf_add_json_str(&b, auth.user);
    o3e_buf_adds(&b, ", \"passHash\": ");
    o3e_buf_add_json_str(&b, hash_hex);
    o3e_buf_adds(&b, ", \"salt\": ");
    o3e_buf_add_json_str(&b, salt_hex);
    o3e_buf_adds(&b, ", \"https\": ");
    o3e_buf_adds(&b, sys.https_enabled ? "true" : "false");
    o3e_buf_adds(&b, "}, \"points\": ");

    if (b.oom || !b.buf ||
        httpd_resp_send_chunk(r, b.buf, b.len) != ESP_OK) {
        o3e_buf_free(&b);
        return ESP_FAIL;
    }
    o3e_buf_free(&b);

    if (!stream_file_inline(r, CFG_POINTS_PATH, "[]")) {
        return ESP_FAIL;
    }
    if (with_scan) {
        send_chunk_str(r, ", \"scan\": ");
        if (!stream_file_inline(r, CFG_SYSTEM_PATH, "null")) {
            return ESP_FAIL;
        }
        /* The probe belongs to the scan: both describe this plant. */
        send_chunk_str(r, ", \"plant\": ");
        if (!stream_file_inline(r, CFG_PLANT_PATH, "null")) {
            return ESP_FAIL;
        }
    }
    send_chunk_str(r, "}");
    esp_err_t sent = httpd_resp_send_chunk(r, NULL, 0);
    if (sent == ESP_OK) {
        /* Only a backup that went out in full unlocks the update. */
        update_note_backup();
    }
    return sent;
}

/* Restore. The body can be several hundred kilobytes, so it goes to a file
 * first and is parsed from there rather than held twice in memory. */
#define IMPORT_MAX (1024 * 1024)
#define IMPORT_TMP CFG_MOUNT "/import.json"

static bool import_apply(const cJSON *root, char *err, size_t err_sz);

static esp_err_t h_import(httpd_req_t *r)
{
    if (r->content_len <= 0 || r->content_len > IMPORT_MAX) {
        return send_err(r, 400, "backup file missing or too large");
    }

    FILE *f = fopen(IMPORT_TMP, "wb");
    if (!f) {
        return send_err(r, 500, "cannot buffer the upload");
    }
    char chunk[1024];
    int received = 0;
    int timeouts = 0;
    while (received < r->content_len) {
        int n = httpd_req_recv(r, chunk, sizeof(chunk));
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts >= 3) {
                fclose(f);
                remove(IMPORT_TMP);
                return send_err(r, 408, "the upload stalled");
            }
            continue;
        }
        timeouts = 0;
        if (n <= 0 || fwrite(chunk, 1, (size_t)n, f) != (size_t)n) {
            fclose(f);
            remove(IMPORT_TMP);
            return send_err(r, 400, "the upload was interrupted");
        }
        received += n;
    }
    fclose(f);

    char *raw = app_config_read_file(IMPORT_TMP);
    remove(IMPORT_TMP);
    cJSON *root = raw ? cJSON_Parse(raw) : NULL;
    free(raw);
    if (!root) {
        ESP_LOGE(TAG, "could not parse the backup (%u bytes); "
                 "heap: %u KiB internal, %u KiB PSRAM",
                 (unsigned)received,
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
        return send_err(r, 400,
                        "the backup could not be read - not valid JSON, or too "
                        "little memory to parse it");
    }

    char err[192] = "";
    bool ok = import_apply(root, err, sizeof(err));
    cJSON_Delete(root);
    if (!ok) {
        return send_err(r, 400, err);
    }

    send_json(r, "{\"ok\": true, \"restarting\": true}");

    restart_soon(800);
    return ESP_OK;
}

static bool write_section(const cJSON *node, const char *path)
{
    char *text = cJSON_PrintUnformatted(node);
    if (!text) {
        return false;
    }
    bool ok = app_config_write_file(path, text, strlen(text));
    free(text);
    return ok;
}

static bool import_apply(const cJSON *root, char *err, size_t err_sz)
{
    const cJSON *fmt = cJSON_GetObjectItem(root, "format");
    if (!cJSON_IsNumber(fmt) || (int)fmt->valuedouble != 1) {
        snprintf(err, err_sz, "unknown backup format");
        return false;
    }

    const cJSON *jw = cJSON_GetObjectItem(root, "wifi");
    if (cJSON_IsObject(jw)) {
        wifi_cfg_t w;
        wifi_cfg_get(&w);
        copy_str(jw, "ssid", w.ssid, sizeof(w.ssid));
        copy_str(jw, "pass", w.pass, sizeof(w.pass));
        copy_str(jw, "hostname", w.hostname, sizeof(w.hostname));
        copy_str(jw, "apPass", w.ap_pass, sizeof(w.ap_pass));
        wifi_cfg_set(&w);
    }

    const cJSON *jm = cJSON_GetObjectItem(root, "mqtt");
    if (cJSON_IsObject(jm)) {
        mqtt_cfg_t m;
        mqtt_cfg_get(&m);
        const cJSON *v;
        if (cJSON_IsBool(v = cJSON_GetObjectItem(jm, "enabled"))) {
            m.enabled = cJSON_IsTrue(v);
        }
        if (cJSON_IsNumber(v = cJSON_GetObjectItem(jm, "port"))) {
            m.port = (uint16_t)v->valuedouble;
        }
        if (cJSON_IsBool(v = cJSON_GetObjectItem(jm, "haDiscovery"))) {
            m.ha_discovery = cJSON_IsTrue(v);
        }
        if (cJSON_IsBool(v = cJSON_GetObjectItem(jm, "haPerEcu"))) {
            m.ha_per_ecu = cJSON_IsTrue(v);
        }
        copy_str(jm, "host", m.host, sizeof(m.host));
        copy_str(jm, "user", m.user, sizeof(m.user));
        copy_str(jm, "pass", m.pass, sizeof(m.pass));
        copy_str(jm, "baseTopic", m.base_topic, sizeof(m.base_topic));
        copy_str(jm, "format", m.format, sizeof(m.format));
        copy_str(jm, "cmndTopic", m.cmnd_topic, sizeof(m.cmnd_topic));
        copy_str(jm, "haPrefix", m.ha_prefix, sizeof(m.ha_prefix));
        mqtt_cfg_set(&m);
    }

    const cJSON *jwg = cJSON_GetObjectItem(root, "wireguard");
    if (cJSON_IsObject(jwg)) {
        wg_cfg_t w;
        wg_cfg_get(&w);
        const cJSON *v;
        if (cJSON_IsBool(v = cJSON_GetObjectItem(jwg, "enabled"))) {
            w.enabled = cJSON_IsTrue(v);
        }
        if (cJSON_IsNumber(v = cJSON_GetObjectItem(jwg, "port"))) {
            w.port = (uint16_t)v->valuedouble;
        }
        if (cJSON_IsNumber(v = cJSON_GetObjectItem(jwg, "keepalive"))) {
            w.keepalive = (uint16_t)v->valuedouble;
        }
        if (cJSON_IsBool(v = cJSON_GetObjectItem(jwg, "defaultRoute"))) {
            w.default_route = cJSON_IsTrue(v);
        }
        copy_str(jwg, "endpoint", w.endpoint, sizeof(w.endpoint));
        copy_str(jwg, "address", w.address, sizeof(w.address));
        copy_str(jwg, "netmask", w.netmask, sizeof(w.netmask));
        copy_str(jwg, "privateKey", w.private_key, sizeof(w.private_key));
        copy_str(jwg, "publicKey", w.public_key, sizeof(w.public_key));
        copy_str(jwg, "presharedKey", w.preshared_key, sizeof(w.preshared_key));
        wg_cfg_set(&w);
    }

    const cJSON *js = cJSON_GetObjectItem(root, "system");
    if (cJSON_IsObject(js)) {
        sys_cfg_t sc;
        sys_cfg_get(&sc);
        const cJSON *v;
        if (cJSON_IsBool(v = cJSON_GetObjectItem(js, "writeEnabled"))) {
            sc.write_enabled = cJSON_IsTrue(v);
        }
        if (cJSON_IsBool(v = cJSON_GetObjectItem(js, "rawWriteEnabled"))) {
            sc.raw_write_enabled = cJSON_IsTrue(v);
        }
        if (cJSON_IsBool(v = cJSON_GetObjectItem(js, "em380Enabled"))) {
            sc.em380_enabled = cJSON_IsTrue(v);
        }
        if (cJSON_IsBool(v = cJSON_GetObjectItem(js, "busGuard"))) {
            sc.bus_guard_off = !cJSON_IsTrue(v);
        }
        copy_str(js, "tz", sc.tz, sizeof(sc.tz));
        {
            /* 0 keeps the driver default; anything else is bounded to what
             * makes sense on a CAN bit: sample point 50 to 90 percent, SJW 1 to 4. */
            if (cJSON_IsNumber(v = cJSON_GetObjectItem(js, "canSamplePoint"))) {
                int sp = (int)v->valuedouble;
                if (sp == 0 || (sp >= 500 && sp <= 900)) {
                    sc.can_sample_permill = (uint16_t)sp;
                }
            }
            if (cJSON_IsNumber(v = cJSON_GetObjectItem(js, "canSjw"))) {
                int w = (int)v->valuedouble;
                if (w >= 0 && w <= 4) {
                    sc.can_sjw = (uint8_t)w;
                }
            }
        }
        contacts_from_json(cJSON_GetObjectItem(js, "contacts"), &sc);
        knx_from_json(cJSON_GetObjectItem(js, "knx"), &sc);
        sys_cfg_set(&sc);
        bus_guard_set_enabled(!sc.bus_guard_off);
        contact_start();
        knx_start();
        can_port_set_timing(sc.can_sample_permill, sc.can_sjw);
    }

    const cJSON *jsec = cJSON_GetObjectItem(root, "security");
    if (cJSON_IsObject(jsec)) {
        auth_cfg_t auth;
        auth_cfg_get(&auth);
        const cJSON *v;
        if (cJSON_IsBool(v = cJSON_GetObjectItem(jsec, "authEnabled"))) {
            auth.enabled = cJSON_IsTrue(v);
        }
        if (cJSON_IsBool(v = cJSON_GetObjectItem(jsec, "apiProtected"))) {
            auth.api_protected = cJSON_IsTrue(v);
        }
        if (cJSON_IsString(v = cJSON_GetObjectItem(jsec, "user"))) {
            if (!v->valuestring[0] ||
                strlen(v->valuestring) >= sizeof(auth.user) ||
                strchr(v->valuestring, ':')) {
                snprintf(err, err_sz, "die Sicherung hat einen ungültigen Benutzernamen");
                return false;
            }
            snprintf(auth.user, sizeof(auth.user), "%s", v->valuestring);
        }

        const cJSON *hash = cJSON_GetObjectItem(jsec, "passHash");
        const cJSON *salt = cJSON_GetObjectItem(jsec, "salt");
        if (cJSON_IsString(hash) && cJSON_IsString(salt) &&
            hash->valuestring[0] && salt->valuestring[0]) {
            if (!web_auth_import_hash(&auth, hash->valuestring,
                                      salt->valuestring)) {
                snprintf(err, err_sz, "die gespeicherte Anmeldung ist unvollständig");
                return false;
            }
        } else if (hash || salt) {
            memset(auth.salt, 0, sizeof(auth.salt));
            memset(auth.hash, 0, sizeof(auth.hash));
            auth.have_hash = false;
        }
        if (auth.enabled && !auth.have_hash) {
            snprintf(err, err_sz, "die Sicherung hat eine Anmeldung ohne Passwort");
            return false;
        }
        if (!auth_cfg_set(&auth)) {
            snprintf(err, err_sz, "die Anmeldung konnte nicht gespeichert werden");
            return false;
        }

        sys_cfg_t sc;
        sys_cfg_get(&sc);
        if (cJSON_IsBool(v = cJSON_GetObjectItem(jsec, "https"))) {
            sc.https_enabled = cJSON_IsTrue(v);
            if (!sys_cfg_set(&sc)) {
                snprintf(err, err_sz, "HTTPS konnte nicht gespeichert werden");
                return false;
            }
        }
    }

    const cJSON *jp = cJSON_GetObjectItem(root, "points");
    if (cJSON_IsArray(jp) && !write_section(jp, CFG_POINTS_PATH)) {
        snprintf(err, err_sz, "could not write the datapoint selection");
        return false;
    }
    const cJSON *jsc = cJSON_GetObjectItem(root, "scan");
    if (cJSON_IsObject(jsc) && !write_section(jsc, CFG_SYSTEM_PATH)) {
        snprintf(err, err_sz, "could not write the scan result");
        return false;
    }
    const cJSON *jpl = cJSON_GetObjectItem(root, "plant");
    if (cJSON_IsObject(jpl) && !write_section(jpl, CFG_PLANT_PATH)) {
        snprintf(err, err_sz, "could not write the plant profile");
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* settings                                                             */

static esp_err_t h_settings_get(httpd_req_t *r)
{
    mqtt_cfg_t mq;
    sys_cfg_t sys;
    wifi_cfg_t wifi;
    wg_cfg_t wg;
    mqtt_cfg_get(&mq);
    sys_cfg_get(&sys);
    wifi_cfg_get(&wifi);
    wg_cfg_get(&wg);
    char wg_public[CFG_WG_KEY_MAX] = "";
    wg_link_device_public_key(wg_public, sizeof(wg_public));

    o3e_buf_t b;
    o3e_buf_init(&b);
    char t[64];

    /* Every user-supplied string goes through the JSON escaper: a topic or
     * hostname containing a quote or backslash would otherwise produce a
     * response the browser cannot parse. Passwords are deliberately not
     * returned; the UI shows a placeholder and only sends a value when the
     * user actually types a new one. */
    o3e_buf_adds(&b, "{\"mqtt\": {\"enabled\": ");
    o3e_buf_adds(&b, mq.enabled ? "true" : "false");
    o3e_buf_adds(&b, ", \"host\": ");
    o3e_buf_add_json_str(&b, mq.host);
    snprintf(t, sizeof(t), ", \"port\": %u, \"user\": ", mq.port);
    o3e_buf_adds(&b, t);
    o3e_buf_add_json_str(&b, mq.user);
    o3e_buf_adds(&b, ", \"hasPass\": ");
    o3e_buf_adds(&b, mq.pass[0] ? "true" : "false");
    o3e_buf_adds(&b, ", \"baseTopic\": ");
    o3e_buf_add_json_str(&b, mq.base_topic);
    o3e_buf_adds(&b, ", \"format\": ");
    o3e_buf_add_json_str(&b, mq.format);
    o3e_buf_adds(&b, ", \"cmndTopic\": ");
    o3e_buf_add_json_str(&b, mq.cmnd_topic);
    o3e_buf_adds(&b, ", \"haDiscovery\": ");
    o3e_buf_adds(&b, mq.ha_discovery ? "true" : "false");
    o3e_buf_adds(&b, ", \"haPerEcu\": ");
    o3e_buf_adds(&b, mq.ha_per_ecu ? "true" : "false");
    o3e_buf_adds(&b, ", \"haPrefix\": ");
    o3e_buf_add_json_str(&b, mq.ha_prefix);

    o3e_buf_adds(&b, "}, \"system\": {\"writeEnabled\": ");
    o3e_buf_adds(&b, sys.write_enabled ? "true" : "false");
    o3e_buf_adds(&b, ", \"rawWriteEnabled\": ");
    o3e_buf_adds(&b, sys.raw_write_enabled ? "true" : "false");
    o3e_buf_adds(&b, ", \"em380Enabled\": ");
    o3e_buf_adds(&b, sys.em380_enabled ? "true" : "false");
    o3e_buf_adds(&b, ", \"busGuard\": ");
    o3e_buf_adds(&b, sys.bus_guard_off ? "false" : "true");
    o3e_buf_adds(&b, ", \"collectEnabled\": ");
    o3e_buf_adds(&b, sys.collect_enabled ? "true" : "false");
    o3e_buf_adds(&b, ", \"collectCanIds\": ");
    o3e_buf_add_json_str(&b, sys.collect_canids);
    o3e_buf_adds(&b, ", \"rawCanIds\": ");
    o3e_buf_add_json_str(&b, sys.raw_canids);
    snprintf(t, sizeof(t), ", \"canSamplePoint\": %u, \"canSjw\": %u",
             sys.can_sample_permill, sys.can_sjw);
    o3e_buf_adds(&b, t);
    o3e_buf_adds(&b, ", \"tz\": ");
    o3e_buf_add_json_str(&b, sys.tz);
    o3e_buf_adds(&b, ", \"contacts\": ");
    contacts_to_json(&b, &sys);
    o3e_buf_adds(&b, ", \"knx\": ");
    knx_to_json(&b, &sys);
    o3e_buf_adds(&b, ", \"hostname\": ");
    o3e_buf_add_json_str(&b, wifi.hostname);
    o3e_buf_adds(&b, "}, \"wireguard\": {\"enabled\": ");
    o3e_buf_adds(&b, wg.enabled ? "true" : "false");
    o3e_buf_adds(&b, ", \"endpoint\": ");
    o3e_buf_add_json_str(&b, wg.endpoint);
    snprintf(t, sizeof(t), ", \"port\": %u, \"address\": ", wg.port);
    o3e_buf_adds(&b, t);
    o3e_buf_add_json_str(&b, wg.address);
    o3e_buf_adds(&b, ", \"netmask\": ");
    o3e_buf_add_json_str(&b, wg.netmask);
    snprintf(t, sizeof(t), ", \"keepalive\": %u, \"publicKey\": ", wg.keepalive);
    o3e_buf_adds(&b, t);
    o3e_buf_add_json_str(&b, wg.public_key);
    o3e_buf_adds(&b, ", \"defaultRoute\": ");
    o3e_buf_adds(&b, wg.default_route ? "true" : "false");
    o3e_buf_adds(&b, ", \"devicePublicKey\": ");
    o3e_buf_add_json_str(&b, wg_public);
    o3e_buf_adds(&b, ", \"hasPrivateKey\": ");
    o3e_buf_adds(&b, wg.private_key[0] ? "true" : "false");
    o3e_buf_adds(&b, ", \"hasPresharedKey\": ");
    o3e_buf_adds(&b, wg.preshared_key[0] ? "true" : "false");

    auth_cfg_t auth;
    web_auth_get_config(&auth);
    o3e_buf_adds(&b, "}, \"security\": {\"authEnabled\": ");
    o3e_buf_adds(&b, auth.enabled ? "true" : "false");
    o3e_buf_adds(&b, ", \"apiProtected\": ");
    o3e_buf_adds(&b, auth.api_protected ? "true" : "false");
    o3e_buf_adds(&b, ", \"user\": ");
    o3e_buf_add_json_str(&b, auth.user);
    o3e_buf_adds(&b, ", \"hasPassword\": ");
    o3e_buf_adds(&b, auth.have_hash ? "true" : "false");
    o3e_buf_adds(&b, ", \"https\": ");
    o3e_buf_adds(&b, sys.https_enabled ? "true" : "false");
    o3e_buf_adds(&b, ", \"httpsActive\": ");
    o3e_buf_adds(&b, tls_server ? "true" : "false");
    o3e_buf_adds(&b, "}}");

    esp_err_t e = send_json(r, b.buf ? b.buf : "{}");
    o3e_buf_free(&b);
    return e;
}

static void copy_str(const cJSON *o, const char *key, char *dst, size_t dst_sz)
{
    const cJSON *v = cJSON_GetObjectItem(o, key);
    if (cJSON_IsString(v)) {
        snprintf(dst, dst_sz, "%s", v->valuestring);
    }
}

/* ------------------------------------------------------------------ */
/* Contact inputs                                                       */
/*
 * The same two shapes in three places -- the settings page, the backup, and
 * the restore -- so they are written once here.
 */
static void contacts_to_json(o3e_buf_t *b, const sys_cfg_t *sys)
{
    o3e_buf_adds(b, "[");
    for (int i = 0; i < CONTACT_COUNT; i++) {
        char t[128];
        snprintf(t, sizeof(t),
                 "%s{\"pin\": %d, \"enabled\": %s, \"mode\": \"%s\", "
                 "\"activeLow\": %s, \"name\": ",
                 i ? ", " : "", CONTACT_PINS[i],
                 sys->contact[i].enabled ? "true" : "false",
                 contact_mode_str(sys->contact[i].mode),
                 sys->contact[i].active_low ? "true" : "false");
        o3e_buf_adds(b, t);
        o3e_buf_add_json_str(b, sys->contact[i].name);
        o3e_buf_adds(b, ", \"deviceClass\": ");
        o3e_buf_add_json_str(b, sys->contact[i].device_class);
        o3e_buf_adds(b, ", \"knxGa\": ");
        o3e_buf_add_json_str(b, sys->contact[i].knx_ga);
        snprintf(t, sizeof(t), ", \"wire\": \"%s\", \"releaseMs\": %u, \"owIntervalS\": %u}",
                 sys->contact[i].wire == CONTACT_TO_3V3 ? "3v3" : "gnd",
                 (unsigned)sys->contact[i].release_ms,
                 (unsigned)(sys->contact[i].ow_interval_s ? sys->contact[i].ow_interval_s
                                                          : CONTACT_OW_INTERVAL_S));
        o3e_buf_adds(b, t);
    }
    o3e_buf_adds(b, "]");
}


/* The KNX section, shared by the settings page and the backup. */
static void knx_to_json(o3e_buf_t *b, const sys_cfg_t *sys)
{
    char t[64];
    snprintf(t, sizeof(t), "{\"enabled\": %s, \"mode\": \"%s\", \"gateway\": ",
             sys->knx.enabled ? "true" : "false",
             sys->knx.mode == KNX_MODE_ROUTING ? "routing" : "tunnelling");
    o3e_buf_adds(b, t);
    o3e_buf_add_json_str(b, sys->knx.gateway);
    snprintf(t, sizeof(t), ", \"port\": %u, \"source\": ", sys->knx.port);
    o3e_buf_adds(b, t);
    o3e_buf_add_json_str(b, sys->knx.source);
    o3e_buf_adds(b, "}");
}

static void knx_from_json(const cJSON *o, sys_cfg_t *sys)
{
    if (!cJSON_IsObject(o)) {
        return;
    }
    const cJSON *v;
    if (cJSON_IsBool(v = cJSON_GetObjectItem(o, "enabled"))) {
        sys->knx.enabled = cJSON_IsTrue(v);
    }
    if (cJSON_IsString(v = cJSON_GetObjectItem(o, "mode"))) {
        sys->knx.mode = strcmp(v->valuestring, "routing") == 0
                            ? KNX_MODE_ROUTING : KNX_MODE_TUNNELLING;
    }
    copy_str(o, "gateway", sys->knx.gateway, sizeof(sys->knx.gateway));
    copy_str(o, "source", sys->knx.source, sizeof(sys->knx.source));
    if (cJSON_IsNumber(v = cJSON_GetObjectItem(o, "port"))) {
        sys->knx.port = (uint16_t)v->valuedouble;
    }
    if (!sys->knx.port) {
        sys->knx.port = KNX_PORT;
    }
}

static void contacts_from_json(const cJSON *arr, sys_cfg_t *sys)
{
    if (!cJSON_IsArray(arr)) {
        return;
    }
    for (int i = 0; i < CONTACT_COUNT; i++) {
        const cJSON *o = cJSON_GetArrayItem((cJSON *)arr, i);
        if (!cJSON_IsObject(o)) {
            continue;
        }
        const cJSON *v;
        if (cJSON_IsBool(v = cJSON_GetObjectItem(o, "enabled"))) {
            sys->contact[i].enabled = cJSON_IsTrue(v);
        }
        /* Absent in a backup from before outputs existed: stays an input. */
        if (cJSON_IsString(v = cJSON_GetObjectItem(o, "mode"))) {
            sys->contact[i].mode = strcmp(v->valuestring, "output") == 0 ? CONTACT_MODE_OUTPUT
                                 : strcmp(v->valuestring, "onewire") == 0 ? CONTACT_MODE_ONEWIRE
                                 : CONTACT_MODE_INPUT;
        }
        if (cJSON_IsBool(v = cJSON_GetObjectItem(o, "activeLow"))) {
            sys->contact[i].active_low = cJSON_IsTrue(v);
        }
        copy_str(o, "name", sys->contact[i].name, sizeof(sys->contact[i].name));
        copy_str(o, "deviceClass", sys->contact[i].device_class,
                 sizeof(sys->contact[i].device_class));
        copy_str(o, "knxGa", sys->contact[i].knx_ga,
                 sizeof(sys->contact[i].knx_ga));
        if (cJSON_IsString(v = cJSON_GetObjectItem(o, "wire"))) {
            sys->contact[i].wire = strcmp(v->valuestring, "3v3") == 0
                                       ? CONTACT_TO_3V3 : CONTACT_TO_GND;
        }
        if (cJSON_IsNumber(v = cJSON_GetObjectItem(o, "owIntervalS"))) {
            uint32_t sec = (uint32_t)v->valuedouble;
            if (sec < CONTACT_OW_INTERVAL_MIN) sec = CONTACT_OW_INTERVAL_MIN;
            if (sec > CONTACT_OW_INTERVAL_MAX) sec = CONTACT_OW_INTERVAL_MAX;
            sys->contact[i].ow_interval_s = (uint16_t)sec;
        }
        if (cJSON_IsNumber(v = cJSON_GetObjectItem(o, "releaseMs"))) {
            uint32_t ms = (uint32_t)v->valuedouble;
            if (ms < CONTACT_RELEASE_MIN) ms = CONTACT_RELEASE_MIN;
            if (ms > CONTACT_RELEASE_MAX) ms = CONTACT_RELEASE_MAX;
            sys->contact[i].release_ms = (uint16_t)ms;
        }
    }
}


static esp_err_t h_settings_put(httpd_req_t *r)
{
    char *body = read_body(r);
    if (!body) {
        return ESP_OK;
    }
    cJSON *j = cJSON_Parse(body);
    free(body);
    if (!j) {
        return send_err(r, 400, "not valid JSON");
    }
    /* An admin request, checked before anything is applied: MQTT host,
     * WireGuard endpoint, write access and the login itself are all here, and
     * a changed MQTT host keeps the stored password. The one exception is the
     * call ioBroker.e3oncan makes without credentials, which only sets the
     * CAN IDs it wants relayed. */
    if (!web_auth_is_integration_settings(j) && !web_auth_allow(r, true)) {
        cJSON_Delete(j);
        return ESP_OK;
    }
    bool restart = false;

    const cJSON *jm = cJSON_GetObjectItem(j, "mqtt");
    if (cJSON_IsObject(jm)) {
        mqtt_cfg_t mq;
        mqtt_cfg_get(&mq);
        const cJSON *v;
        if (cJSON_IsBool(v = cJSON_GetObjectItem(jm, "enabled"))) {
            mq.enabled = cJSON_IsTrue(v);
        }
        copy_str(jm, "host", mq.host, sizeof(mq.host));
        if (cJSON_IsNumber(v = cJSON_GetObjectItem(jm, "port"))) {
            mq.port = (uint16_t)v->valuedouble;
        }
        copy_str(jm, "user", mq.user, sizeof(mq.user));
        /* An absent password keeps the stored one. */
        copy_str(jm, "pass", mq.pass, sizeof(mq.pass));
        copy_str(jm, "baseTopic", mq.base_topic, sizeof(mq.base_topic));
        copy_str(jm, "format", mq.format, sizeof(mq.format));
        copy_str(jm, "cmndTopic", mq.cmnd_topic, sizeof(mq.cmnd_topic));
        copy_str(jm, "haPrefix", mq.ha_prefix, sizeof(mq.ha_prefix));
        bool ha_was = mq.ha_discovery;
        if (cJSON_IsBool(v = cJSON_GetObjectItem(jm, "haDiscovery"))) {
            mq.ha_discovery = cJSON_IsTrue(v);
        }
        /* Reconnecting below republishes discovery, and the new device
         * block moves the entities; their unique_ids stay the same. */
        if (cJSON_IsBool(v = cJSON_GetObjectItem(jm, "haPerEcu"))) {
            mq.ha_per_ecu = cJSON_IsTrue(v);
        }
        if (ha_was && !mq.ha_discovery) {
            ha_disco_clear_all();
        }
        mqtt_cfg_set(&mq);
        mqtt_pub_restart();
    }

    const cJSON *jw = cJSON_GetObjectItem(j, "wireguard");
    if (cJSON_IsObject(jw)) {
        wg_cfg_t wg;
        wg_cfg_get(&wg);
        wg_cfg_t before = wg;
        const cJSON *v;
        if (cJSON_IsBool(v = cJSON_GetObjectItem(jw, "enabled"))) {
            wg.enabled = cJSON_IsTrue(v);
        }
        copy_str(jw, "endpoint", wg.endpoint, sizeof(wg.endpoint));
        if (cJSON_IsNumber(v = cJSON_GetObjectItem(jw, "port"))) {
            wg.port = (uint16_t)v->valuedouble;
        }
        copy_str(jw, "address", wg.address, sizeof(wg.address));
        copy_str(jw, "netmask", wg.netmask, sizeof(wg.netmask));
        if (cJSON_IsNumber(v = cJSON_GetObjectItem(jw, "keepalive"))) {
            wg.keepalive = (uint16_t)v->valuedouble;
        }
        if (cJSON_IsBool(v = cJSON_GetObjectItem(jw, "defaultRoute"))) {
            wg.default_route = cJSON_IsTrue(v);
        }
        copy_str(jw, "publicKey", wg.public_key, sizeof(wg.public_key));
        /* Absent means "keep the stored secret", same as the MQTT password:
         * the UI never receives either key back. */
        copy_str(jw, "privateKey", wg.private_key, sizeof(wg.private_key));
        copy_str(jw, "presharedKey", wg.preshared_key, sizeof(wg.preshared_key));
        wg_cfg_set(&wg);
        /* Saving the timezone or a contact must not tear down a working
         * tunnel. Only reconnect when something in this section changed. */
        if (memcmp(&before, &wg, sizeof(wg)) != 0) {
            wg_link_restart();
        }
    }

    const cJSON *js = cJSON_GetObjectItem(j, "system");
    if (cJSON_IsObject(js)) {
        sys_cfg_t sys;
        sys_cfg_get(&sys);
        const cJSON *v;
        if (cJSON_IsBool(v = cJSON_GetObjectItem(js, "writeEnabled"))) {
            sys.write_enabled = cJSON_IsTrue(v);
        }
        if (cJSON_IsBool(v = cJSON_GetObjectItem(js, "rawWriteEnabled"))) {
            sys.raw_write_enabled = cJSON_IsTrue(v);
        }
        bool em_was = sys.em380_enabled;
        if (cJSON_IsBool(v = cJSON_GetObjectItem(js, "em380Enabled"))) {
            sys.em380_enabled = cJSON_IsTrue(v);
        }
        if (cJSON_IsBool(v = cJSON_GetObjectItem(js, "busGuard"))) {
            sys.bus_guard_off = !cJSON_IsTrue(v);
        }
        bool coll_was = sys.collect_enabled;
        char coll_ids_was[CFG_STR_MAX];
        snprintf(coll_ids_was, sizeof(coll_ids_was), "%s", sys.collect_canids);
        if (cJSON_IsBool(v = cJSON_GetObjectItem(js, "collectEnabled"))) {
            sys.collect_enabled = cJSON_IsTrue(v);
        }
        copy_str(js, "collectCanIds", sys.collect_canids, sizeof(sys.collect_canids));
        char raw_ids_was[CFG_RAW_IDS_MAX];
        snprintf(raw_ids_was, sizeof(raw_ids_was), "%s", sys.raw_canids);
        const cJSON *raw = cJSON_GetObjectItem(js, "rawCanIds");
        if (cJSON_IsString(raw) && strcmp(raw->valuestring, sys.raw_canids) != 0 &&
            (strlen(raw->valuestring) >= sizeof(sys.raw_canids) ||
             !collect_ids_valid(raw->valuestring))) {
            /* Only a changed value is checked: an older stored list that does
             * not pass must not block saving the rest of the page. */
            cJSON_Delete(j);
            return send_err(r, 400, "rawCanIds must be a comma-separated list "
                                    "of CAN IDs (1..0x7FF)");
        }
        copy_str(js, "rawCanIds", sys.raw_canids, sizeof(sys.raw_canids));
        copy_str(js, "tz", sys.tz, sizeof(sys.tz));
        uint16_t sp_was = sys.can_sample_permill;
        uint8_t sjw_was = sys.can_sjw;
        {
            /* 0 keeps the driver default; anything else is bounded to what
             * makes sense on a CAN bit: sample point 50 to 90 percent, SJW 1 to 4. */
            if (cJSON_IsNumber(v = cJSON_GetObjectItem(js, "canSamplePoint"))) {
                int sp = (int)v->valuedouble;
                if (sp == 0 || (sp >= 500 && sp <= 900)) {
                    sys.can_sample_permill = (uint16_t)sp;
                }
            }
            if (cJSON_IsNumber(v = cJSON_GetObjectItem(js, "canSjw"))) {
                int w = (int)v->valuedouble;
                if (w >= 0 && w <= 4) {
                    sys.can_sjw = (uint8_t)w;
                }
            }
        }
        contact_cfg_t contacts_was[CONTACT_COUNT];
        memcpy(contacts_was, sys.contact, sizeof(contacts_was));
        contacts_from_json(cJSON_GetObjectItem(js, "contacts"), &sys);
        knx_cfg_t knx_was = sys.knx;
        knx_from_json(cJSON_GetObjectItem(js, "knx"), &sys);
        sys_cfg_set(&sys);
        bus_guard_set_enabled(!sys.bus_guard_off);
        if (sp_was != sys.can_sample_permill || sjw_was != sys.can_sjw) {
            can_port_set_timing(sys.can_sample_permill, sys.can_sjw);
        }
        if (memcmp(&knx_was, &sys.knx, sizeof(knx_was)) != 0) {
            knx_start();
        }
        /* Reconfigures the pins in place; enabling an input takes effect
         * without a restart, like every other setting on this page. */
        contact_start();
        /* A renamed input moves its topic and a disabled one has to lose its
         * entity, so the announcement has to follow the change rather than
         * wait for the next broker reconnect. */
        if (memcmp(contacts_was, sys.contact, sizeof(contacts_was)) != 0) {
            mqtt_pub_announce_discovery();
        }
        /* Takes effect immediately: enabling only installs a receive filter. */
        if (em_was != sys.em380_enabled) {
            if (sys.em380_enabled) {
                em380_start();
            } else {
                em380_stop();
            }
        }
        if (coll_was != sys.collect_enabled ||
            strcmp(coll_ids_was, sys.collect_canids) != 0) {
            collect_stop();
            if (sys.collect_enabled) {
                uint16_t ids[COLLECT_MAX_IDS];
                size_t n = collect_parse_ids(sys.collect_canids, ids, COLLECT_MAX_IDS);
                if (n) {
                    collect_start(ids, n);
                }
            }
        }
        if (strcmp(raw_ids_was, sys.raw_canids) != 0) {
            raw_relay_stop();
            if (sys.raw_canids[0]) {
                uint16_t ids[RAW_RELAY_MAX_IDS];
                size_t n = collect_parse_ids(sys.raw_canids, ids, RAW_RELAY_MAX_IDS);
                if (n) {
                    raw_relay_start(ids, n);
                }
            }
        }
        setenv("TZ", sys.tz, 1);
        tzset();
    }

    const cJSON *jsec = cJSON_GetObjectItem(j, "security");
    if (cJSON_IsObject(jsec)) {
        auth_cfg_t auth;
        auth_cfg_get(&auth);
        const auth_cfg_t before = auth;
        const cJSON *v;

        if (cJSON_IsBool(v = cJSON_GetObjectItem(jsec, "authEnabled"))) {
            auth.enabled = cJSON_IsTrue(v);
        }
        if (cJSON_IsBool(v = cJSON_GetObjectItem(jsec, "apiProtected"))) {
            auth.api_protected = cJSON_IsTrue(v);
        }
        if (cJSON_IsString(v = cJSON_GetObjectItem(jsec, "user"))) {
            if (!v->valuestring[0] ||
                strlen(v->valuestring) >= sizeof(auth.user) ||
                strchr(v->valuestring, ':')) {
                cJSON_Delete(j);
                return send_err(r, 400,
                                "der Benutzername muss 1 bis 31 Zeichen haben "
                                "und darf keinen Doppelpunkt enthalten");
            }
            snprintf(auth.user, sizeof(auth.user), "%s", v->valuestring);
        }

        /* An absent password keeps the stored one. The UI only sends the field
         * when the user actually typed something. */
        if (cJSON_IsString(v = cJSON_GetObjectItem(jsec, "pass")) &&
            v->valuestring[0]) {
            char err[128] = "";
            if (!web_auth_set_password(&auth, v->valuestring, err, sizeof(err))) {
                cJSON_Delete(j);
                return send_err(r, 400, err);
            }
        }
        if (auth.enabled && !auth.have_hash) {
            cJSON_Delete(j);
            return send_err(r, 400, "zum Aktivieren braucht die Anmeldung ein Passwort");
        }
        if (!auth_cfg_set(&auth)) {
            cJSON_Delete(j);
            return send_err(r, 500, "die Anmeldung konnte nicht gespeichert werden");
        }
        if (auth.enabled != before.enabled ||
            auth.api_protected != before.api_protected ||
            strcmp(auth.user, before.user) != 0 ||
            auth.have_hash != before.have_hash ||
            (auth.have_hash &&
             memcmp(auth.hash, before.hash, sizeof(auth.hash)) != 0)) {
            restart = true;
        }

        sys_cfg_t sys;
        sys_cfg_get(&sys);
        if (cJSON_IsBool(v = cJSON_GetObjectItem(jsec, "https"))) {
            bool on = cJSON_IsTrue(v);
            if (on != sys.https_enabled) {
                sys.https_enabled = on;
                if (!sys_cfg_set(&sys)) {
                    cJSON_Delete(j);
                    return send_err(r, 500, "HTTPS konnte nicht gespeichert werden");
                }
                restart = true;
            }
        }
        if (sel_bool(jsec, "regenerateCert", false)) {
            web_tls_forget();
            restart = true;
        }
    }

    cJSON_Delete(j);
    send_json(r, restart ? "{\"ok\": true, \"restarting\": true}"
                         : "{\"ok\": true}");
    if (restart) {
        restart_soon(800);
    }
    return ESP_OK;
}

/* Shared body pump for the three uploads. Streaming is not an optimisation
 * here: a firmware image is over a megabyte and there is nowhere to buffer it. */
static esp_err_t stream_upload(httpd_req_t *r,
                               bool (*chunk)(const void *, size_t, char *, size_t),
                               void (*abort_fn)(void),
                               char *err, size_t err_sz)
{
    char *buf = malloc(4096);
    if (!buf) {
        abort_fn();
        return send_err(r, 500, "out of memory");
    }
    int received = 0;
    int timeouts = 0;
    while (received < r->content_len) {
        int n = httpd_req_recv(r, buf, 4096);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            /* One stall is a slow link; three in a row (90 s) is a dead one.
             * Looping forever here kept a half-written file open and the
             * upload slot busy after the connection was long gone. */
            if (++timeouts >= 3) {
                free(buf);
                abort_fn();
                return send_err(r, 408, "the upload stalled");
            }
            continue;
        }
        timeouts = 0;
        if (n <= 0) {
            free(buf);
            abort_fn();
            return send_err(r, 400, "the upload was interrupted");
        }
        if (!chunk(buf, (size_t)n, err, err_sz)) {
            free(buf);
            return send_err(r, 400, err[0] ? err : "writing the upload failed");
        }
        received += n;
    }
    free(buf);
    return ESP_OK;
}

/* Replace one file on the storage partition. This is the everyday path while
 * the interface is still changing: app.js is a few KiB, the whole partition
 * image is four megabytes.
 *
 * Capped at 256 KiB. Pushing the 1.7 MB database through this path wrote it
 * to littlefs in 128-byte programs with a flash erase every 4 KiB, next to
 * the old copy on a 4 MiB partition, and the device hung without a crash
 * report until it was power-cycled. The database belongs in the partition
 * image, which is written raw like a firmware update. */
#define FS_FILE_MAX (256 * 1024)

static esp_err_t h_fs_put(httpd_req_t *r)
{
    char q[256], name[160];
    if (httpd_req_get_url_query_str(r, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "path", name, sizeof(name)) != ESP_OK) {
        return send_err(r, 400, "path parameter is required");
    }
    if (r->content_len <= 0 || r->content_len > FS_FILE_MAX) {
        return send_err(r, 413, "files over 256 KiB (the database) go in as the "
                                "storage image, not as single files");
    }

    char err[160] = "";
    if (!storage_file_begin(name, err, sizeof(err))) {
        return send_err(r, 400, err);
    }
    esp_err_t e = stream_upload(r, storage_file_write, storage_file_abort,
                                err, sizeof(err));
    if (e != ESP_OK) {
        return e;
    }
    if (!storage_file_end(err, sizeof(err))) {
        return send_err(r, 400, err);
    }
    return send_json(r, "{\"ok\": true}");
}

/* Replace the whole storage partition. Needed when the datapoint database
 * changes; it takes the saved selection with it, so the UI warns first. */
static esp_err_t h_storage_put(httpd_req_t *r)
{
    char err[160] = "";
    if (!storage_image_begin((size_t)r->content_len, err, sizeof(err))) {
        return send_err(r, 400, err);
    }
    esp_err_t e = stream_upload(r, storage_image_write, storage_image_abort,
                                err, sizeof(err));
    if (e != ESP_OK) {
        return e;
    }
    if (!storage_image_end(err, sizeof(err))) {
        return send_err(r, 400, err);
    }
    /* The database is closed and stays so until the device comes back up. */
    int kept = 0, failed = 0;
    storage_image_kept(&kept, &failed);
    char out[96];
    snprintf(out, sizeof(out), "{\"ok\": true, \"restarting\": true, "
             "\"kept\": %d, \"keepFailed\": %d}", kept, failed);
    send_json(r, out);
    restart_soon(800);
    return ESP_OK;
}

/* ---- the update package: firmware and storage in one ---- */

static esp_err_t h_update_get(httpd_req_t *r)
{
    update_status_t u;
    update_status(&u);
    ota_info_t oi;
    ota_info(&oi);
    char out[640];
    snprintf(out, sizeof(out),
             "{\"state\": \"%s\", \"online\": %s, \"received\": %u, \"total\": %u, "
             "\"version\": \"%s\", \"error\": \"%s\", \"kept\": %d, \"keepFailed\": %d, "
             "\"current\": \"%s\", \"backupAgeS\": %d, \"backupValidS\": %d, "
             "\"available\": {\"channel\": \"%s\", \"version\": \"%s\", \"size\": %u}}",
             update_state_name(u.state), u.online ? "true" : "false",
             (unsigned)u.received, (unsigned)u.total, u.version, u.error,
             u.kept, u.keep_failed, oi.version, (int)u.backup_age_s,
             UPDATE_BACKUP_VALID_S, u.avail_channel, u.avail_version,
             (unsigned)u.avail_size);
    send_json(r, out);
    return ESP_OK;
}

/* The body is the package. Nothing in use is touched before it has arrived
 * in full and its checksums match -- see update.h. */
static esp_err_t h_update_post(httpd_req_t *r)
{
    char err[160] = "";
    if (!update_begin((size_t)r->content_len, err, sizeof(err))) {
        return send_err(r, strstr(err, "backup") ? 409 : 400, err);
    }
    esp_err_t e = stream_upload(r, update_feed, update_abort, err, sizeof(err));
    if (e != ESP_OK) {
        return e;
    }
    if (!update_finish(err, sizeof(err))) {
        return send_err(r, 400, err);
    }
    update_status_t u;
    update_status(&u);
    char out[160];
    snprintf(out, sizeof(out), "{\"ok\": true, \"restarting\": true, \"version\": \"%s\", "
             "\"kept\": %d, \"keepFailed\": %d}", u.version, u.kept, u.keep_failed);
    send_json(r, out);
    restart_soon(800);
    return ESP_OK;
}

static esp_err_t update_online(httpd_req_t *r, bool install)
{
    char ch[12] = "release", err[160] = "";
    query_str(r, "channel", ch, sizeof(ch));
    bool ok = install ? update_online_install(ch, err, sizeof(err))
                      : update_online_check(ch, err, sizeof(err));
    if (!ok) {
        return send_err(r, strstr(err, "backup") ? 409 : 400, err);
    }
    send_json(r, "{\"ok\": true}");
    return ESP_OK;
}

static esp_err_t h_update_check(httpd_req_t *r)  { return update_online(r, false); }
static esp_err_t h_update_online(httpd_req_t *r) { return update_online(r, true); }

/* Firmware upload. The body is the raw .bin, streamed straight into the spare
 * app partition -- buffering a megabyte first would not fit in RAM. */
static esp_err_t h_ota(httpd_req_t *r)
{
    char err[160] = "";
    if (!ota_begin((size_t)r->content_len, err, sizeof(err))) {
        return send_err(r, 400, err[0] ? err : "could not start the update");
    }
    esp_err_t e = stream_upload(r, ota_write, ota_abort, err, sizeof(err));
    if (e != ESP_OK) {
        return e;
    }
    if (!ota_end(err, sizeof(err))) {
        return send_err(r, 400, err[0] ? err : "the update could not be completed");
    }

    send_json(r, "{\"ok\": true, \"restarting\": true}");

    restart_soon(800);
    return ESP_OK;
}

/* Reset endpoints. Each clears one thing, so a bad datapoint selection can be
 * discarded without also losing the Wi-Fi credentials that make the device
 * reachable. */
static esp_err_t h_reset(httpd_req_t *r)
{
    char *body = read_body(r);
    cJSON *j = body ? cJSON_Parse(body) : NULL;
    free(body);
    const cJSON *what = j ? cJSON_GetObjectItem(j, "what") : NULL;
    if (!cJSON_IsString(what)) {
        cJSON_Delete(j);
        return send_err(r, 400, "what must be one of: points, scan, mqtt, security, all");
    }
    char scope[24];
    snprintf(scope, sizeof(scope), "%s", what->valuestring);
    cJSON_Delete(j);

    bool restart = false;
    if (!strcmp(scope, "points")) {
        /* Clear the discovery topics before the selection goes, otherwise the
         * entities linger in Home Assistant with nothing feeding them. */
        ha_disco_clear_all();
        remove(CFG_POINTS_PATH);
        poller_reload();
    } else if (!strcmp(scope, "scan")) {
        ha_disco_clear_all();
        remove(CFG_SYSTEM_PATH);
        remove(CFG_POINTS_PATH);
        poller_reload();
    } else if (!strcmp(scope, "mqtt")) {
        mqtt_cfg_t mq;
        memset(&mq, 0, sizeof(mq));
        mqtt_cfg_set(&mq);
        mqtt_pub_restart();
    } else if (!strcmp(scope, "security")) {
        auth_cfg_clear();
        web_tls_forget();
        sys_cfg_t sys;
        sys_cfg_get(&sys);
        sys.https_enabled = false;
        sys_cfg_set(&sys);
        restart = true;
    } else if (!strcmp(scope, "all")) {
        ha_disco_clear_all();
        remove(CFG_POINTS_PATH);
        remove(CFG_SYSTEM_PATH);
        mqtt_cfg_t mq;
        memset(&mq, 0, sizeof(mq));
        mqtt_cfg_set(&mq);
        wg_cfg_clear();
        wg_link_restart();
        auth_cfg_clear();
        web_tls_forget();
        sys_cfg_t sys;
        memset(&sys, 0, sizeof(sys));
        sys_cfg_set(&sys);
        bus_guard_set_enabled(true);
        /* Wi-Fi is deliberately kept: "reset everything" should not strand the
         * device on a network nobody can reach it on. Use "WLAN vergessen" for
         * that, which says what it does. */
        restart = true;
    } else {
        return send_err(r, 400, "what must be one of: points, scan, mqtt, security, all");
    }

    ESP_LOGW(TAG, "reset: %s", scope);
    send_json(r, restart ? "{\"ok\": true, \"restarting\": true}" : "{\"ok\": true}");
    if (restart) {
        restart_soon(800);
    }
    return ESP_OK;
}

static esp_err_t h_restart(httpd_req_t *r)
{
    send_json(r, "{\"ok\": true}");
    restart_soon(800);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* static files and the captive portal                                  */

static const char *mime_of(const char *path)
{
    const char *dot = strrchr(path, '.');
    if (!dot) {
        return "text/plain";
    }
    if (!strcmp(dot, ".html")) return "text/html; charset=utf-8";
    if (!strcmp(dot, ".css"))  return "text/css";
    if (!strcmp(dot, ".js"))   return "application/javascript";
    if (!strcmp(dot, ".json")) return "application/json";
    if (!strcmp(dot, ".svg"))  return "image/svg+xml";
    if (!strcmp(dot, ".ico"))  return "image/x-icon";
    return "application/octet-stream";
}

static esp_err_t serve_file(httpd_req_t *r, const char *uri)
{
    char path[160];
    snprintf(path, sizeof(path), "%s%s", CFG_WWW_DIR,
             (!uri[0] || !strcmp(uri, "/")) ? "/index.html" : uri);

    /* Assets are stored pre-compressed to save flash and transfer time; try
     * the .gz first and fall back for anything stored plain. */
    char gz[176];
    snprintf(gz, sizeof(gz), "%s.gz", path);
    bool gzipped = true;
    FILE *f = fopen(gz, "rb");
    if (!f) {
        gzipped = false;
        f = fopen(path, "rb");
    }
    if (!f) {
        return ESP_FAIL;
    }

    /* ETag from the content itself: the files are replaced by updates and
     * by single-file uploads, neither of which a version number tracks.
     * Reading them twice from flash is cheap next to sending them. */
    char chunk[1024];
    size_t n;
    uint32_t crc = 0;
    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        crc = esp_rom_crc32_le(crc, (const uint8_t *)chunk, n);
    }
    char etag[24];
    snprintf(etag, sizeof(etag), "\"f%08lx\"", (unsigned long)crc);
    if (etag_fresh(r, etag)) {
        fclose(f);
        return send_not_modified(r, etag);
    }
    rewind(f);

    httpd_resp_set_type(r, mime_of(path));
    if (gzipped) {
        httpd_resp_set_hdr(r, "Content-Encoding", "gzip");
    }
    /* Revalidate rather than cache: the interface is replaced through the web
     * UI itself, and a browser holding on to the previous app.js makes an
     * update look like it did not take. The files are a few KiB. */
    httpd_resp_set_hdr(r, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(r, "ETag", etag);

    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        if (httpd_resp_send_chunk(r, chunk, n) != ESP_OK) {
            fclose(f);
            return ESP_FAIL;
        }
    }
    fclose(f);
    return httpd_resp_send_chunk(r, NULL, 0);
}

/* Answers everything not matched by the API. In setup mode this doubles as the
 * captive portal: the probe URLs Android, iOS and Windows fetch get a redirect
 * to the setup page, which is what makes the sign-in sheet appear by itself. */
static esp_err_t h_fallback(httpd_req_t *r)
{
    if (net_prov_is_setup_mode()) {
        static const char *probes[] = {
            "/generate_204", "/gen_204", "/hotspot-detect.html",
            "/library/test/success.html", "/ncsi.txt", "/connecttest.txt",
            "/canonical.html", "/success.txt",
        };
        for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
            if (strcmp(r->uri, probes[i]) == 0) {
                httpd_resp_set_status(r, "302 Found");
                httpd_resp_set_hdr(r, "Location", "http://192.168.4.1/");
                return httpd_resp_send(r, NULL, 0);
            }
        }
    }
    if (serve_file(r, r->uri) == ESP_OK) {
        return ESP_OK;
    }
    /* A single-page UI routes client-side, so an unknown path is the app, not
     * a 404 -- unless it is an API path, where a 404 is the honest answer. */
    if (strncmp(r->uri, "/api/", 5) == 0) {
        return send_err(r, 404, "no such endpoint");
    }
    /* A path with a file extension is an asset, not an app route: a missing
     * /plant.svg answered with the app's HTML shows up in Home Assistant as a
     * broken picture-elements background, not as the 404 it is. */
    const char *dot = strrchr(r->uri, '.');
    if (dot && !strchr(dot, '/')) {
        return send_err(r, 404, "no such file");
    }
    return serve_file(r, "/index.html") == ESP_OK
         ? ESP_OK
         : send_err(r, 404, "web interface not installed on the storage partition");
}

/* ------------------------------------------------------------------ */

/* Kept at file scope so the server's handler limit is derived from the table
 * rather than tracked by hand. Getting that wrong is silent: registration of
 * the surplus handler fails, and since the wildcard is registered last it was
 * the web interface itself that disappeared.
 *
 * ADMIN in the last column: this endpoint can switch the login off, hand out
 * the stored secrets or replace firmware and files, so it needs the login
 * whenever one is set -- also while the rest of the API is left open. The
 * Wi-Fi ones belong here because the setup AP has no login: forgetting the
 * WLAN brings that AP up, and unless somebody changed it, its password is the
 * default everyone can look up. PUT /api/settings is one too, checked in its
 * handler because of the single call ioBroker.e3oncan makes without
 * credentials (see web_auth_is_integration_settings()). */
#define ADMIN ((void *)1)

static const httpd_uri_t routes[] = {
    { "/api/status",      HTTP_GET,  h_status,       NULL },
    { "/api/sysinfo",     HTTP_GET,  h_sysinfo,      NULL },
    { "/api/wifi/scan",   HTTP_GET,  h_wifi_scan,    NULL },
    { "/api/wifi",        HTTP_POST, h_wifi_save,    ADMIN },
    { "/api/wifi/forget", HTTP_POST, h_wifi_forget,  ADMIN },
    { "/api/scan",        HTTP_POST, h_scan_start,   NULL },
    { "/api/scan/abort",  HTTP_POST, h_scan_abort,   NULL },
    { "/api/system",      HTTP_GET,  h_system,       NULL },
    { "/api/devices",     HTTP_PUT,  h_devices_put,  NULL },
    { "/api/datapoint",   HTTP_GET,  h_datapoint,    NULL },
    { "/api/names",       HTTP_GET,  h_names,        NULL },
    { "/api/derived",     HTTP_GET,  h_derived,      NULL },
    { "/api/candiag",     HTTP_POST, h_candiag,      NULL },
    { "/api/em380",       HTTP_GET,  h_em380,        NULL },
    /* Not "/api/collect": that path is what Google Analytics uses, so ad
       blockers refuse it outright. The request never left the browser --
       ERR_BLOCKED_BY_CLIENT -- while the same URL answered fine from curl,
       which cost a long hunt through memory, sockets and crash dumps. */
    { "/api/broadcast",   HTTP_GET,  h_collect,      NULL },
    { "/api/points",      HTTP_GET,  h_points_get,   NULL },
    { "/api/points",      HTTP_PUT,  h_points_put,   NULL },
    { "/api/plant",       HTTP_GET,  h_plant_get,    NULL },
    { "/api/plant",       HTTP_PUT,  h_plant_put,    NULL },
    { "/api/plant/svg",   HTTP_PUT,  h_plant_svg_put, NULL },
    { "/api/plant/live",  HTTP_PUT,  h_plant_live_put, NULL },
    { "/api/plant/slots", HTTP_PUT,  h_plant_slots_put, NULL },
    { "/api/read",        HTTP_GET,  h_read,         NULL },
    { "/api/write",       HTTP_POST, h_write,        NULL },
    { "/api/grid",        HTTP_POST, h_grid,         NULL },
    { "/api/guard/release", HTTP_POST, h_guard_release, NULL },
    { "/api/output",      HTTP_POST, h_output,       NULL },
    { "/api/crash",       HTTP_GET,  h_crash,        NULL },
    { "/api/crash",       HTTP_DELETE, h_crash,      NULL },
    { "/api/rawread",     HTTP_GET,  h_rawread,      NULL },
    { "/api/rawwrite",    HTTP_POST, h_rawwrite,     NULL },
    { "/api/trace",       HTTP_POST, h_trace_ctl,    NULL },
    { "/api/trace",       HTTP_GET,  h_trace_status, NULL },
    { "/api/trace/frames", HTTP_GET, h_trace_frames, NULL },
    { "/api/trace/ids",   HTTP_GET,  h_trace_ids,    NULL },
    { "/api/trace/dump",  HTTP_GET,  h_trace_dump,   NULL },
    { "/api/export",      HTTP_GET,  h_export,       ADMIN },
    { "/api/import",      HTTP_POST, h_import,       ADMIN },
    { "/api/settings",    HTTP_GET,  h_settings_get, NULL },
    { "/api/settings",    HTTP_PUT,  h_settings_put, NULL },
    { "/api/ota",         HTTP_POST, h_ota,          ADMIN },
    { "/api/update",        HTTP_GET,  h_update_get,    ADMIN },
    { "/api/update",        HTTP_POST, h_update_post,   ADMIN },
    { "/api/update/check",  HTTP_POST, h_update_check,  ADMIN },
    { "/api/update/online", HTTP_POST, h_update_online, ADMIN },
    { "/api/fs",          HTTP_POST, h_fs_put,       ADMIN },
    { "/api/storage",     HTTP_POST, h_storage_put,  ADMIN },
    { "/api/reset",       HTTP_POST, h_reset,        ADMIN },
    { "/api/restart",     HTTP_POST, h_restart,      ADMIN },
    /* Must be last: it matches everything the routes above did not. */
    { "/*",               HTTP_GET,  h_fallback,     NULL },
};

#define N_ROUTES (sizeof(routes) / sizeof(routes[0]))

/* Every route goes through the same gate. The real handler travels in
 * `user_ctx`; keeping it in one table entry means a new endpoint cannot
 * forget the login check by accident. */
typedef struct {
    esp_err_t (*fn)(httpd_req_t *);
    bool admin;
} route_impl_t;

static route_impl_t route_impls[N_ROUTES];

static esp_err_t guarded(httpd_req_t *r)
{
    const route_impl_t *impl = r->user_ctx;
    if (!impl) {
        return ESP_FAIL;
    }
    if (!web_auth_allow(r, impl->admin)) {
        /* The 401/429 has already been sent; ESP_OK keeps the server from
         * logging a handler failure for the normal "please log in" case. */
        return ESP_OK;
    }
    return impl->fn(r);
}

/* Checked here rather than discovered on the device: exceeding the budget does
 * not degrade anything, it stops the server starting, and a gateway with no web
 * interface can only be recovered over a cable. */
#define HTTPD_CLIENT_SOCKETS 12
/* A TLS connection costs far more RAM than a plain one -- the IDF default
 * config notes about 40 KiB per socket and reduces the default to four. Six
 * browser connections all kept alive would not fit next to Wi-Fi and the
 * datapoint tables; four with LRU purge is the safer trade. */
#define HTTPD_TLS_SOCKETS     4
_Static_assert(CONFIG_LWIP_MAX_SOCKETS >= HTTPD_CLIENT_SOCKETS + 3,
               "LWIP_MAX_SOCKETS must leave room for the HTTP server's own three");

/* The server is started once at boot, but setup mode can begin later: when the
 * stored WLAN stays unreachable for a minute, net_prov raises the setup AP
 * alongside the station. Restart the server when that happens so the setup AP
 * speaks HTTP -- a captive portal cannot answer a certificate warning. Only
 * runs with HTTPS switched on; otherwise the transport never changes, and a
 * restart would just drop every connection. */
static void transport_watch(void *arg)
{
    (void)arg;
    bool setup = net_prov_is_setup_mode();
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        bool now = net_prov_is_setup_mode();
        if (now == setup) {
            continue;
        }
        setup = now;
        ESP_LOGI(TAG, "setup mode %s - restarting the web server as %s",
                 now ? "began" : "ended", now ? "HTTP" : "the configured transport");
        httpd_api_stop();
        if (!httpd_api_start()) {
            ESP_LOGE(TAG, "web server could not be restarted after setup mode");
        }
    }
}

bool httpd_api_start(void)
{
    /* The login must be in RAM before the first request can arrive. */
    web_auth_init();

    sys_cfg_t sys;
    sys_cfg_get(&sys);
    /* A captive portal has no way to answer an HTTPS certificate warning, and
     * the setup AP already has its own WPA2 password. While the device is
     * being provisioned it always speaks plain HTTP. */
    bool want_https = sys.https_enabled && !net_prov_is_setup_mode();
    if (sys.https_enabled && !want_https) {
        ESP_LOGI(TAG, "setup mode: serving HTTP on port 80 despite HTTPS setting");
    }

    web_tls_creds_t creds = { 0 };
    if (want_https && !web_tls_ensure(&creds)) {
        ESP_LOGE(TAG, "no HTTPS certificate available - falling back to HTTP");
        want_https = false;
    }

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    cfg.max_uri_handlers = N_ROUTES;
    cfg.stack_size = want_https ? 10240 : 8192;
    /* Chrome opens up to six connections to one host and keeps them alive, so
     * the browser alone can reach the default limit of seven; the next request
     * then closes the oldest, which lands on whichever answer took longest to
     * produce -- the broadcast channel's fifteen kilobytes. It failed in a
     * browser and succeeded from curl, because curl asks one thing at a time.
     *
     * This counts client connections only; three more are the server's own,
     * and the sum may not exceed LWIP_MAX_SOCKETS. That is raised to sixteen
     * in sdkconfig.defaults -- setting this alone stops the server starting at
     * all, which is a worse failure than the one it was meant to fix. */
    cfg.max_open_sockets = want_https ? HTTPD_TLS_SOCKETS : HTTPD_CLIENT_SOCKETS;
    /* Still on: running out should cost the oldest idle connection, not the
     * ability to answer at all. */
    cfg.lru_purge_enable = true;
    /* A firmware upload is over a megabyte across a shared 2.4 GHz link; the
     * default 5 s socket timeout gives up long before it finishes. */
    cfg.recv_wait_timeout = 30;
    cfg.send_wait_timeout = 30;

    esp_err_t started = ESP_FAIL;
    if (want_https) {
        httpd_ssl_config_t scfg = HTTPD_SSL_CONFIG_DEFAULT();
        scfg.httpd = cfg;
        /* The default keeps the control port next to the secure one. */
        scfg.httpd.ctrl_port = ESP_HTTPD_DEF_CTRL_PORT + 1;
        scfg.servercert = (const uint8_t *)creds.cert;
        scfg.servercert_len = creds.cert_len;
        scfg.prvtkey_pem = (const uint8_t *)creds.key;
        scfg.prvtkey_len = creds.key_len;
        scfg.transport_mode = HTTPD_SSL_TRANSPORT_SECURE;
        scfg.port_secure = 443;
        scfg.tls_handshake_timeout_ms = 10000;
        started = httpd_ssl_start(&server, &scfg);
        if (started != ESP_OK) {
            ESP_LOGE(TAG, "could not start the HTTPS server: %s",
                     esp_err_to_name(started));
            /* Serve plain HTTP rather than leave the device unreachable. The
             * status page reports https=false, so this is visible. */
            server = NULL;
            want_https = false;
        }
    }
    if (!want_https) {
        /* Undo the TLS budget in case the secure start failed above. */
        cfg.stack_size = 8192;
        cfg.max_open_sockets = HTTPD_CLIENT_SOCKETS;
        started = httpd_start(&server, &cfg);
    }
    tls_server = want_https && started == ESP_OK;
    if (started != ESP_OK) {
        ESP_LOGE(TAG, "could not start the HTTP server");
        return false;
    }

    for (size_t i = 0; i < N_ROUTES; i++) {
        route_impls[i].fn = routes[i].handler;
        route_impls[i].admin = routes[i].user_ctx == ADMIN;
        httpd_uri_t handler = routes[i];
        handler.handler = guarded;
        handler.user_ctx = &route_impls[i];
        esp_err_t e = httpd_register_uri_handler(server, &handler);
        if (e != ESP_OK) {
            /* Never silent again: losing the wildcard takes the whole
             * interface down and looks like a corrupt filesystem. */
            ESP_LOGE(TAG, "could not register %s: %s", routes[i].uri,
                     esp_err_to_name(e));
            httpd_api_stop();
            return false;
        }
    }
    ESP_LOGI(TAG, "HTTP server listening on port %u (%s), %u routes",
             (unsigned)(tls_server ? 443 : 80), tls_server ? "https" : "http",
             (unsigned)N_ROUTES);
    /* Changing the HTTPS setting restarts the device, so deciding this once
     * per boot is enough. */
    if (sys.https_enabled && !transport_watch_started) {
        transport_watch_started = true;
        if (xTaskCreate(transport_watch, "web-transport", 6144, NULL, 3, NULL) != pdPASS) {
            transport_watch_started = false;
            ESP_LOGW(TAG, "could not start the setup-mode transport watcher");
        }
    }
    return true;
}

void httpd_api_stop(void)
{
    if (!server) {
        return;
    }
    if (tls_server) {
        httpd_ssl_stop(server);
    } else {
        httpd_stop(server);
    }
    server = NULL;
    tls_server = false;
}
