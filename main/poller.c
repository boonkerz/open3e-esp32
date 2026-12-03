#include "poller.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "app_config.h"
#include "can_port.h"
#include "collect.h"
#include "derived.h"
#include "em380.h"
#include "mqtt_pub.h"
#include "o3e_codec.h"
#include "o3e_db.h"

static const char *TAG = "poll";

typedef struct {
    uint16_t     ecu;
    uint16_t     did;
    uint16_t     dlen;         /* response length seen during the scan */
    uint32_t     interval_s;
    uint32_t     next_due_ms;
    pub_mode_t   mode;
    bool         ha;
    bool         retain;       /* broker keeps the last value (#13) */
    char         topic[192];   /* fully expanded, computed once at load */
    o3e_node_t  *codec;
    /* Last payload published for a retained point, so its leaf topics can be
     * cleared exactly when it leaves the selection. PSRAM, like the codec. */
    uint8_t     *last_raw;
    uint16_t     last_len;
} point_t;

static point_t          *points;
static uint16_t          n_points;

/* Write limits from the selection (#21), kept apart from the points: a limit
 * applies to every write to its datapoint, whether or not the point is being
 * polled right now, and the point list holds only what is. Same shape as the
 * labels, {"*": {"min": 10, "max": 60}} or keyed by field. */
typedef struct {
    uint16_t ecu;
    uint16_t did;
    cJSON   *range;
} limit_t;

static limit_t          *limits;
static uint16_t          n_limits;
static SemaphoreHandle_t points_lock;   /* guards points and limits */
static poll_stats_t      stats;
static volatile bool     running;
static volatile bool     paused;

static void free_points(void)
{
    for (uint16_t i = 0; i < n_points; i++) {
        o3e_codec_free(points[i].codec);
        free(points[i].last_raw);
    }
    free(points);
    points = NULL;
    n_points = 0;
}

static void free_limits(limit_t *l, uint16_t n)
{
    for (uint16_t i = 0; i < n; i++) {
        cJSON_Delete(l[i].range);
    }
    free(l);
}

/* Resolve {device} the way open3e's dev_of_addr() does: the user's key for
 * that address, falling back to the hex address. */
void poller_device_name(uint16_t ecu, char *out, size_t out_sz)
{
    snprintf(out, out_sz, "0x%03x", ecu);
    char *sys = app_config_read_file(CFG_SYSTEM_PATH);
    if (!sys) {
        return;
    }
    cJSON *root = cJSON_Parse(sys);
    free(sys);
    if (!root) {
        return;
    }
    const cJSON *dev;
    cJSON_ArrayForEach(dev, cJSON_GetObjectItem(root, "devices")) {
        const cJSON *addr = cJSON_GetObjectItem(dev, "addr");
        const cJSON *name = cJSON_GetObjectItem(dev, "name");
        if (cJSON_IsNumber(addr) && (uint16_t)addr->valuedouble == ecu &&
            cJSON_IsString(name)) {
            snprintf(out, out_sz, "%s", name->valuestring);
            break;
        }
    }
    cJSON_Delete(root);
}

bool poller_reload(void)
{
    char *raw = app_config_read_file(CFG_POINTS_PATH);
    cJSON *root = raw ? cJSON_Parse(raw) : NULL;
    free(raw);
    /* A missing or unreadable file is an empty selection, handled below like
     * any other so retained values of the previous selection get cleared. */
    int count = cJSON_IsArray(root) ? cJSON_GetArraySize(root) : 0;
    if (count > POLL_MAX_POINTS) {
        count = POLL_MAX_POINTS;
        ESP_LOGW(TAG, "selection truncated to %d datapoints", POLL_MAX_POINTS);
    }

    point_t *fresh = calloc((size_t)count ? (size_t)count : 1, sizeof(point_t));
    limit_t *fresh_limits = calloc((size_t)count ? (size_t)count : 1, sizeof(limit_t));
    if (!fresh || !fresh_limits) {
        free(fresh);
        free(fresh_limits);
        cJSON_Delete(root);
        return false;
    }

    uint16_t n = 0;
    uint16_t nl = 0;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    const cJSON *it;
    cJSON_ArrayForEach(it, root) {
        if (n >= count) {
            break;
        }
        /* The same file also holds the passively received energy-meter frames,
         * which carry a CAN-ID instead of an ECU and DID. Reading those fields
         * from such an entry used to dereference NULL and panic on boot. */
        if (!sel_is_datapoint(it)) {
            continue;
        }
        const cJSON *rng = cJSON_GetObjectItemCaseSensitive(it, "range");
        if (cJSON_IsObject(rng) && nl < count) {
            fresh_limits[nl].ecu = sel_u16(it, "ecu", 0);
            fresh_limits[nl].did = sel_u16(it, "did", 0);
            fresh_limits[nl].range = cJSON_Duplicate(rng, true);
            if (fresh_limits[nl].range) {
                nl++;
            }
        }
        if (!sel_enabled(it)) {
            continue;
        }
        point_t *p = &fresh[n];
        p->ecu = sel_u16(it, "ecu", 0);
        p->did = sel_u16(it, "did", 0);
        p->dlen = sel_u16(it, "len", 0);
        uint32_t iv = sel_u32(it, "interval", 60);
        p->interval_s = iv >= 1 ? iv : 60;
        const char *mode = sel_str(it, "mode");
        p->mode = (mode && strcmp(mode, "flat") == 0) ? PUB_MODE_FLAT : PUB_MODE_JSON;
        p->ha = sel_bool(it, "ha", false);
        p->retain = sel_bool(it, "retain", false);

        /* Compiling here rather than per poll is the whole point of the
         * two-stage codec: the polling loop never parses JSON or reads flash. */
        char *json = o3e_db_json(p->did, p->dlen);
        p->codec = json ? o3e_codec_compile(json) : NULL;
        free(json);
        if (!p->codec) {
            ESP_LOGW(TAG, "DID %u is not in the database, skipping", p->did);
            continue;
        }

        char device[48];
        poller_device_name(p->ecu, device, sizeof(device));
        mqtt_pub_topic(p->topic, sizeof(p->topic), p->ecu, p->did,
                       p->codec->id, device, sel_str(it, "topic"));

        /* Stagger the first read so a large selection does not fire every
         * request in the same tick. */
        p->next_due_ms = now + (uint32_t)n * 200;
        n++;
    }
    cJSON_Delete(root);

    xSemaphoreTake(points_lock, portMAX_DELAY);
    /* A retained value outlives its publisher on the broker. For every old
     * point that retained something, either hand its last payload to the
     * same point in the new selection, or clear what it left behind: removed,
     * disabled, retain switched off, or topic or mode changed, which all
     * mean the old topics will never be written again (#13). */
    for (uint16_t i = 0; i < n_points; i++) {
        point_t *o = &points[i];
        if (!o->retain) {
            continue;
        }
        point_t *same = NULL;
        for (uint16_t j = 0; j < n; j++) {
            point_t *f = &fresh[j];
            if (f->ecu == o->ecu && f->did == o->did && f->retain &&
                f->mode == o->mode && strcmp(f->topic, o->topic) == 0) {
                same = f;
                break;
            }
        }
        if (same) {
            same->last_raw = o->last_raw;
            same->last_len = o->last_len;
            o->last_raw = NULL;
        } else {
            mqtt_pub_clear(o->topic, o->codec, o->last_raw, o->last_len, o->mode);
        }
    }
    free_points();
    points = fresh;
    n_points = n;
    stats.active_points = n;
    free_limits(limits, n_limits);
    limits = fresh_limits;
    n_limits = nl;
    xSemaphoreGive(points_lock);

    if (n == 0) {
        ESP_LOGI(TAG, "no datapoints selected");
    } else {
        ESP_LOGI(TAG, "%u datapoints active", n);
    }
    /* The selection file also carries the energy-meter frames. */
    em380_reload();
    collect_reload();
    mqtt_pub_announce_discovery();
    return true;
}

/* The 4 KiB ISO-TP receive buffer lives on the heap, not on the polling task's
 * stack.
 *
 * On the stack it left almost nothing for the rest of the call chain -- and
 * that chain ends in o3e_codec_decode_json(), which recurses through nested
 * datapoint types. The result was a stack overflow in this task, which
 * FreeRTOS reports at the next context switch rather than at the call that
 * caused it. The scan task had the same buffer and was fixed earlier; this one
 * was missed. */
static uint8_t *poll_buf;

/* poll_task works on a copy of the point, so the payload is filed back into
 * the live entry by address; the selection may have changed meanwhile, in
 * which case there is nothing to remember. */
static void remember_raw(uint16_t ecu, uint16_t did, const uint8_t *raw, size_t n)
{
    if (n == 0 || n > UINT16_MAX) {
        return;
    }
    xSemaphoreTake(points_lock, portMAX_DELAY);
    for (uint16_t i = 0; i < n_points; i++) {
        point_t *p = &points[i];
        if (p->ecu != ecu || p->did != did || !p->retain) {
            continue;
        }
        if (!p->last_raw || p->last_len < n) {
            uint8_t *grown = heap_caps_realloc(p->last_raw, n,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!grown) {
                grown = realloc(p->last_raw, n);
            }
            if (!grown) {
                break;
            }
            p->last_raw = grown;
        }
        memcpy(p->last_raw, raw, n);
        p->last_len = (uint16_t)n;
        break;
    }
    xSemaphoreGive(points_lock);
}

static void poll_one(point_t *p)
{
    size_t n = 0;
    if (!poll_buf) {
        return;
    }
    uds_result_t r = can_read_did(p->ecu, p->did, poll_buf, ISOTP_MAX_PAYLOAD,
                                  &n, UDS_P2_MS);
    stats.polls++;
    if (r.err != UDS_OK) {
        stats.failures++;
        ESP_LOGD(TAG, "0x%03X.%u: %s", p->ecu, p->did, uds_strerror(r));
        return;
    }
    derived_feed(p->ecu, p->did, p->codec, poll_buf, n);
    if (mqtt_pub_value(p->topic, p->codec, poll_buf, n, p->mode, p->retain)) {
        stats.published++;
        if (p->retain) {
            remember_raw(p->ecu, p->did, poll_buf, n);
        }
    }
}

static void poll_task(void *arg)
{
    (void)arg;
    bool held_was = false;
    while (running) {
        if (paused) {
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }
        uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);

        /* Somebody else is programming a control unit (bus_guard.h). The bus
         * would refuse every request anyway; not asking keeps the failure
         * counter meaning what it says. */
        bool held = bus_guard_blocked(now);
        if (held != held_was) {
            held_was = held;
            if (held) {
                bus_guard_stats_t gs;
                bus_guard_stats(&gs, now);
                ESP_LOGW(TAG, "cyclic reading held: service 0x%02X seen on 0x%03X, "
                         "resuming after %u s of silence",
                         gs.last_sid, gs.last_id, (unsigned)(BUS_GUARD_HOLD_MS / 1000));
            } else {
                ESP_LOGW(TAG, "cyclic reading resumed");
                /* Everything is overdue by now; spread it out. */
                poller_refresh();
            }
        }
        if (held) {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        /* The lock is held only while picking the next due point; the CAN
         * request itself runs unlocked so a web UI save is never blocked
         * behind a bus timeout. */
        point_t due;
        bool have = false;
        xSemaphoreTake(points_lock, portMAX_DELAY);
        for (uint16_t i = 0; i < n_points; i++) {
            if ((int32_t)(now - points[i].next_due_ms) >= 0) {
                points[i].next_due_ms = now + points[i].interval_s * 1000;
                due = points[i];
                have = true;
                break;
            }
        }
        xSemaphoreGive(points_lock);

        if (have) {
            poll_one(&due);
            stats.last_poll_ms = now;
        } else {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
    vTaskDelete(NULL);
}

bool poller_start(void)
{
    if (!points_lock) {
        points_lock = xSemaphoreCreateMutex();
        if (!points_lock) {
            return false;
        }
    }
    if (!poll_buf) {
        poll_buf = malloc(ISOTP_MAX_PAYLOAD);
        if (!poll_buf) {
            ESP_LOGE(TAG, "no memory for the receive buffer");
            return false;
        }
    }
    poller_reload();
    running = true;
    /* The receive buffer is on the heap now, so this only has to cover the
     * call chain: UDS, ISO-TP, and a recursive codec decode. */
    return xTaskCreate(poll_task, "poll", 6144, NULL, 4, NULL) == pdPASS;
}

void poller_stop(void)
{
    running = false;
}

void poller_pause(bool p)
{
    paused = p;
    ESP_LOGI(TAG, "cyclic reading %s", p ? "paused" : "resumed");
}

bool poller_is_paused(void) { return paused; }

void poller_refresh(void)
{
    if (!points_lock) {
        return;
    }
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    xSemaphoreTake(points_lock, portMAX_DELAY);
    for (uint16_t i = 0; i < n_points; i++) {
        /* Staggered, so a large selection does not fire every request in the
         * same tick. */
        points[i].next_due_ms = now + (uint32_t)i * 200;
    }
    xSemaphoreGive(points_lock);
    ESP_LOGI(TAG, "%u datapoints scheduled for an immediate read", n_points);
}

void poller_stats(poll_stats_t *out) { *out = stats; }

char *poller_read_now(uint16_t ecu, uint16_t did, char *err, size_t err_sz)
{
    uint8_t *buf = malloc(ISOTP_MAX_PAYLOAD);
    if (!buf) {
        snprintf(err, err_sz, "out of memory");
        return NULL;
    }
    size_t n = 0;
    uds_result_t r = can_read_did(ecu, did, buf, ISOTP_MAX_PAYLOAD, &n, UDS_P2_MS);
    if (r.err != UDS_OK) {
        snprintf(err, err_sz, "%s", uds_strerror(r));
        free(buf);
        return NULL;
    }

    /* The response length decides which variant of the codec applies. */
    char *json = o3e_db_json(did, (uint16_t)n);
    o3e_node_t *node = json ? o3e_codec_compile(json) : NULL;
    free(json);
    if (!node) {
        /* Undocumented datapoint: show the bytes it actually returned. That is
         * both the proof it answered and the raw material for adding it to the
         * open3e database. */
        node = o3e_codec_raw((uint16_t)n, "Raw");
    }
    if (!node) {
        snprintf(err, err_sz, "out of memory");
        free(buf);
        return NULL;
    }
    char *out = o3e_codec_decode_json(node, buf, n);
    o3e_codec_free(node);
    free(buf);
    if (!out) {
        snprintf(err, err_sz, "could not decode the response");
    }
    return out;
}

/* Add the fields `want` does not mention, taken from the datapoint as it reads
 * right now. Only the top level is merged: a nested object given by the caller
 * is taken as complete, because a half-specified sub-structure is more likely a
 * mistake than an intention. */
static bool merge_current(const o3e_node_t *node, const uint8_t *raw, size_t n,
                          cJSON *want, char *err, size_t err_sz)
{
    if (!cJSON_IsObject(want)) {
        return true;   /* a scalar datapoint has nothing to merge */
    }
    char *now = o3e_codec_decode_json(node, raw, n);
    if (!now) {
        snprintf(err, err_sz, "cannot read the datapoint's current value");
        return false;
    }
    cJSON *cur = cJSON_Parse(now);
    free(now);
    if (!cur) {
        snprintf(err, err_sz, "the datapoint's current value is not readable");
        return false;
    }
    cJSON *it = NULL;
    cJSON_ArrayForEach(it, cur) {
        if (it->string && !cJSON_GetObjectItemCaseSensitive(want, it->string)) {
            cJSON_AddItemToObject(want, it->string, cJSON_Duplicate(it, true));
        }
    }
    cJSON_Delete(cur);
    return true;
}

/* The limit for one field: its own entry, else the one for "*". */
static const cJSON *limit_for(const cJSON *range, const char *field)
{
    const cJSON *by_field = field ? cJSON_GetObjectItemCaseSensitive(range, field) : NULL;
    if (cJSON_IsObject(by_field)) {
        return by_field;
    }
    const cJSON *any = cJSON_GetObjectItemCaseSensitive(range, "*");
    return cJSON_IsObject(any) ? any : NULL;
}

/* Every number the caller sent against the limits for its field. Checked on
 * the caller's value, before the current reading fills in the rest: the limit
 * is for the field being changed, and an unrelated field the plant itself
 * holds outside it must not block the write. */
static bool within_limits(const cJSON *range, const cJSON *value, const char *field,
                          char *err, size_t err_sz)
{
    if (cJSON_IsObject(value)) {
        const cJSON *it;
        cJSON_ArrayForEach(it, value) {
            if (!within_limits(range, it, it->string, err, err_sz)) {
                return false;
            }
        }
        return true;
    }
    if (!cJSON_IsNumber(value)) {
        return true;
    }
    const cJSON *lim = limit_for(range, field);
    if (!lim) {
        return true;
    }
    const cJSON *lo = cJSON_GetObjectItemCaseSensitive(lim, "min");
    const cJSON *hi = cJSON_GetObjectItemCaseSensitive(lim, "max");
    bool below = cJSON_IsNumber(lo) && value->valuedouble < lo->valuedouble;
    bool above = cJSON_IsNumber(hi) && value->valuedouble > hi->valuedouble;
    if (!below && !above) {
        return true;
    }
    char lo_s[24] = "", hi_s[24] = "";
    if (cJSON_IsNumber(lo)) {
        snprintf(lo_s, sizeof(lo_s), "%g", lo->valuedouble);
    }
    if (cJSON_IsNumber(hi)) {
        snprintf(hi_s, sizeof(hi_s), "%g", hi->valuedouble);
    }
    snprintf(err, err_sz, "%s%s%g is outside the limit %s..%s set for this datapoint",
             field ? field : "", field ? " = " : "", value->valuedouble, lo_s, hi_s);
    return false;
}

static bool limits_allow(uint16_t ecu, uint16_t did, const cJSON *value,
                         char *err, size_t err_sz)
{
    bool ok = true;
    xSemaphoreTake(points_lock, portMAX_DELAY);
    for (uint16_t i = 0; i < n_limits; i++) {
        if (limits[i].ecu == ecu && limits[i].did == did) {
            ok = within_limits(limits[i].range, value, NULL, err, err_sz);
            break;
        }
    }
    xSemaphoreGive(points_lock);
    return ok;
}

bool poller_write_now(uint16_t ecu, uint16_t did, const char *value_json,
                      bool force, char *err, size_t err_sz)
{
    sys_cfg_t sys;
    sys_cfg_get(&sys);
    if (!sys.write_enabled) {
        snprintf(err, err_sz, "writing is disabled in the system settings");
        return false;
    }

    /* Read first: the response length selects the codec variant, and it also
     * confirms the datapoint exists on this ECU before anything is written. */
    uint8_t *buf = malloc(ISOTP_MAX_PAYLOAD);
    if (!buf) {
        snprintf(err, err_sz, "out of memory");
        return false;
    }
    size_t n = 0;
    uds_result_t rr = can_read_did(ecu, did, buf, ISOTP_MAX_PAYLOAD, &n, UDS_P2_MS);
    if (rr.err != UDS_OK) {
        free(buf);
        snprintf(err, err_sz, "cannot read the datapoint first: %s", uds_strerror(rr));
        return false;
    }

    char *json = o3e_db_json(did, (uint16_t)n);
    o3e_node_t *node = json ? o3e_codec_compile(json) : NULL;
    free(json);
    if (!node) {
        /* No raw fallback on the write path: sending bytes whose meaning we do
         * not know to a heat pump is exactly the mistake worth preventing. */
        free(buf);
        snprintf(err, err_sz, "DID %u is not in the open3e database, so its "
                 "fields are unknown and it cannot be written", did);
        return false;
    }
    /* The database's own access flag is the second gate: the global switch says
     * writing is allowed at all, this says the datapoint accepts it. */
    if (node->acc != O3E_ACC_RW) {
        if (!force) {
            snprintf(err, err_sz, "%s is read-only in the open3e database",
                     node->id ? node->id : "this datapoint");
            o3e_codec_free(node);
            free(buf);
            return false;
        }
        ESP_LOGW(TAG, "forcing a write to 0x%03X.%u (%s), which the database "
                 "marks read-only", ecu, did, node->id ? node->id : "?");
    }

    cJSON *value = cJSON_Parse(value_json);
    if (!value) {
        snprintf(err, err_sz, "value is not valid JSON");
        o3e_codec_free(node);
        free(buf);
        return false;
    }

    /* The selection's own limits (#21), the third gate after the global
     * switch and the access flag. Not subject to `force`: the operator set
     * them for exactly the writes that bypass everything else. */
    if (!limits_allow(ecu, did, value, err, err_sz)) {
        cJSON_Delete(value);
        o3e_codec_free(node);
        free(buf);
        return false;
    }

    /* Fill in whatever the caller left out from the datapoint's current value.
     *
     * Encoding a complex type needs every field, so without this a caller has
     * to restate fields it does not care about -- including ones the database
     * only knows as "Unknown1". That makes a single-value control impossible:
     * a Home Assistant select can send the ventilation stage and nothing else.
     * The read above already happened to pick the codec variant, so merging
     * costs no extra traffic. */
    if (!merge_current(node, buf, n, value, err, err_sz)) {
        cJSON_Delete(value);
        o3e_codec_free(node);
        free(buf);
        return false;
    }
    free(buf);

    uint8_t payload[UDS_MAX_WRITE];
    bool ok = o3e_codec_encode(node, value, payload, sizeof(payload), err, err_sz);
    cJSON_Delete(value);
    uint16_t len = node->len;
    o3e_codec_free(node);
    if (!ok) {
        return false;
    }

    uds_result_t wr = can_write_did(ecu, did, payload, len, UDS_P2_MS);
    if (wr.err != UDS_OK) {
        snprintf(err, err_sz, "%s", uds_strerror(wr));
        return false;
    }
    ESP_LOGI(TAG, "wrote 0x%03X.%u", ecu, did);
    return true;
}
