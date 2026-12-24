/* The Home Assistant discovery payloads, built on a workstation.
 *
 * This is the part of the firmware whose failures are silent: an entity that
 * never appears looks exactly like a datapoint that has none. Three separate
 * faults reached a real installation before this test existed -- an enum leaf
 * pointed at a topic that never carries a value, a control that was never
 * published because a setting was blank, and a stack overflow that stopped
 * publishing halfway. All three are cheap to catch here and expensive to
 * diagnose on a device.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "../main/app_config.h"
#include "../main/contact.h"
#include "../main/onewire.h"
#include "../main/ha_disco.h"
#include "../main/mqtt_pub.h"
#include "../main/o3e_db.h"

/* ---- the world the discovery code talks to ---- */

static mqtt_cfg_t g_cfg;
static sys_cfg_t  g_sys;
static char      *g_points;

typedef struct { char *topic; char *payload; } msg_t;
static msg_t  g_msgs[512];
static size_t g_n;

/* The discovery code only reads grid_hold's caps; the module itself is not
 * linked here, so its state accessor is stubbed. */
void grid_hold_status(void *out) { (void)out; }

int esp_read_mac(uint8_t *out, int t)
{
    (void)t;
    static const uint8_t mac[6] = { 0xAA, 0xBB, 0xCC, 0x11, 0x22, 0x33 };
    memcpy(out, mac, 6);
    return 0;
}

/* The 1-Wire task is not linked; the probes it would have found are set by
 * the test. */
static onewire_probe_t g_ow[ONEWIRE_MAX_PROBES];
static int             g_ow_n;
int onewire_probes(int idx, onewire_probe_t *out, int max)
{
    if (idx != 1) {
        return 0;
    }
    int n = g_ow_n < max ? g_ow_n : max;
    memcpy(out, g_ow, (size_t)n * sizeof(*out));
    return n;
}

void mqtt_cfg_get(mqtt_cfg_t *out) { *out = g_cfg; }

static void set_probe_pin(void);
void sys_cfg_get(sys_cfg_t *out) { *out = g_sys; }
bool mqtt_pub_connected(void) { return true; }

bool mqtt_pub_raw(const char *topic, const char *payload, bool retain)
{
    (void)retain;
    if (g_n < sizeof(g_msgs) / sizeof(g_msgs[0])) {
        g_msgs[g_n].topic = strdup(topic);
        g_msgs[g_n].payload = strdup(payload);
        g_n++;
    }
    return true;
}

/* Same expansion the firmware does for {didName} and {device}/{didName}. */
void mqtt_pub_topic(char *out, size_t out_sz, uint16_t ecu, uint16_t did,
                    const char *did_name, const char *device,
                    const char *suffix_override)
{
    (void)ecu; (void)did;
    if (suffix_override && suffix_override[0]) {
        snprintf(out, out_sz, "%s/%s", g_cfg.base_topic, suffix_override);
    } else if (strcmp(g_cfg.format, "{device}/{didName}") == 0) {
        snprintf(out, out_sz, "%s/%s/%s", g_cfg.base_topic, device ? device : "",
                 did_name ? did_name : "");
    } else {
        snprintf(out, out_sz, "%s/%s", g_cfg.base_topic, did_name ? did_name : "");
    }
}

/* The device name the poller would use for {device}. */
void poller_device_name(uint16_t ecu, char *out, size_t out_sz)
{
    snprintf(out, out_sz, "Dev_%03X", ecu);
}

/* The scan result, NULL until a test sets one: no system.json. */
static const char *g_system;
char *app_config_read_file(const char *path)
{
    const char *tail = strrchr(path, '/');
    if (tail && strcmp(tail, "/system.json") == 0) {
        return g_system ? strdup(g_system) : NULL;
    }
    return g_points ? strdup(g_points) : NULL;
}

/* The record of what was announced: absent until a test stores one, the
 * state of a gateway updated from a firmware without it. */
static uint8_t g_ledger[256];
static size_t g_ledger_len;
static int g_ledger_writes;
bool app_config_ha_ledger_get(uint8_t *out, size_t len)
{
    if (g_ledger_len != len) {
        return false;
    }
    memcpy(out, g_ledger, len);
    return true;
}
bool app_config_ha_ledger_set(const uint8_t *in, size_t len)
{
    memcpy(g_ledger, in, len);
    g_ledger_len = len;
    g_ledger_writes++;
    return true;
}

/* The selection helpers live in app_config.c next to NVS and LittleFS; only
 * these few lines of them matter here. */
bool sel_is_datapoint(const struct cJSON *e)
{
    const cJSON *t = cJSON_GetObjectItemCaseSensitive((const cJSON *)e, "type");
    if (cJSON_IsString(t) && t->valuestring && strcmp(t->valuestring, "em380") == 0) {
        return false;
    }
    return cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive((const cJSON *)e, "ecu"))
        && cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive((const cJSON *)e, "did"));
}
bool sel_enabled(const struct cJSON *e)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive((const cJSON *)e, "enabled");
    return !v || cJSON_IsTrue(v);
}
bool sel_bool(const struct cJSON *e, const char *k, bool dflt)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive((const cJSON *)e, k);
    return cJSON_IsBool(v) ? cJSON_IsTrue(v) : dflt;
}
uint16_t sel_u16(const struct cJSON *e, const char *k, uint16_t dflt)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive((const cJSON *)e, k);
    return cJSON_IsNumber(v) ? (uint16_t)v->valuedouble : dflt;
}
const char *sel_str(const struct cJSON *e, const char *k)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive((const cJSON *)e, k);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

/* ---- checks ---- */

static int fail;
static void ok(const char *what, int cond, const char *detail)
{
    if (!cond) {
        fail++;
        printf("  FAIL %-46s %s\n", what, detail ? detail : "");
    }
}

static const msg_t *find(const char *topic)
{
    for (size_t i = 0; i < g_n; i++) {
        if (strcmp(g_msgs[i].topic, topic) == 0) {
            return &g_msgs[i];
        }
    }
    return NULL;
}

static void reset(const char *points, const char *cmnd, const char *mode)
{
    for (size_t i = 0; i < g_n; i++) { free(g_msgs[i].topic); free(g_msgs[i].payload); }
    g_n = 0;
    free(g_points);
    g_points = points ? strdup(points) : NULL;
    memset(&g_cfg, 0, sizeof(g_cfg));
    memset(&g_sys, 0, sizeof(g_sys));
    g_cfg.enabled = true;
    g_cfg.ha_discovery = true;
    snprintf(g_cfg.base_topic, sizeof(g_cfg.base_topic), "open3e-vent");
    snprintf(g_cfg.ha_prefix, sizeof(g_cfg.ha_prefix), "homeassistant");
    snprintf(g_cfg.format, sizeof(g_cfg.format), "{didName}");
    snprintf(g_cfg.cmnd_topic, sizeof(g_cfg.cmnd_topic), "%s", cmnd);
    (void)mode;
}

/* 533 is writable and its Acutual field is a byte value: the exact datapoint a
 * ventilation unit is operated by. */
#define POINTS_533 "[{\"ecu\":1664,\"did\":533,\"len\":2,\"enabled\":true," \
                   "\"interval\":60,\"mode\":\"%s\",\"topic\":\"\",\"ha\":true}]"
#define POINTS_327 "[{\"ecu\":1664,\"did\":327,\"len\":9,\"enabled\":true," \
                   "\"interval\":60,\"mode\":\"%s\",\"topic\":\"\",\"ha\":true}]"

static void set_probe_pin(void)
{
    g_sys.contact[1].enabled = true;
    g_sys.contact[1].mode = CONTACT_MODE_ONEWIRE;
    snprintf(g_sys.contact[1].name, sizeof(g_sys.contact[1].name), "Speicher oben");
}

int main(int argc, char **argv)
{
    if (!o3e_db_open(argc > 1 ? argv[1] : "data/o3edb.bin")) {
        fprintf(stderr, "cannot open the datapoint database\n");
        return 1;
    }
    char points[512];
    const msg_t *m;

    /* --- a writable datapoint gets a control, in both publishing modes --- */
    for (const char *mode = "flat";; mode = "json") {
        snprintf(points, sizeof(points), POINTS_533, mode);
        reset(points, "open3e-vent/cmnd", mode);
        ha_disco_publish_all();

        int sensors = 0, controls = 0;
        ha_disco_counts(&sensors, &controls);
        char d[96];
        snprintf(d, sizeof(d), "mode=%s: %d sensors, %d controls", mode, sensors, controls);
        ok("writable datapoint yields a control", controls >= 1, d);

        m = find("homeassistant/number/open3e_112233/680_533_Acutual_set/config");
        ok("control config on the expected topic", m != NULL, d);
        if (m) {
            cJSON *j = cJSON_Parse(m->payload);
            ok("control payload is valid JSON", j != NULL, m->payload);
            if (j) {
                const cJSON *ct = cJSON_GetObjectItem(j, "command_topic");
                ok("command_topic is the configured one",
                   cJSON_IsString(ct) && strcmp(ct->valuestring, "open3e-vent/cmnd") == 0,
                   m->payload);
                const cJSON *tp = cJSON_GetObjectItem(j, "command_template");
                ok("command_template present", cJSON_IsString(tp), m->payload);
                if (cJSON_IsString(tp)) {
                    /* Substitute the way Home Assistant does, then insist the
                     * result is the command this gateway actually accepts. */
                    char filled[512], *w = filled;
                    for (const char *p = tp->valuestring; *p && w < filled + sizeof(filled) - 8; ) {
                        if (strncmp(p, "{{ value }}", 11) == 0) { *w++ = '4'; p += 11; }
                        else { *w++ = *p++; }
                    }
                    *w = '\0';
                    cJSON *c = cJSON_Parse(filled);
                    ok("rendered command is valid JSON", c != NULL, filled);
                    if (c) {
                        const cJSON *data = cJSON_GetObjectItem(c, "data");
                        const cJSON *did = data ? cJSON_GetObjectItem(data, "533") : NULL;
                        const cJSON *fld = did ? cJSON_GetObjectItem(did, "Acutual") : NULL;
                        ok("rendered command sets the right field",
                           cJSON_IsNumber(fld) && fld->valuedouble == 4, filled);
                        cJSON_Delete(c);
                    }
                }
                const cJSON *mx = cJSON_GetObjectItem(j, "max");
                ok("range comes from the field width, not HA's 0..100",
                   cJSON_IsNumber(mx) && mx->valuedouble == 255, m->payload);
                cJSON_Delete(j);
            }
        }
        if (strcmp(mode, "json") == 0) {
            break;
        }
    }

    /* --- an empty command topic must not silently swallow every control --- */
    snprintf(points, sizeof(points), POINTS_533, "flat");
    reset(points, "", "flat");
    ha_disco_publish_all();
    {
        int sensors = 0, controls = 0;
        ha_disco_counts(&sensors, &controls);
        char d[96];
        snprintf(d, sizeof(d), "%d sensors, %d controls", sensors, controls);
        ok("without a command topic: sensors still published", sensors > 0, d);
        ok("without a command topic: no controls, and it is countable",
           controls == 0, d);
    }

    /* --- an enum leaf is an object on the wire, not a scalar --- */
    snprintf(points, sizeof(points), POINTS_327, "flat");
    reset(points, "open3e-vent/cmnd", "flat");
    ha_disco_publish_all();
    m = find("homeassistant/sensor/open3e_112233/680_327_Error/config");
    ok("enum leaf is announced", m != NULL, NULL);
    if (m) {
        cJSON *j = cJSON_Parse(m->payload);
        const cJSON *st = j ? cJSON_GetObjectItem(j, "state_topic") : NULL;
        ok("enum sensor points at the Text sub-topic, which is what flat mode fills",
           cJSON_IsString(st)
             && strcmp(st->valuestring,
                       "open3e-vent/OutdoorAirTemperatureSensor/Error/Text") == 0,
           cJSON_IsString(st) ? st->valuestring : "(none)");
        cJSON_Delete(j);
    }
    /* {device} in the topic format: the state topic must carry the same
     * device name the poller publishes under, not an empty segment (#37). */
    reset(points, "open3e-vent/cmnd", "flat");
    snprintf(g_cfg.format, sizeof(g_cfg.format), "{device}/{didName}");
    ha_disco_publish_all();
    m = find("homeassistant/sensor/open3e_112233/680_327_Error/config");
    if (m) {
        cJSON *j = cJSON_Parse(m->payload);
        const cJSON *st = j ? cJSON_GetObjectItem(j, "state_topic") : NULL;
        ok("{device} in the format is filled in the state topic",
           cJSON_IsString(st)
             && strcmp(st->valuestring,
                       "open3e-vent/Dev_680/OutdoorAirTemperatureSensor/Error/Text") == 0,
           cJSON_IsString(st) ? st->valuestring : "(none)");
        cJSON_Delete(j);
    } else {
        ok("{device} in the format is filled in the state topic", false, "not announced");
    }
    reset(points, "open3e-vent/cmnd", "flat");
    ha_disco_publish_all();

    /* The entity id is fixed from the base topic and the name, so renaming
     * the device or giving it an area in Home Assistant no longer changes
     * the id of datapoints added later (#27). */
    m = find("homeassistant/sensor/open3e_112233/680_327_Error/config");
    if (m) {
        cJSON *j = cJSON_Parse(m->payload);
        const cJSON *e = j ? cJSON_GetObjectItem(j, "default_entity_id") : NULL;
        ok("a datapoint carries default_entity_id from base topic and name",
           cJSON_IsString(e)
             && strcmp(e->valuestring, "sensor.open3e_vent_outdoorairtemperaturesensor_error") == 0,
           cJSON_IsString(e) ? e->valuestring : m->payload);
        cJSON_Delete(j);
    }
    m = find("homeassistant/sensor/open3e_112233/680_327_Actual/config");
    if (m) {
        cJSON *j = cJSON_Parse(m->payload);
        const cJSON *u = j ? cJSON_GetObjectItem(j, "unit_of_measurement") : NULL;
        ok("temperature carries the unit the overrides fill in",
           cJSON_IsString(u) && strcmp(u->valuestring, "°C") == 0,
           cJSON_IsString(u) ? u->valuestring : "(none)");
        const cJSON *sc = j ? cJSON_GetObjectItem(j, "state_class") : NULL;
        ok("a measurement is a measurement",
           cJSON_IsString(sc) && strcmp(sc->valuestring, "measurement") == 0, NULL);
        cJSON_Delete(j);
    } else {
        ok("temperature leaf is announced", 0, NULL);
    }

    /* --- open3e labels the pressure sensors hPa, the values are in bar (#25) --- */
    {
        static const int press[] = { 318, 322, 325 };
        for (size_t i = 0; i < sizeof(press) / sizeof(press[0]); i++) {
            char topic[96];
            snprintf(points, sizeof(points),
                     "[{\"ecu\":1664,\"did\":%d,\"len\":9,\"enabled\":true,"
                     "\"interval\":60,\"mode\":\"flat\",\"topic\":\"\",\"ha\":true}]",
                     press[i]);
            reset(points, "open3e-vent/cmnd", "flat");
            ha_disco_publish_all();
            snprintf(topic, sizeof(topic),
                     "homeassistant/sensor/open3e_112233/680_%d_Actual/config", press[i]);
            m = find(topic);
            cJSON *j = m ? cJSON_Parse(m->payload) : NULL;
            const cJSON *u = j ? cJSON_GetObjectItem(j, "unit_of_measurement") : NULL;
            const cJSON *dc = j ? cJSON_GetObjectItem(j, "device_class") : NULL;
            ok("pressure sensor is announced in bar",
               cJSON_IsString(u) && strcmp(u->valuestring, "bar") == 0,
               cJSON_IsString(u) ? u->valuestring : topic);
            ok("and keeps the pressure device class",
               cJSON_IsString(dc) && strcmp(dc->valuestring, "pressure") == 0, NULL);
            cJSON_Delete(j);
        }
    }

    /* --- the heating curve is writable although open3e says read-only --- */
    reset("[{\"ecu\":1664,\"did\":880,\"len\":4,\"enabled\":true,\"interval\":60,"
          "\"mode\":\"flat\",\"topic\":\"\",\"ha\":true,"
          "\"range\":{\"Gradient\":{\"min\":0.2,\"max\":3.5}}}]",
          "open3e-vent/cmnd", "flat");
    ha_disco_publish_all();
    m = find("homeassistant/number/open3e_112233/680_880_Gradient_set/config");
    ok("heating curve gradient gets a control", m != NULL, NULL);
    if (m) {
        cJSON *j = cJSON_Parse(m->payload);
        const cJSON *mn = j ? cJSON_GetObjectItem(j, "min") : NULL;
        const cJSON *mx = j ? cJSON_GetObjectItem(j, "max") : NULL;
        ok("with the range of the selection",
           cJSON_IsNumber(mn) && mn->valuedouble > 0.19 && mn->valuedouble < 0.21
             && cJSON_IsNumber(mx) && mx->valuedouble == 3.5, m->payload);
        cJSON_Delete(j);
    }
    ok("and so does the level",
       find("homeassistant/number/open3e_112233/680_880_Level_set/config") != NULL, NULL);

    /* --- an operator's range narrows the number, in HA's own min/max --- */
    reset("[{\"ecu\":1664,\"did\":533,\"len\":2,\"enabled\":true,\"interval\":60,"
          "\"mode\":\"flat\",\"topic\":\"\",\"ha\":true,"
          "\"range\":{\"*\":{\"min\":1,\"max\":4}}}]", "open3e-vent/cmnd", "flat");
    ha_disco_publish_all();
    m = find("homeassistant/number/open3e_112233/680_533_Acutual_set/config");
    ok("a ranged number is still a number", m != NULL, NULL);
    if (m) {
        cJSON *j = cJSON_Parse(m->payload);
        const cJSON *mn = j ? cJSON_GetObjectItem(j, "min") : NULL;
        const cJSON *mx = j ? cJSON_GetObjectItem(j, "max") : NULL;
        ok("min and max come from the selection's range (#21)",
           cJSON_IsNumber(mn) && mn->valuedouble == 1
             && cJSON_IsNumber(mx) && mx->valuedouble == 4, m->payload);
        cJSON_Delete(j);
    }
    /* A range for some other field leaves this one at its full width, and a
     * bound beyond the field's width is not widened to. */
    reset("[{\"ecu\":1664,\"did\":533,\"len\":2,\"enabled\":true,\"interval\":60,"
          "\"mode\":\"flat\",\"topic\":\"\",\"ha\":true,"
          "\"range\":{\"Other\":{\"max\":4},\"Acutual\":{\"max\":999}}}]",
          "open3e-vent/cmnd", "flat");
    ha_disco_publish_all();
    m = find("homeassistant/number/open3e_112233/680_533_Acutual_set/config");
    if (m) {
        cJSON *j = cJSON_Parse(m->payload);
        const cJSON *mx = j ? cJSON_GetObjectItem(j, "max") : NULL;
        ok("a range cannot widen a field beyond its width",
           cJSON_IsNumber(mx) && mx->valuedouble == 255, m->payload);
        cJSON_Delete(j);
    } else {
        ok("ranged control announced", 0, NULL);
    }

    /* --- labels turn a bare number into a named choice, both ways --- */
    reset("[{\"ecu\":1664,\"did\":437,\"len\":2,\"enabled\":true,\"interval\":60,"
          "\"mode\":\"flat\",\"topic\":\"\",\"ha\":true,"
          "\"labels\":{\"*\":{\"0\":\"geschlossen\",\"1\":\"offen\","
          "\"2\":\"automatisch\"}}}]", "open3e-vent/cmnd", "flat");
    ha_disco_publish_all();

    if (getenv("DUMP")) {
        for (size_t i = 0; i < g_n; i++) printf("    %s\n", g_msgs[i].topic);
    }
    m = find("homeassistant/select/open3e_112233/680_437_BypassStatus_set/config");
    ok("a labelled number becomes a select, not a spin box", m != NULL, NULL);
    if (m) {
        cJSON *j = cJSON_Parse(m->payload);
        ok("labelled control payload is valid JSON", j != NULL, m->payload);
        if (j) {
            const cJSON *opts = cJSON_GetObjectItem(j, "options");
            ok("options are the labels", cJSON_IsArray(opts)
                 && cJSON_GetArraySize(opts) == 3
                 && strcmp(cJSON_GetArrayItem(opts, 0)->valuestring, "geschlossen") == 0
                 && strcmp(cJSON_GetArrayItem(opts, 2)->valuestring, "automatisch") == 0,
               m->payload);
            ok("a labelled select has no numeric range",
               cJSON_GetObjectItem(j, "max") == NULL, m->payload);

            /* Home Assistant sends the word; the bus must receive the number. */
            const cJSON *tp = cJSON_GetObjectItem(j, "command_template");
            ok("command_template maps the word back to its number",
               cJSON_IsString(tp)
                 && strstr(tp->valuestring, "'automatisch': 2") != NULL
                 && strstr(tp->valuestring, "{{ m[value] }}") != NULL,
               cJSON_IsString(tp) ? tp->valuestring : "(none)");

            /* And the reading must show the word, not the digit. */
            const cJSON *vt = cJSON_GetObjectItem(j, "value_template");
            ok("value_template maps the number to its word",
               cJSON_IsString(vt)
                 && strstr(vt->valuestring, "'2': 'automatisch'") != NULL
                 && strstr(vt->valuestring, "m.get(v, v)") != NULL,
               cJSON_IsString(vt) ? vt->valuestring : "(none)");
            cJSON_Delete(j);
        }
    }
    /* A discovery config is retained. Publishing the select is not enough --
       the number's config would keep being handed to Home Assistant until it
       is overwritten with an empty payload, and the entity would never change
       kind. This is what made entering labels look like it did nothing. */
    m = find("homeassistant/number/open3e_112233/680_437_BypassStatus_set/config");
    ok("the number's config is retracted, not merely abandoned",
       m != NULL && m->payload[0] == '\0',
       m ? (m->payload[0] ? m->payload : "(empty)") : "(never published)");

    /* --- DHW on/off (531): the select sends Mode along with State (#40) --- */
    reset("[{\"ecu\":1664,\"did\":531,\"len\":2,\"enabled\":true,\"interval\":60,"
          "\"mode\":\"flat\",\"topic\":\"\",\"ha\":true}]", "open3e-vent/cmnd", "flat");
    ha_disco_publish_all();
    m = find("homeassistant/select/open3e_112233/680_531_State_set/config");
    ok("531 State is a select", m != NULL, NULL);
    if (m) {
        cJSON *j = cJSON_Parse(m->payload);
        const cJSON *tp = j ? cJSON_GetObjectItem(j, "command_template") : NULL;
        ok("531 command_template present", cJSON_IsString(tp), m->payload);
        if (cJSON_IsString(tp)) {
            /* Render as Home Assistant would, for both an off and an on choice. */
            static const struct { const char *opt; int mode; } cases[] = {
                { "Off", 0 }, { "Hot water", 1 },
            };
            for (size_t k = 0; k < 2; k++) {
                char filled[512], *w = filled;
                const char *mexpr = "{{ 0 if value == 'Off' else 1 }}";
                for (const char *p = tp->valuestring; *p && w < filled + sizeof(filled) - 16; ) {
                    if (strncmp(p, "{{ value }}", 11) == 0) {
                        w += snprintf(w, 16, "%s", cases[k].opt); p += 11;
                    } else if (strncmp(p, mexpr, strlen(mexpr)) == 0) {
                        *w++ = (char)('0' + cases[k].mode); p += strlen(mexpr);
                    } else {
                        *w++ = *p++;
                    }
                }
                *w = '\0';
                cJSON *c = cJSON_Parse(filled);
                const cJSON *data = c ? cJSON_GetObjectItem(c, "data") : NULL;
                const cJSON *v = data ? cJSON_GetObjectItem(data, "531") : NULL;
                const cJSON *mo = v ? cJSON_GetObjectItem(v, "Mode") : NULL;
                const cJSON *st = v ? cJSON_GetObjectItem(v, "State") : NULL;
                ok("531 command carries Mode and State",
                   cJSON_IsNumber(mo) && mo->valueint == cases[k].mode &&
                   cJSON_IsString(st) && strcmp(st->valuestring, cases[k].opt) == 0,
                   filled);
                cJSON_Delete(c);
            }
        }
        cJSON_Delete(j);
    }
    /* Mode on its own is still a plain number, without the extra field. */
    m = find("homeassistant/number/open3e_112233/680_531_Mode_set/config");
    ok("531 Mode keeps its own number control",
       m != NULL && strstr(m->payload, "'Off'") == NULL, m ? m->payload : "(none)");

    /* --- without a battery storage, no grid entities (#27) --- */
    snprintf(points, sizeof(points), POINTS_533, "flat");
    reset(points, "open3e-vent/cmnd", "flat");
    g_system = "{\"devices\": [{\"addr\": 1664, \"prop\": \"HPMUMASTER\"}]}";
    ha_disco_publish_all();
    m = find("homeassistant/switch/open3e_112233/grid_hold/config");
    ok("without a storage, grid charging is retracted",
       m != NULL && m->payload[0] == '\0', m ? m->payload : "(never published)");
    m = find("homeassistant/select/open3e_112233/storage_mode/config");
    ok("and so is the storage mode",
       m != NULL && m->payload[0] == '\0', m ? m->payload : "(never published)");

    /* --- with a Vitocharge in the scan, the grid hold announces itself,
     *     and its templates must be usable --- */
    reset(points, "open3e-vent/cmnd", "flat");
    g_system = "{\"devices\": [{\"addr\": 1664, \"prop\": \"HPMUMASTER\"},"
               " {\"addr\": 1736, \"prop\": \"EMCUMASTER\"}]}";
    ha_disco_publish_all();

    struct { const char *topic; const char *what; } want[] = {
        { "homeassistant/switch/open3e_112233/grid_hold/config",     "Schalter" },
        { "homeassistant/number/open3e_112233/grid_power/config",    "Leistung" },
        { "homeassistant/number/open3e_112233/grid_minutes/config",  "Dauer" },
        { "homeassistant/sensor/open3e_112233/grid_remaining/config","Restzeit" },
        { "homeassistant/select/open3e_112233/storage_mode/config", "Betriebsart" },
        { "homeassistant/sensor/open3e_112233/storage_remaining/config",
          "Betriebsart Restzeit" },
    };
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        m = find(want[i].topic);
        ok("grid entity announced", m != NULL, want[i].what);
        if (!m) {
            continue;
        }
        cJSON *j = cJSON_Parse(m->payload);
        ok("grid entity payload is valid JSON", j != NULL, m->payload);
        if (!j) {
            continue;
        }
        const cJSON *st = cJSON_GetObjectItem(j, "state_topic");
        ok("grid entity reads the hold's own topic",
           cJSON_IsString(st) && strcmp(st->valuestring, "open3e-vent/hold") == 0,
           cJSON_IsString(st) ? st->valuestring : "(none)");
        /* Whatever the entity sends must be a command this gateway accepts. */
        for (const char *key = "payload_on";; key = "command_template") {
            const cJSON *p = cJSON_GetObjectItem(j, key);
            if (cJSON_IsString(p)) {
                char filled[512], *w = filled;
                for (const char *q = p->valuestring;
                     *q && w < filled + sizeof(filled) - 8; ) {
                    if (strncmp(q, "{{ value }}", 11) == 0) { *w++ = '9'; q += 11; }
                    else { *w++ = *q++; }
                }
                *w = '\0';
                cJSON *c = cJSON_Parse(filled);
                ok("grid command renders to valid JSON", c != NULL, filled);
                if (c) {
                    /* Whichever entity it is, the command has to name a mode
                       the command listener actually dispatches on. */
                    const cJSON *md = cJSON_GetObjectItem(c, "mode");
                    ok("command names a mode this gateway dispatches",
                       cJSON_IsString(md)
                         && (strcmp(md->valuestring, "grid") == 0
                          || strcmp(md->valuestring, "storage") == 0),
                       filled);
                    cJSON_Delete(c);
                }
            }
            if (strcmp(key, "command_template") == 0) {
                break;
            }
        }
        cJSON_Delete(j);
    }

    m = find("homeassistant/select/open3e_112233/storage_mode/config");
    if (m) {
        cJSON *j = cJSON_Parse(m->payload);
        const cJSON *opts = j ? cJSON_GetObjectItem(j, "options") : NULL;
        ok("storage mode offers all four states",
           cJSON_IsArray(opts) && cJSON_GetArraySize(opts) == 4
             && strcmp(cJSON_GetArrayItem(opts, 0)->valuestring, "normal") == 0
             && strcmp(cJSON_GetArrayItem(opts, 1)->valuestring, "steht still") == 0,
           m->payload);
        cJSON_Delete(j);
    }

    /* --- a heating curve's picture: image entity, raw and Base64 --- */
    reset("[]", "open3e-vent/cmnd", "flat");
    ha_disco_curve_image(2, "Fu\xc3\x9f""boden", "<svg/>");
    m = find("open3e-vent/curve/2");
    ok("curve picture is published", m && strcmp(m->payload, "<svg/>") == 0, NULL);
    m = find("open3e-vent/curve/2/b64");
    ok("and Base64-coded next to it", m && strcmp(m->payload, "PHN2Zy8+") == 0,
       m ? m->payload : "(none)");
    m = find("homeassistant/image/open3e_112233/curve_2/config");
    ok("curve image is announced", m != NULL, NULL);
    if (m) {
        cJSON *j = cJSON_Parse(m->payload);
        const cJSON *nm = j ? cJSON_GetObjectItem(j, "name") : NULL;
        const cJSON *it = j ? cJSON_GetObjectItem(j, "image_topic") : NULL;
        const cJSON *ct = j ? cJSON_GetObjectItem(j, "content_type") : NULL;
        ok("named after the circuit",
           cJSON_IsString(nm) && strcmp(nm->valuestring, "Heizkennlinie Fu\xc3\x9f""boden") == 0,
           m->payload);
        ok("pointing at the picture",
           cJSON_IsString(it) && strcmp(it->valuestring, "open3e-vent/curve/2") == 0
             && cJSON_IsString(ct) && strcmp(ct->valuestring, "image/svg+xml") == 0,
           m->payload);
        cJSON_Delete(j);
    }
    reset("[]", "open3e-vent/cmnd", "flat");
    ha_disco_curve_image(2, NULL, "<svg/>");
    m = find("homeassistant/image/open3e_112233/curve_2/config");
    ok("a circuit without a name is numbered",
       m && strstr(m->payload, "\"Heizkennlinie Heizkreis 2\"") != NULL, m ? m->payload : "");
    reset("[]", "open3e-vent/cmnd", "flat");
    ok("retracting reports that it went out", ha_disco_curve_image(2, NULL, NULL), NULL);
    m = find("homeassistant/image/open3e_112233/curve_2/config");
    ok("a deselected curve retracts its entity", m && m->payload[0] == '\0', NULL);
    m = find("open3e-vent/curve/2");
    ok("and its picture", m && m->payload[0] == '\0', NULL);
    m = find("open3e-vent/curve/2/b64");
    ok("in both forms", m && m->payload[0] == '\0', NULL);
    reset("[]", "open3e-vent/cmnd", "flat");
    ok("there is no ninth circuit", !ha_disco_curve_image(9, NULL, "<svg/>")
       && find("open3e-vent/curve/9") == NULL, NULL);

    /* --- only what was announced is taken back --- */
    {
        /* A fresh gateway: a ledger exists and is empty. */
        static const uint8_t none[128];
        app_config_ha_ledger_set(none, sizeof(none));
        ha_disco_ledger_reload();
        reset("[]", "open3e-vent/cmnd", "flat");
        ha_disco_clear_all();
        ok("nothing announced, nothing taken back", g_n == 0,
           g_n ? g_msgs[0].topic : NULL);

        snprintf(points, sizeof(points), POINTS_533, "flat");
        reset(points, "open3e-vent/cmnd", "flat");
        ha_disco_publish_all();
        size_t announced = 0, empties = 0;
        for (size_t i = 0; i < g_n; i++) {
            if (g_msgs[i].payload[0]) announced++; else empties++;
        }
        ok("announcing sends no retraction for what never existed",
           announced > 0 && empties == 0, NULL);

        reset(points, "open3e-vent/cmnd", "flat");
        ha_disco_clear_all();
        size_t taken = 0, full = 0;
        for (size_t i = 0; i < g_n; i++) {
            if (g_msgs[i].payload[0]) full++; else taken++;
        }
        ok("a clear takes back at least what was announced",
           full == 0 && taken >= announced, NULL);

        reset(points, "open3e-vent/cmnd", "flat");
        ha_disco_clear_all();
        ok("and a second clear is silent", g_n == 0, g_n ? g_msgs[0].topic : NULL);

        /* Back to "no ledger" for the tests that follow. */
        g_ledger_len = 0;
        ha_disco_ledger_reload();
    }

    /* --- a boiler's flame goes grey in the picture while the burner is off --- */
    reset("<svg><path class=\"sym flame\"/></svg>", "open3e-vent/cmnd", "flat");
    ha_disco_plant_burner(0);
    m = find("open3e-vent/plant/svg");
    ok("burner off restyles the flame",
       m && strstr(m->payload, ".flame{stroke:#6b7280}") != NULL
         && strstr(m->payload, "</style></svg>") != NULL, m ? m->payload : "(none)");
    reset("<svg><path class=\"sym flame\"/></svg>", "open3e-vent/cmnd", "flat");
    ha_disco_plant_burner(0);
    ok("an unchanged burner state publishes nothing", find("open3e-vent/plant/svg") == NULL, NULL);
    ha_disco_plant_burner(1);
    m = find("open3e-vent/plant/svg");
    ok("burner on leaves the picture as stored",
       m && strstr(m->payload, "#6b7280") == NULL, m ? m->payload : "(none)");
    ha_disco_plant_burner(-1);

    /* --- the contact inputs --- */
    snprintf(points, sizeof(points), POINTS_533, "flat");
    reset(points, "open3e-vent/cmnd", "flat");
    g_sys.contact[0].enabled = true;
    snprintf(g_sys.contact[0].name, sizeof(g_sys.contact[0].name), "Klingel Haustür");
    snprintf(g_sys.contact[0].device_class,
             sizeof(g_sys.contact[0].device_class), "sound");
    ha_disco_publish_all();

    m = find("homeassistant/binary_sensor/open3e_112233/contact1/config");
    ok("contact input is announced", m != NULL && m->payload[0], NULL);
    if (m && m->payload[0]) {
        cJSON *j = cJSON_Parse(m->payload);
        ok("contact payload is valid JSON", j != NULL, m->payload);
        if (j) {
            const cJSON *st = cJSON_GetObjectItem(j, "state_topic");
            ok("contact reads the topic its own name produces",
               cJSON_IsString(st)
                 && strcmp(st->valuestring, "open3e-vent/contact/klingel_haustuer") == 0,
               cJSON_IsString(st) ? st->valuestring : "(none)");
            const cJSON *dc = cJSON_GetObjectItem(j, "device_class");
            ok("contact carries the chosen device class",
               cJSON_IsString(dc) && strcmp(dc->valuestring, "sound") == 0,
               m->payload);
            /* A binary sensor with a command topic is an entity Home Assistant
               will happily let somebody press, which would send an empty
               command to the bus. */
            ok("a contact is read-only",
               cJSON_GetObjectItem(j, "command_topic") == NULL, m->payload);
            cJSON_Delete(j);
        }
    }
    /* The second input is off, so its config has to be retracted rather than
       left alone -- otherwise a contact that is switched off keeps a
       permanently unavailable entity in Home Assistant. */
    m = find("homeassistant/binary_sensor/open3e_112233/contact2/config");
    ok("a disabled contact is retracted",
       m != NULL && m->payload[0] == '\0',
       m ? (m->payload[0] ? m->payload : "(empty)") : "(never published)");

    /* --- an output --- */
    reset(points, "open3e-vent/cmnd", "flat");
    g_sys.contact[1].enabled = true;
    g_sys.contact[1].mode = CONTACT_MODE_OUTPUT;
    snprintf(g_sys.contact[1].name, sizeof(g_sys.contact[1].name), "SG Sperre");
    ha_disco_publish_all();

    m = find("homeassistant/switch/open3e_112233/contact2/config");
    ok("an output is announced as a switch", m != NULL && m->payload[0], NULL);
    if (m && m->payload[0]) {
        cJSON *j = cJSON_Parse(m->payload);
        ok("switch payload is valid JSON", j != NULL, m->payload);
        if (j) {
            const cJSON *st = cJSON_GetObjectItem(j, "state_topic");
            const cJSON *ct = cJSON_GetObjectItem(j, "command_topic");
            ok("switch reads its own output topic",
               cJSON_IsString(st)
                 && strcmp(st->valuestring, "open3e-vent/output/sg_sperre") == 0,
               cJSON_IsString(st) ? st->valuestring : "(none)");
            /* Its own set topic, not the shared command topic: ON and OFF
               as payloads, nothing to template, and usable by anything that
               is not Home Assistant. */
            ok("switch commands its own set topic",
               cJSON_IsString(ct)
                 && strcmp(ct->valuestring, "open3e-vent/output/sg_sperre/set") == 0,
               cJSON_IsString(ct) ? ct->valuestring : "(none)");
            const cJSON *po = cJSON_GetObjectItem(j, "payload_on");
            ok("switch sends plain ON",
               cJSON_IsString(po) && strcmp(po->valuestring, "ON") == 0, m->payload);
            cJSON_Delete(j);
        }
    }
    /* The pin was a binary sensor before it became an output; that entity
       has to go, or Home Assistant shows a sensor and a switch for one pin. */
    m = find("homeassistant/binary_sensor/open3e_112233/contact2/config");
    ok("an output's old sensor entity is retracted",
       m != NULL && m->payload[0] == '\0',
       m ? (m->payload[0] ? m->payload : "(empty)") : "(never published)");
    /* And the other way round: the input on pin 1 must not grow a switch. */
    m = find("homeassistant/switch/open3e_112233/contact1/config");
    ok("an input has no switch entity",
       m == NULL || m->payload[0] == '\0', m ? m->payload : "(never published)");

    /* --- umlauts and sharp s in a name become plain letters in the id,
     * the way Home Assistant's own slugify writes them --- */
    g_ow_n = 1;
    g_ow[0] = (onewire_probe_t){ .rom = 0x5A0000123456AB28ull, .temp_c = 48.5f, .valid = true };
    reset(points, "open3e-vent/cmnd", "flat");
    set_probe_pin();
    snprintf(g_sys.contact[1].name, sizeof(g_sys.contact[1].name), "Fu\xc3\x9f" "boden R\xc3\xbc" "cklauf");
    ha_disco_publish_all();
    m = find("homeassistant/sensor/open3e_112233/ow_5a0000123456ab28/config");
    if (m && m->payload[0]) {
        cJSON *j = cJSON_Parse(m->payload);
        const cJSON *e = j ? cJSON_GetObjectItem(j, "default_entity_id") : NULL;
        ok("umlauts are transliterated in the entity id",
           cJSON_IsString(e) && strcmp(e->valuestring, "sensor.open3e_vent_fussboden_rucklauf") == 0,
           cJSON_IsString(e) ? e->valuestring : m->payload);
        cJSON_Delete(j);
    } else {
        ok("umlaut probe announced", 0, NULL);
    }

    /* --- DS18B20 probes on pin 2 in 1-Wire mode --- */
    g_ow_n = 1;
    g_ow[0] = (onewire_probe_t){ .rom = 0x5A0000123456AB28ull, .temp_c = 48.5f, .valid = true };
    reset(points, "open3e-vent/cmnd", "flat");
    set_probe_pin();
    ha_disco_publish_all();
    m = find("homeassistant/sensor/open3e_112233/ow_5a0000123456ab28/config");
    ok("a probe is announced, keyed by its address", m != NULL && m->payload[0], NULL);
    if (m && m->payload[0]) {
        cJSON *j = cJSON_Parse(m->payload);
        const cJSON *st = cJSON_GetObjectItem(j, "state_topic");
        ok("a single probe reads temperature/<name>",
           cJSON_IsString(st)
             && strcmp(st->valuestring, "open3e-vent/temperature/speicher_oben") == 0,
           cJSON_IsString(st) ? st->valuestring : m->payload);
        const cJSON *e = cJSON_GetObjectItem(j, "default_entity_id");
        ok("a probe's entity id follows its name",
           cJSON_IsString(e) && strcmp(e->valuestring, "sensor.open3e_vent_speicher_oben") == 0,
           cJSON_IsString(e) ? e->valuestring : m->payload);
        const cJSON *dc = cJSON_GetObjectItem(j, "device_class");
        ok("it is a temperature",
           cJSON_IsString(dc) && strcmp(dc->valuestring, "temperature") == 0, m->payload);
        const cJSON *u = cJSON_GetObjectItem(j, "unit_of_measurement");
        ok("in degrees Celsius",
           cJSON_IsString(u) && strcmp(u->valuestring, "\xc2\xb0" "C") == 0, m->payload);
        cJSON_Delete(j);
    }
    m = find("homeassistant/switch/open3e_112233/contact2/config");
    ok("the pin's switch is retracted",
       m != NULL && m->payload[0] == '\0', m ? m->payload : "(never published)");

    g_ow_n = 2;
    g_ow[1] = g_ow[0];
    g_ow[0] = (onewire_probe_t){ .rom = 0x110000AABBCCDD28ull, .temp_c = 30.0f, .valid = true };
    reset(points, "open3e-vent/cmnd", "flat");
    set_probe_pin();
    ha_disco_publish_all();
    m = find("homeassistant/sensor/open3e_112233/ow_5a0000123456ab28/config");
    if (m && m->payload[0]) {
        cJSON *j = cJSON_Parse(m->payload);
        const cJSON *st = cJSON_GetObjectItem(j, "state_topic");
        ok("with two probes, the topic carries the serial number",
           cJSON_IsString(st)
             && strcmp(st->valuestring,
                       "open3e-vent/temperature/speicher_oben_0000123456ab") == 0,
           cJSON_IsString(st) ? st->valuestring : m->payload);
        cJSON_Delete(j);
    } else {
        ok("with two probes, the first stays announced", false, NULL);
    }
    g_ow_n = 1;
    g_ow[0] = g_ow[1];
    reset(points, "open3e-vent/cmnd", "flat");
    set_probe_pin();
    ha_disco_publish_all();
    m = find("homeassistant/sensor/open3e_112233/ow_110000aabbccdd28/config");
    ok("a probe that went away is retracted",
       m != NULL && m->payload[0] == '\0', m ? m->payload : "(never published)");

    /* No datapoint selection at all -- a gateway that has never scanned,
     * used only for its pins (#27). The probe must still be announced. */
    reset(NULL, "open3e-vent/cmnd", "flat");
    set_probe_pin();
    ha_disco_publish_all();
    m = find("homeassistant/sensor/open3e_112233/ow_5a0000123456ab28/config");
    ok("without a selection, a probe is still announced",
       m != NULL && m->payload[0], m ? "(empty)" : "(never published)");

    printf("%s: %zu discovery messages inspected\n", fail ? "FAILED" : "ha_disco", g_n);
    return fail ? 1 : 0;
}
