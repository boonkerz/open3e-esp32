#include "ha_disco.h"

#include "mbedtls/base64.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_log.h"
#include "esp_mac.h"

#include "app_config.h"
#include "contact.h"
#include "derived.h"
#include "onewire.h"
#include "hold.h"
#include "mqtt_pub.h"
#include "o3e_codec.h"
#include "o3e_db.h"
#include "o3e_json.h"
#include "poller.h"

static const char *TAG = "ha";

/* ------------------------------------------------------------------ */
/* What has been announced                                              */
/*
 * Taking an entity back means publishing an empty retained message on its
 * config topic. A broker deletes with that and nothing else happens -- but
 * ioBroker and MQTT Explorer create an entry for every empty message, so a
 * gateway that tidies up after entities it never announced fills their tree
 * with a "homeassistant" branch (discussion #23).
 *
 * So the module remembers what it announced: one bit per topic, by hash. A
 * retraction goes out only if the topic's bit is set. Two topics may share a
 * bit; then one empty message too many is sent, never one too few. A full
 * clear takes everything back and starts the ledger from zero.
 *
 * A gateway that has no ledger yet -- one updated from a firmware without
 * it -- may have announced anything, so every bit counts as set until its
 * first full clear.
 */
#define LEDGER_BYTES 128
static uint8_t s_ledger[LEDGER_BYTES];
static bool s_ledger_loaded;
static bool s_ledger_dirty;

static void ledger_load(void)
{
    if (s_ledger_loaded) {
        return;
    }
    if (!app_config_ha_ledger_get(s_ledger, sizeof(s_ledger))) {
        memset(s_ledger, 0xFF, sizeof(s_ledger));
    }
    s_ledger_loaded = true;
    s_ledger_dirty = false;
}

static unsigned ledger_bit(const char *topic)
{
    uint32_t h = 2166136261u;
    for (const unsigned char *c = (const unsigned char *)topic; *c; c++) {
        h = (h ^ *c) * 16777619u;
    }
    return h % (LEDGER_BYTES * 8);
}

static void ledger_flush(void)
{
    if (s_ledger_loaded && s_ledger_dirty && app_config_ha_ledger_set(s_ledger, sizeof(s_ledger))) {
        s_ledger_dirty = false;
    }
}

static void ledger_restart(void)
{
    ledger_load();
    memset(s_ledger, 0, sizeof(s_ledger));
    s_ledger_dirty = true;
    ledger_flush();
}

void ha_disco_ledger_reload(void)
{
    s_ledger_loaded = false;
}

/* A retained message of this module: an announcement is noted, a retraction
 * (empty payload) only goes out for a topic that was announced. */
static void pub_retained(const char *topic, const char *payload)
{
    ledger_load();
    unsigned bit = ledger_bit(topic);
    uint8_t mask = (uint8_t)(1u << (bit % 8));
    if (payload[0]) {
        if (!(s_ledger[bit / 8] & mask)) {
            s_ledger[bit / 8] |= mask;
            s_ledger_dirty = true;
        }
    } else if (!(s_ledger[bit / 8] & mask)) {
        return;
    }
    mqtt_pub_raw(topic, payload, true);
}

static void ha_disco_grid(const mqtt_cfg_t *cfg, const char *dev_id, bool clear);
static void ha_disco_contacts(const mqtt_cfg_t *cfg, const char *dev_id, bool clear);

/* Map the open3e unit string onto a Home Assistant device class. Only units
 * that actually occur in the database are listed; anything else is published
 * without a class, which HA renders fine. */
static const char *device_class_for(const char *unit)
{
    if (!unit || !unit[0]) {
        return NULL;
    }
    if (strcmp(unit, "°C") == 0)  return "temperature";
    if (strcmp(unit, "hPa") == 0)      return "pressure";
    if (strcmp(unit, "bar") == 0)      return "pressure";
    if (strcmp(unit, "kWh") == 0)      return "energy";
    if (strcmp(unit, "Wh") == 0)       return "energy";
    if (strcmp(unit, "W") == 0)        return "power";
    if (strcmp(unit, "kW") == 0)       return "power";
    if (strcmp(unit, "V") == 0)        return "voltage";
    if (strcmp(unit, "A") == 0)        return "current";
    if (strcmp(unit, "Hz") == 0)       return "frequency";
    if (strcmp(unit, "h") == 0)        return "duration";
    if (strcmp(unit, "l/h") == 0)      return "volume_flow_rate";
    return NULL;
}

/* The unit as Home Assistant spells it. It checks the unit against the
 * device class and drops the whole entity on a mismatch: the database writes
 * "l/h", volume_flow_rate accepts only "L/h", so the flow of a heat pump
 * (1043 AllengraSensor) never appeared. */
static const char *ha_unit(const char *unit)
{
    if (strcmp(unit, "l/h") == 0)   return "L/h";
    if (strcmp(unit, "l/min") == 0) return "L/min";
    return unit;
}

static void device_id(char *out, size_t out_sz)
{
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(out, out_sz, "open3e_%02x%02x%02x", mac[3], mac[4], mac[5]);
}

/* The device the entities of the datapoint being walked belong to. Set once
 * per selection entry by ha_disco_walk_selection(), read by the two
 * publishers below; the walk runs in one task, start to end. */
static struct {
    bool per_ecu;
    char id[48];
    char name[CFG_TOPIC_MAX + 48];
    char model[40];
    char sw[40];
} s_dev;

/* A name for a control unit nobody has named: what it is, from the
 * DeviceProperty the scan read off the bus. */
static const char *ecu_role_name(const char *prop)
{
    if (strcmp(prop, "HPMUMASTER") == 0) return "Wärmepumpe";
    if (strcmp(prop, "VCMU") == 0)       return "Außeneinheit";
    if (strncmp(prop, "EMCU", 4) == 0)   return "Vitocharge";
    if (strcmp(prop, "HMUMASTER") == 0)  return "Wärmeerzeuger";
    if (strcmp(prop, "BCU") == 0)        return "Brenner";
    if (strcmp(prop, "EHCU") == 0)       return "Heizstab";
    if (strcmp(prop, "HMI") == 0)        return "Bedienteil";
    return NULL;
}

/* Fill s_dev for one control unit from the scan result: its own key, the
 * name the user gave it in the system tab (else its role, else its
 * address), and model and software from the bus. The base topic goes in
 * front so two gateways' heat pumps stay apart. */
static void ecu_device_prepare(const mqtt_cfg_t *cfg, const char *dev_id,
                               const cJSON *sys, uint16_t ecu)
{
    s_dev.per_ecu = cfg->ha_per_ecu;
    if (!s_dev.per_ecu) {
        return;
    }
    char hex[8];
    snprintf(hex, sizeof(hex), "0x%03x", ecu);
    snprintf(s_dev.id, sizeof(s_dev.id), "%s_%03x", dev_id, ecu);
    const char *name = NULL, *prop = "", *sw = "";
    const cJSON *dev;
    cJSON_ArrayForEach(dev, cJSON_GetObjectItem(sys, "devices")) {
        const cJSON *addr = cJSON_GetObjectItem(dev, "addr");
        if (!cJSON_IsNumber(addr) || (uint16_t)addr->valuedouble != ecu) {
            continue;
        }
        const cJSON *j;
        if (cJSON_IsString(j = cJSON_GetObjectItem(dev, "name")) && j->valuestring[0]
            && strcasecmp(j->valuestring, hex) != 0) {
            name = j->valuestring;
        }
        if (cJSON_IsString(j = cJSON_GetObjectItem(dev, "prop"))) {
            prop = j->valuestring;
        }
        if (cJSON_IsString(j = cJSON_GetObjectItem(dev, "sw"))) {
            sw = j->valuestring;
        }
        break;
    }
    if (!name) {
        name = ecu_role_name(prop);
    }
    const char *base = cfg->base_topic[0] ? cfg->base_topic : "open3e";
    if (name) {
        snprintf(s_dev.name, sizeof(s_dev.name), "%s %s", base, name);
    } else {
        snprintf(s_dev.name, sizeof(s_dev.name), "%s %s", base, hex);
    }
    snprintf(s_dev.model, sizeof(s_dev.model), "%s", prop[0] ? prop : hex);
    snprintf(s_dev.sw, sizeof(s_dev.sw), "%s", sw);
}

/* The "device" member of a datapoint's config. Sensors describe the device
 * in full; controls only name it, since a sensor of the same datapoint
 * always comes first. */
static void add_device(o3e_buf_t *b, const mqtt_cfg_t *cfg, const char *dev_id,
                       bool full)
{
    o3e_buf_adds(b, ", \"device\": {\"identifiers\": [");
    if (!s_dev.per_ecu) {
        o3e_buf_add_json_str(b, dev_id);
        if (!full) {
            o3e_buf_adds(b, "]}");
            return;
        }
        o3e_buf_adds(b, "], \"manufacturer\": \"Viessmann\", \"model\": \"E3 via open3e\""
                        ", \"name\": ");
        /* The base topic, because one household can run more than one of
         * these -- one on the storage bus, one on the ventilation unit -- and
         * two devices both called "open3e Gateway" are told apart only by a
         * MAC address. */
        o3e_buf_add_json_str(b, cfg->base_topic[0] ? cfg->base_topic : "open3e Gateway");
        o3e_buf_adds(b, ", \"sw_version\": ");
        o3e_buf_add_json_str(b, o3e_db_version());
        o3e_buf_adds(b, "}");
        return;
    }
    o3e_buf_add_json_str(b, s_dev.id);
    if (!full) {
        o3e_buf_adds(b, "]}");
        return;
    }
    o3e_buf_adds(b, "], \"manufacturer\": \"Viessmann\", \"model\": ");
    o3e_buf_add_json_str(b, s_dev.model);
    o3e_buf_adds(b, ", \"name\": ");
    o3e_buf_add_json_str(b, s_dev.name);
    if (s_dev.sw[0]) {
        o3e_buf_adds(b, ", \"sw_version\": ");
        o3e_buf_add_json_str(b, s_dev.sw);
    }
    o3e_buf_adds(b, ", \"via_device\": ");
    o3e_buf_add_json_str(b, dev_id);
    o3e_buf_adds(b, "}");
}

/* Append text to an entity id the way Home Assistant's slugify does: lower
 * case, every run of other characters one underscore, German umlauts and
 * sharp s transliterated (as unidecode would). `sep` carries a pending
 * underscore across calls so base and name join with exactly one. */
static size_t slug_append(char *out, size_t n, size_t o, const char *in, bool *sep)
{
    for (const unsigned char *c = (const unsigned char *)in; *c && o + 3 < n; c++) {
        const char *t = NULL;
        char one[2] = { 0, 0 };
        if (c[0] == 0xC3 && c[1]) {
            switch (c[1]) {
            case 0xA4: case 0x84: t = "a"; break;
            case 0xB6: case 0x96: t = "o"; break;
            case 0xBC: case 0x9C: t = "u"; break;
            case 0x9F: t = "ss"; break;
            default: break;
            }
            if (t) {
                c++;
            }
        }
        if (!t) {
            unsigned char ch = *c;
            if (ch >= 'A' && ch <= 'Z') {
                ch = (unsigned char)(ch - 'A' + 'a');
            }
            if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')) {
                one[0] = (char)ch;
                t = one;
            }
        }
        if (!t) {
            *sep = true;
            continue;
        }
        if (*sep && o > 0 && out[o - 1] != '.') {
            out[o++] = '_';
        }
        *sep = false;
        for (; *t && o + 1 < n; t++) {
            out[o++] = *t;
        }
    }
    out[o] = 0;
    return o;
}

/* "<domain>.<base topic>_<name>" as default_entity_id. Without it Home
 * Assistant builds the id from the device and area names at the time an
 * entity first appears, so renaming the device or giving it an area made
 * every datapoint added later come out under a different prefix from the
 * ones before (textlastig, #27). Only consulted on creation: entities that
 * already exist keep their id. */
static void add_entity_id(o3e_buf_t *b, const mqtt_cfg_t *cfg,
                          const char *domain, const char *name)
{
    char eid[CFG_TOPIC_MAX + 200];
    size_t o = (size_t)snprintf(eid, sizeof(eid), "%s.", domain);
    bool sep = false;
    o = slug_append(eid, sizeof(eid), o, cfg->base_topic[0] ? cfg->base_topic : "open3e", &sep);
    sep = true;
    slug_append(eid, sizeof(eid), o, name, &sep);
    o3e_buf_adds(b, ", \"default_entity_id\": ");
    o3e_buf_add_json_str(b, eid);
}

/* One config topic per published scalar. In JSON mode a value_template picks
 * the field out of the payload; in flat mode the field already has its own
 * topic and no template is needed. */
/* User-supplied names for the numbers a datapoint carries.
 *
 * The database knows enumerations for the datapoints Viessmann documented as
 * such, and plain byte values for the rest -- BypassOperationState is a number
 * from 0 to 2 with no list behind it, so a control for it is a spin box and a
 * reading of "2" means nothing without the manual. The selection may therefore
 * carry labels of the operator's own:
 *
 *     "labels": {"*": {"0": "geschlossen", "1": "offen", "2": "automatisch"}}
 *
 * A field name in place of "*" restricts them to that field; "*" applies to
 * every numeric leaf of the datapoint, which is what one usually wants because
 * the interesting one is typically the only numeric field there.
 *
 * They turn a number into a select and a bare digit into a word, in both
 * directions, without touching the database or the decoded value: what goes on
 * the bus and onto the state topic stays numeric, and only Home Assistant sees
 * the names.
 */
static const cJSON *labels_for(const cJSON *labels, const char *field)
{
    if (!cJSON_IsObject(labels)) {
        return NULL;
    }
    const cJSON *by_field = field
        ? cJSON_GetObjectItemCaseSensitive(labels, field) : NULL;
    if (cJSON_IsObject(by_field)) {
        return by_field;
    }
    const cJSON *any = cJSON_GetObjectItemCaseSensitive(labels, "*");
    return cJSON_IsObject(any) ? any : NULL;
}

/* Limits of the operator's own for a writable number, in the same shape:
 *
 *     "range": {"*": {"min": 10, "max": 60}}
 *
 * The database bounds a number only by its byte width, so a temperature
 * setpoint arrives in Home Assistant as a slider from -3276.8 to 3276.7 (#21).
 * The device itself rejects nonsense with requestOutOfRange, but a control
 * that ends where the plant's limits end is the better interface -- and the
 * same entry is what poller_write_now() enforces on every write, not only the
 * ones Home Assistant sends. Either bound may be left out. */
static const cJSON *range_for(const cJSON *range, const char *field)
{
    return labels_for(range, field);   /* same lookup: the field, else "*" */
}

/* {% set m = {'0': 'zu', '1': 'offen'} %} -- the head both directions share. */
static void add_label_map(o3e_buf_t *b, const cJSON *labels, bool text_to_value)
{
    o3e_buf_adds(b, "{% set m = {");
    const cJSON *it;
    bool first = true;
    cJSON_ArrayForEach(it, labels) {
        if (!it->string || !cJSON_IsString(it)) {
            continue;
        }
        if (!first) {
            o3e_buf_adds(b, ", ");
        }
        first = false;
        /* Jinja dictionary, so single quotes and no JSON escaping. A label with
         * a quote in it would break the template, so those are dropped rather
         * than smuggled through. */
        o3e_buf_adds(b, "'");
        for (const char *p = text_to_value ? it->valuestring : it->string; *p; p++) {
            if (*p != '\'' && *p != '\\' && (unsigned char)*p >= 0x20) {
                char c[2] = { *p, '\0' };
                o3e_buf_adds(b, c);
            }
        }
        o3e_buf_adds(b, "': ");
        if (text_to_value) {
            o3e_buf_adds(b, it->string);       /* the number, unquoted */
        } else {
            o3e_buf_adds(b, "'");
            for (const char *p = it->valuestring; *p; p++) {
                if (*p != '\'' && *p != '\\' && (unsigned char)*p >= 0x20) {
                    char c[2] = { *p, '\0' };
                    o3e_buf_adds(b, c);
                }
            }
            o3e_buf_adds(b, "'");
        }
    }
    o3e_buf_adds(b, "} %}");
}

/* The state template: a number on the topic becomes the name of that number,
 * and anything unmapped is shown as it arrived rather than as "None". */
static char *label_state_template(const cJSON *labels, const char *json_path)
{
    o3e_buf_t b;
    o3e_buf_init(&b);
    add_label_map(&b, labels, false);
    if (json_path && json_path[0]) {
        o3e_buf_adds(&b, "{% set v = value_json");
        o3e_buf_adds(&b, json_path);
        o3e_buf_adds(&b, " | string %}");
    } else {
        o3e_buf_adds(&b, "{% set v = value | string %}");
    }
    o3e_buf_adds(&b, "{{ m.get(v, v) }}");
    if (b.oom || !b.buf) {
        o3e_buf_free(&b);
        return NULL;
    }
    char *out = b.buf;
    b.buf = NULL;
    o3e_buf_free(&b);
    return out;
}

/* What the last walk actually put on the broker. Kept apart because
 "published for 19 datapoints" says nothing about whether any of them
 became operable, and a control that never appears looks exactly like a
 datapoint that is read-only. */
static int n_sensors, n_controls;

/* Home Assistant keeps long-term statistics, and admits a sensor to the energy
 * dashboard, only when the state class suits the device class. An energy
 * reading marked `measurement` is rejected outright -- that is what an entity
 * page saying "no statistics found" is reporting.
 *
 * The rolling windows are the exception. Past7Days, PastMonth and PastYear
 * fall as well as rise, and `total_increasing` reads every fall as a counter
 * reset and books the entire new value as fresh consumption. Those get no
 * state class rather than a wrong one: no statistics is a gap, invented
 * kilowatt-hours are a lie. */
static const char *state_class_for(const char *device_class, const char *field)
{
    bool counter = strcmp(device_class, "energy") == 0
                || strcmp(device_class, "duration") == 0;
    if (!counter) {
        return "measurement";
    }
    if (field && strncmp(field, "Past", 4) == 0) {
        return NULL;
    }
    return "total_increasing";
}

static void publish_entity(const mqtt_cfg_t *cfg, const char *dev_id,
                           const char *state_topic, const char *object_id,
                           const char *name, const o3e_node_t *leaf,
                           const char *value_template, bool clear)
{
    char topic[320];
    snprintf(topic, sizeof(topic), "%s/sensor/%s/%s/config",
             cfg->ha_prefix, dev_id, object_id);
    if (clear) {
        /* An empty retained payload is how Home Assistant is told an entity is
         * gone. It has to target the exact same topic the entity was published
         * on, which is why removal walks the codec tree too. */
        pub_retained(topic, "");
        n_sensors++;
        return;
    }

    o3e_buf_t b;
    o3e_buf_init(&b);

    o3e_buf_adds(&b, "{\"name\": ");
    o3e_buf_add_json_str(&b, name);
    o3e_buf_adds(&b, ", \"state_topic\": ");
    o3e_buf_add_json_str(&b, state_topic);
    o3e_buf_adds(&b, ", \"unique_id\": ");
    char uid[160];
    snprintf(uid, sizeof(uid), "%s_%s", dev_id, object_id);
    o3e_buf_add_json_str(&b, uid);
    add_entity_id(&b, cfg, "sensor", name);

    if (value_template) {
        o3e_buf_adds(&b, ", \"value_template\": ");
        o3e_buf_add_json_str(&b, value_template);
    }
    if (leaf && leaf->unit && leaf->unit[0]) {
        o3e_buf_adds(&b, ", \"unit_of_measurement\": ");
        o3e_buf_add_json_str(&b, ha_unit(leaf->unit));
        const char *dc = device_class_for(leaf->unit);
        if (dc) {
            o3e_buf_adds(&b, ", \"device_class\": ");
            o3e_buf_add_json_str(&b, dc);
            const char *sc = state_class_for(dc, leaf->id);
            if (sc) {
                o3e_buf_adds(&b, ", \"state_class\": ");
                o3e_buf_add_json_str(&b, sc);
            }
        }
    }

    char lwt[CFG_TOPIC_MAX + 8];
    snprintf(lwt, sizeof(lwt), "%s/LWT", cfg->base_topic);
    o3e_buf_adds(&b, ", \"availability_topic\": ");
    o3e_buf_add_json_str(&b, lwt);
    o3e_buf_adds(&b, ", \"payload_available\": \"online\""
                     ", \"payload_not_available\": \"offline\"");

    add_device(&b, cfg, dev_id, true);
    o3e_buf_adds(&b, "}");

    if (!b.oom && b.buf) {
        pub_retained(topic, b.buf);
        n_sensors++;
    }
    o3e_buf_free(&b);
}

/* A writable datapoint also gets something to operate it.
 *
 * The command goes to the gateway's open3e-compatible command topic, which
 * takes an object of DID to value. Only one field of that value is set here --
 * a select can send a ventilation stage and nothing else -- and the firmware
 * fills the rest in from the datapoint's current reading before encoding.
 * Without that merge, encoding would fail on the first field the control does
 * not mention, including ones the database only knows as "Unknown1".
 *
 * Limited to the first level: a control for a field nested two deep would have
 * to send a nested object, and a half-specified sub-structure is more likely a
 * mistake than an intention.
 */
static void publish_control(const mqtt_cfg_t *cfg, const char *dev_id,
                            const char *state_topic, const char *object_id,
                            const char *name, const o3e_node_t *leaf,
                            const char *value_template,
                            uint16_t ecu, uint16_t did, const char *path,
                            bool writable, const cJSON *labels,
                            const cJSON *range, bool clear)
{
    if (!writable || !cfg->cmnd_topic[0]) {
        return;
    }
    /* path is "" for a scalar datapoint and "_Field" one level down. Anything
     * with a second separator is nested deeper than a control can address. */
    const char *field = path[0] ? path + 1 : NULL;
    if (field && strchr(field, '_')) {
        return;
    }

    const char *component = NULL;
    if (labels) {
        /* Named numbers: a list of words beats a spin box that accepts 0..255
         * when only three of those values mean anything. */
        component = "select";
    } else if (leaf->kind == O3E_K_ENUM && leaf->list_name) {
        component = "select";
    } else if (leaf->kind == O3E_K_INT || leaf->kind == O3E_K_BYTEVAL) {
        /* Only these two: their byte width bounds the value, so the control
         * can offer the range the datapoint actually accepts. A float has no
         * such bound, and text, raw bytes and timestamps have no sensible
         * control at all. */
        component = "number";
    } else {
        return;
    }

    char topic[352];
    snprintf(topic, sizeof(topic), "%s/%s/%s/%s_set/config",
             cfg->ha_prefix, component, dev_id, object_id);

    /* Retract the other kind of control for this leaf.
     *
     * A discovery config is retained, so the broker keeps handing it to Home
     * Assistant until something overwrites it. Giving a number a set of labels
     * turns it from a number into a select -- and without this, the number's
     * config would sit there for ever and the entity would never change. The
     * symptom is that entering labels appears to do nothing at all. */
    {
        char stale[352];
        snprintf(stale, sizeof(stale), "%s/%s/%s/%s_set/config", cfg->ha_prefix,
                 (component[0] == 's') ? "number" : "select", dev_id, object_id);
        pub_retained(stale, "");
    }

    if (clear) {
        pub_retained(topic, "");
        n_controls++;
        return;
    }

    /* The value the command carries: a name for a select, a number otherwise.
     * The encoder resolves an enum by its text, which is exactly the option
     * Home Assistant sends back. */
    o3e_buf_t cmdb;
    o3e_buf_init(&cmdb);
    if (labels) {
        /* Home Assistant sends the option's text, the bus wants the number, so
         * the template carries the reverse map. Built on the heap: a label set
         * is unbounded and this used to be a fixed 320 bytes. */
        add_label_map(&cmdb, labels, true);
    }
    char head[160];
    snprintf(head, sizeof(head),
             "{\"mode\": \"write\", \"addr\": \"0x%03X\", \"data\": {\"%u\": ",
             ecu, did);
    o3e_buf_adds(&cmdb, head);
    if (field) {
        o3e_buf_adds(&cmdb, "{\"");
        /* DHW operation (531) is two bytes, Mode and State, and the controller
         * goes by Mode: writing State alone with Mode left at 1 is accepted
         * and ignored. Users of open3e switch it with 0000 and 0101 (open3e
         * discussion #54), so the select sends Mode along: 0 for off, else 1
         * (tco99ttocs, Vitodens 333-F, discussion #40). */
        if (did == 531 && strcmp(field, "State") == 0) {
            o3e_buf_adds(&cmdb, labels ? "Mode\": {{ 0 if m[value] == 0 else 1 }}, \""
                                       : "Mode\": {{ 0 if value == 'Off' else 1 }}, \"");
        }
        o3e_buf_adds(&cmdb, field);
        o3e_buf_adds(&cmdb, "\": ");
    }
    if (labels) {
        o3e_buf_adds(&cmdb, "{{ m[value] }}");
    } else if (component[0] == 's') {
        o3e_buf_adds(&cmdb, "\"{{ value }}\"");
    } else {
        o3e_buf_adds(&cmdb, "{{ value }}");
    }
    o3e_buf_adds(&cmdb, field ? "}}}" : "}}");
    if (cmdb.oom || !cmdb.buf) {
        o3e_buf_free(&cmdb);
        return;
    }

    o3e_buf_t b;
    o3e_buf_init(&b);
    o3e_buf_adds(&b, "{\"name\": ");
    o3e_buf_add_json_str(&b, name);
    o3e_buf_adds(&b, ", \"state_topic\": ");
    o3e_buf_add_json_str(&b, state_topic);
    if (value_template) {
        o3e_buf_adds(&b, ", \"value_template\": ");
        o3e_buf_add_json_str(&b, value_template);
    }
    o3e_buf_adds(&b, ", \"command_topic\": ");
    o3e_buf_add_json_str(&b, cfg->cmnd_topic);
    o3e_buf_adds(&b, ", \"command_template\": ");
    o3e_buf_add_json_str(&b, cmdb.buf);
    o3e_buf_free(&cmdb);

    char uid[176];
    snprintf(uid, sizeof(uid), "%s_%s_set", dev_id, object_id);
    o3e_buf_adds(&b, ", \"unique_id\": ");
    o3e_buf_add_json_str(&b, uid);
    add_entity_id(&b, cfg, component, name);

    if (labels) {
        /* The options are the labels themselves, in the order they were given.
         * A select without options is rejected outright by Home Assistant. */
        o3e_buf_adds(&b, ", \"options\": [");
        const cJSON *it;
        bool first = true;
        cJSON_ArrayForEach(it, labels) {
            if (!cJSON_IsString(it)) {
                continue;
            }
            if (!first) {
                o3e_buf_adds(&b, ", ");
            }
            first = false;
            o3e_buf_add_json_str(&b, it->valuestring);
        }
        o3e_buf_adds(&b, "]");
    } else if (component[0] == 's') {
        o3e_buf_adds(&b, ", \"options\": [");
        size_t count = o3e_db_enum_count(leaf->list_name);
        for (size_t i = 0, written = 0; i < count; i++) {
            int32_t val;
            const char *text = NULL;
            if (!o3e_db_enum_at(leaf->list_name, i, &val, &text) || !text) {
                continue;
            }
            if (written++) {
                o3e_buf_adds(&b, ", ");
            }
            o3e_buf_add_json_str(&b, text);
        }
        o3e_buf_adds(&b, "]");
    } else {
        /* Bounds from the field's own width and sign. Home Assistant defaults
         * a number to 0..100, which would silently forbid most of the range a
         * datapoint actually accepts. */
        double lo, hi;
        double span = 1.0;
        for (uint16_t i = 0; i < leaf->len && i < 4; i++) {
            span *= 256.0;
        }
        if (leaf->signd) {
            hi = span / 2.0 - 1.0;
            lo = -span / 2.0;
        } else {
            hi = span - 1.0;
            lo = 0.0;
        }
        double scale = leaf->scale > 0.0 ? leaf->scale : 1.0;
        lo /= scale;
        hi /= scale;
        /* The operator's limits narrow that range; they never widen it, since
         * the field could not carry the value anyway. */
        const cJSON *rmin = range ? cJSON_GetObjectItemCaseSensitive(range, "min") : NULL;
        const cJSON *rmax = range ? cJSON_GetObjectItemCaseSensitive(range, "max") : NULL;
        if (cJSON_IsNumber(rmin) && rmin->valuedouble > lo) {
            lo = rmin->valuedouble;
        }
        if (cJSON_IsNumber(rmax) && rmax->valuedouble < hi) {
            hi = rmax->valuedouble;
        }
        char nums[128];
        snprintf(nums, sizeof(nums),
                 ", \"min\": %.6g, \"max\": %.6g, \"step\": %.4g, \"mode\": \"box\"",
                 lo, hi, 1.0 / scale);
        o3e_buf_adds(&b, nums);
        if (leaf->unit && leaf->unit[0]) {
            o3e_buf_adds(&b, ", \"unit_of_measurement\": ");
            o3e_buf_add_json_str(&b, ha_unit(leaf->unit));
        }
    }

    char lwt[CFG_TOPIC_MAX + 8];
    snprintf(lwt, sizeof(lwt), "%s/LWT", cfg->base_topic);
    o3e_buf_adds(&b, ", \"availability_topic\": ");
    o3e_buf_add_json_str(&b, lwt);
    o3e_buf_adds(&b, ", \"payload_available\": \"online\""
                     ", \"payload_not_available\": \"offline\"");
    add_device(&b, cfg, dev_id, false);
    o3e_buf_adds(&b, "}");

    if (!b.oom && b.buf) {
        pub_retained(topic, b.buf);
        n_controls++;
    }
    o3e_buf_free(&b);
}

/* Announce one scalar leaf: a sensor, and a control if it can be written. */
static void publish_leaf(const mqtt_cfg_t *cfg, const char *dev_id,
                         const char *state_topic, const o3e_node_t *n,
                         const char *did_name, uint16_t did, uint16_t ecu,
                         const char *path, const char *tmpl,
                         bool flat, bool writable, const cJSON *labels,
                         const cJSON *range, bool clear)
{
        char object_id[192];
        snprintf(object_id, sizeof(object_id), "%03x_%u%s", ecu, did, path);
        char name[192];
        snprintf(name, sizeof(name), "%s%s", did_name, path[0] ? path : "");
        for (char *p = name; *p; p++) {
            if (*p == '_') {
                *p = ' ';
            }
        }

        /* An enum leaf decodes to {"ID": n, "Text": "..."}, so it is not a
           scalar on the wire: flat mode gives it two topics and JSON mode a
           nested object. The Text is the half a person wants, and it is also
           what the encoder accepts back, so both the sensor and the control
           point at it. */
        bool is_enum = (n->kind == O3E_K_ENUM);
        /* Labels only make sense for a bare number. An enum already has names,
           and raw bytes or text have nothing to map. */
        const cJSON *lbl = (n->kind == O3E_K_INT || n->kind == O3E_K_BYTEVAL)
                         ? labels_for(labels, path[0] ? path + 1 : NULL) : NULL;
        const cJSON *rng = (n->kind == O3E_K_INT || n->kind == O3E_K_BYTEVAL)
                         ? range_for(range, path[0] ? path + 1 : NULL) : NULL;

        if (flat) {
            /* Flat mode gives each leaf its own topic; path segments are
               separated by '/' there rather than '_'. */
            char leaf_topic[384];
            char sub[192];
            snprintf(sub, sizeof(sub), "%s", path);
            for (char *p = sub; *p; p++) {
                if (*p == '_') {
                    *p = '/';
                }
            }
            snprintf(leaf_topic, sizeof(leaf_topic), "%s%s%s", state_topic, sub,
                     is_enum ? "/Text" : "");
            char *lt = lbl ? label_state_template(lbl, NULL) : NULL;
            publish_entity(cfg, dev_id, leaf_topic, object_id, name, n, lt, clear);
            publish_control(cfg, dev_id, leaf_topic, object_id, name, n, lt,
                            ecu, did, path, writable, lbl, rng, clear);
            free(lt);
        } else {
            char t[256];
            snprintf(t, sizeof(t), "{{ value_json%s%s }}", tmpl,
                     is_enum ? ".Text" : "");
            char *lt = lbl ? label_state_template(lbl, tmpl) : NULL;
            const char *vt = lt ? lt : ((tmpl[0] || is_enum) ? t : "{{ value }}");
            publish_entity(cfg, dev_id, state_topic, object_id, name, n, vt, clear);
            publish_control(cfg, dev_id, state_topic, object_id, name, n, vt,
                            ecu, did, path, writable, lbl, rng, clear);
            free(lt);
        }
}

/* Walk the codec tree and announce every scalar leaf, since that is what
 * actually reaches a topic. A complex datapoint like FlowTemperatureSensor
 * therefore becomes Actual/Minimum/Maximum/Average entities rather than one
 * opaque one. */
static void walk_leaves(const mqtt_cfg_t *cfg, const char *dev_id,
                        const char *state_topic, const o3e_node_t *n,
                        const char *did_name, uint16_t did, uint16_t ecu,
                        char *path, size_t path_sz, char *tmpl, size_t tmpl_sz,
                        bool flat, bool writable, const cJSON *labels,
                        const cJSON *range, bool clear, int depth)
{
    if (depth > 4) {
        return;   /* deeply nested lists are not useful as entities */
    }

    switch (n->kind) {
    case O3E_K_COMPLEX:
    case O3E_K_SWITCH:
        for (uint16_t i = 0; i < n->n_kids; i++) {
            const o3e_node_t *k = n->kids[i];
            if (k->kind == O3E_K_LIST || k->kind == O3E_K_ARRAY) {
                continue;   /* variable-length; not a sensible fixed entity */
            }
            size_t plen = strlen(path);
            size_t tlen = strlen(tmpl);
            snprintf(path + plen, path_sz - plen, "_%s", k->id ? k->id : "");
            snprintf(tmpl + tlen, tmpl_sz - tlen, ".%s", k->id ? k->id : "");
            walk_leaves(cfg, dev_id, state_topic, k, did_name, did, ecu,
                        path, path_sz, tmpl, tmpl_sz, flat, writable, labels,
                        range, clear, depth + 1);
            path[plen] = '\0';
            tmpl[tlen] = '\0';
        }
        return;

    case O3E_K_LIST:
    case O3E_K_ARRAY:
    case O3E_K_UNKNOWN:
        return;

    default:
        /* Not inlined: walk_leaves recurses, so every byte of frame it needs is
         * paid once per level. The publishing buffers are over a kilobyte and
         * are wanted only at the bottom, where nothing recurses further.
         * Keeping them in their own frame is what stops this from overflowing
         * the MQTT control task's stack. */
        publish_leaf(cfg, dev_id, state_topic, n, did_name, did, ecu,
                     path, tmpl, flat, writable, labels, range, clear);
        return;
    }
}

/* Values the gateway works out itself (derived.h): the COP, announced when
 * both its datapoints are selected for Home Assistant, under the heat pump's
 * device; the same for a boiler's efficiency and its four.
 * Its entity id is given, sensor.<base>_cop, so the plant card can refer to
 * it whatever the device is called; Home Assistant ignores the key where it
 * does not know it. "-" on the topic is a standing compressor: unknown. */
typedef struct {
    const char *key;     /* unique_id and entity id suffix, config topic part */
    const char *name;
    const char *topic;   /* below the base topic */
    const char *unit;    /* NULL: none */
    const char *icon;
} derived_entity_t;

static const derived_entity_t DERIVED_COP = {
    "cop", "COP", DERIVED_COP_TOPIC, NULL, "mdi:heat-pump-outline" };
/* sensor.<base>_efficiency; "-" outside steady heating is unknown. */
static const derived_entity_t DERIVED_EFF = {
    "efficiency", "Wirkungsgrad", DERIVED_EFF_TOPIC, "%", "mdi:fire" };

static void publish_derived(const mqtt_cfg_t *cfg, const char *dev_id,
                            const derived_entity_t *d, bool clear)
{
    char topic[320];
    snprintf(topic, sizeof(topic), "%s/sensor/%s/%s/config", cfg->ha_prefix, dev_id, d->key);
    if (clear) {
        pub_retained(topic, "");
        return;
    }
    char state[CFG_TOPIC_MAX + 8];
    snprintf(state, sizeof(state), "%s/%s", cfg->base_topic, d->topic);
    char uid[64];
    snprintf(uid, sizeof(uid), "%s_%s", dev_id, d->key);
    char lwt[CFG_TOPIC_MAX + 8];
    snprintf(lwt, sizeof(lwt), "%s/LWT", cfg->base_topic);

    o3e_buf_t b;
    o3e_buf_init(&b);
    o3e_buf_adds(&b, "{\"name\": ");
    o3e_buf_add_json_str(&b, d->name);
    o3e_buf_adds(&b, ", \"state_topic\": ");
    o3e_buf_add_json_str(&b, state);
    o3e_buf_adds(&b, ", \"unique_id\": ");
    o3e_buf_add_json_str(&b, uid);
    add_entity_id(&b, cfg, "sensor", d->key);
    o3e_buf_adds(&b, ", \"value_template\": \"{{ value | float(None) }}\""
                     ", \"state_class\": \"measurement\""
                     ", \"suggested_display_precision\": 1");
    if (d->unit) {
        o3e_buf_adds(&b, ", \"unit_of_measurement\": ");
        o3e_buf_add_json_str(&b, d->unit);
    }
    o3e_buf_adds(&b, ", \"icon\": ");
    o3e_buf_add_json_str(&b, d->icon);
    o3e_buf_adds(&b, ", \"availability_topic\": ");
    o3e_buf_add_json_str(&b, lwt);
    o3e_buf_adds(&b, ", \"payload_available\": \"online\""
                     ", \"payload_not_available\": \"offline\"");
    add_device(&b, cfg, dev_id, true);
    o3e_buf_adds(&b, "}");
    if (!b.oom && b.buf) {
        pub_retained(topic, b.buf);
        n_sensors++;
    }
    o3e_buf_free(&b);
}

/* Both publishing and removal walk the same selection and the same codec
 * trees; only the payload differs. Keeping them in one function is what stops
 * removal from targeting topics publishing never created. */
static void ha_disco_walk_selection(bool clear)
{
    n_sensors = n_controls = 0;
    mqtt_cfg_t cfg;
    mqtt_cfg_get(&cfg);
    if (!cfg.enabled || !mqtt_pub_connected()) {
        return;
    }
    if (!clear && !cfg.ha_discovery) {
        return;
    }

    char *raw = app_config_read_file(CFG_POINTS_PATH);
    cJSON *root = raw ? cJSON_Parse(raw) : NULL;
    free(raw);
    /* No selection yet (never scanned, e.g. a pin-only setup without CAN)
     * is an empty one: the datapoints are skipped, but contacts, probes,
     * grid charging and the plant image below are still announced
     * (textlastig, #27). */
    if (!cJSON_IsArray(root)) {
        cJSON_Delete(root);
        root = cJSON_CreateArray();
        if (!root) {
            return;
        }
    }

    char dev_id[32];
    device_id(dev_id, sizeof(dev_id));

    /* The scan result names and describes the control units; read once. */
    cJSON *sys = NULL;
    if (cfg.ha_per_ecu) {
        char *sraw = app_config_read_file(CFG_SYSTEM_PATH);
        sys = sraw ? cJSON_Parse(sraw) : NULL;
        free(sraw);
    }

    int count = 0;
    uint16_t cop_heat_ecu = 0, cop_el_ecu = 0;
    /* The boiler efficiency's four datapoints, one bit each, per ECU of the
     * first one seen (one boiler per gateway). */
    uint16_t eff_ecu = 0;
    unsigned eff_bits = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, root) {
        /* Energy-meter frames live in the same file but have no ECU or DID. */
        if (!sel_is_datapoint(it)) {
            continue;
        }
        /* When clearing, ignore the flags: the entity may exist precisely
         * because one of them was just switched off. */
        if (!clear && (!sel_enabled(it) || !sel_bool(it, "ha", false))) {
            continue;
        }
        uint16_t ecu = sel_u16(it, "ecu", 0);
        uint16_t did = sel_u16(it, "did", 0);
        uint16_t dlen = sel_u16(it, "len", 0);
        if (did == DERIVED_COP_HEAT_DID) {
            cop_heat_ecu = ecu;
        } else if (did == DERIVED_COP_EL_DID) {
            cop_el_ecu = ecu;
        }
        unsigned eb = did == DERIVED_EFF_POWER_DID ? 1u : did == DERIVED_EFF_FLOW_DID ? 2u
                    : did == DERIVED_EFF_VL_DID ? 4u : did == DERIVED_EFF_VALVE_DID ? 8u : 0u;
        if (eb && (!eff_ecu || eff_ecu == ecu)) {
            eff_ecu = ecu;
            eff_bits |= eb;
        }
        const char *mode = sel_str(it, "mode");
        bool flat = mode && strcmp(mode, "flat") == 0;

        char *json = o3e_db_json(did, dlen);
        o3e_node_t *node = json ? o3e_codec_compile(json) : NULL;
        free(json);
        if (!node) {
            continue;
        }
        ecu_device_prepare(&cfg, dev_id, sys, ecu);

        /* Same device name the poller puts into {device}; an empty one left
         * the state topic pointing nowhere (#37). */
        char device[48];
        poller_device_name(ecu, device, sizeof(device));
        char state_topic[256];
        mqtt_pub_topic(state_topic, sizeof(state_topic), ecu, did, node->id, device,
                       sel_str(it, "topic"));

        char path[192] = "";
        char tmpl[192] = "";
        /* The datapoint's own access flag decides whether its leaves get a
           control. Sub-fields rarely carry one of their own, so taking it from
           the root is both what the database means and what poller_write_now
           checks before it writes. */
        bool writable = (node->acc == O3E_ACC_RW);
        walk_leaves(&cfg, dev_id, state_topic, node,
                    node->id ? node->id : "datapoint", did, ecu,
                    path, sizeof(path), tmpl, sizeof(tmpl), flat, writable,
                    cJSON_GetObjectItemCaseSensitive(it, "labels"),
                    cJSON_GetObjectItemCaseSensitive(it, "range"), clear, 0);
        o3e_codec_free(node);
        count++;
    }
    cJSON_Delete(root);

    bool cop = !clear && cop_heat_ecu && cop_heat_ecu == cop_el_ecu;
    if (cop) {
        ecu_device_prepare(&cfg, dev_id, sys, cop_heat_ecu);
    }
    publish_derived(&cfg, dev_id, &DERIVED_COP, !cop);
    /* Not on a heat pump, which answers most of these too but has its COP. */
    bool eff = !clear && eff_bits == 15u && eff_ecu != cop_heat_ecu;
    if (eff) {
        ecu_device_prepare(&cfg, dev_id, sys, eff_ecu);
    }
    publish_derived(&cfg, dev_id, &DERIVED_EFF, !eff);
    cJSON_Delete(sys);
    s_dev.per_ecu = false;

    /* Not datapoints, so the walk never reaches them -- announced separately. */
    ha_disco_grid(&cfg, dev_id, clear);
    ha_disco_plant_image(clear);
    ha_disco_contacts(&cfg, dev_id, clear);

    /* Counted separately: "published for 19 datapoints" says nothing about
     * whether any of them became operable, and a control that never appears
     * looks exactly like a datapoint that is read-only. */
    /* Everything is taken back now; what the next walk announces is new. */
    if (clear) {
        ledger_restart();
    } else {
        ledger_flush();
    }

    ESP_LOGI(TAG, "discovery %s: %d datapoints, %d sensors, %d controls%s",
             clear ? "cleared" : "published", count, n_sensors, n_controls,
             (!clear && n_controls == 0 && !cfg.cmnd_topic[0])
                 ? " (no command topic configured)" : "");
}

/* The grid hold, as three entities of its own.
 *
 * It is not a datapoint, so the walk above never reaches it: it is a thing the
 * gateway does, not a value the bus carries. A switch to run it, a number for
 * how much, and a countdown -- because something overriding the installation's
 * own regulation should be visible and stoppable from wherever the operator
 * happens to be looking, not only on this device's own page.
 */
static void publish_extra_entity(const mqtt_cfg_t *cfg, const char *dev_id,
                                 const char *component, const char *object,
                                 const char *name, const char *state,
                                 const char *cmd, const char *extra, bool clear)
{
    /* Anything that only reads needs no command topic and counts as a sensor;
     * everything else is an operable control. `cmd` is where a control is
     * told what to do; NULL means the shared command topic. */
    bool is_sensor = strcmp(component, "sensor") == 0 ||
                     strcmp(component, "binary_sensor") == 0;
    if (!cmd) {
        cmd = cfg->cmnd_topic;
    }

    char topic[352];
    snprintf(topic, sizeof(topic), "%s/%s/%s/%s/config",
             cfg->ha_prefix, component, dev_id, object);
    if (clear) {
        pub_retained(topic, "");
        *(is_sensor ? &n_sensors : &n_controls) += 1;
        return;
    }
    /* A switch or a number with nowhere to send is furniture: it would sit in
     * Home Assistant looking operable and do nothing. The countdown is worth
     * having either way, since it only reads. */
    if (!is_sensor && !cmd[0]) {
        return;
    }

    char lwt[CFG_TOPIC_MAX + 8];
    snprintf(lwt, sizeof(lwt), "%s/LWT", cfg->base_topic);

    o3e_buf_t b;
    o3e_buf_init(&b);
    o3e_buf_adds(&b, "{\"name\": ");
    o3e_buf_add_json_str(&b, name);
    o3e_buf_adds(&b, ", \"state_topic\": ");
    o3e_buf_add_json_str(&b, state);
    o3e_buf_adds(&b, ", \"unique_id\": ");
    char uid[160];
    snprintf(uid, sizeof(uid), "%s_%s", dev_id, object);
    o3e_buf_add_json_str(&b, uid);
    add_entity_id(&b, cfg, component, name);
    if (!is_sensor) {
        o3e_buf_adds(&b, ", \"command_topic\": ");
        o3e_buf_add_json_str(&b, cmd);
    }
    o3e_buf_adds(&b, ", ");
    o3e_buf_adds(&b, extra);
    o3e_buf_adds(&b, ", \"availability_topic\": ");
    o3e_buf_add_json_str(&b, lwt);
    o3e_buf_adds(&b, ", \"payload_available\": \"online\""
                     ", \"payload_not_available\": \"offline\"");
    o3e_buf_adds(&b, ", \"device\": {\"identifiers\": [");
    o3e_buf_add_json_str(&b, dev_id);
    o3e_buf_adds(&b, "]}}");
    if (!b.oom && b.buf) {
        pub_retained(topic, b.buf);
        *(is_sensor ? &n_sensors : &n_controls) += 1;
    }
    o3e_buf_free(&b);
}

/* Everything the hold publishes lives in one JSON message on <base>/hold, so
 * its entities differ only in which field they pick out of it. */
static void publish_hold_entity(const mqtt_cfg_t *cfg, const char *dev_id,
                                const char *component, const char *object,
                                const char *name, const char *extra, bool clear)
{
    char state[CFG_TOPIC_MAX + 8];
    snprintf(state, sizeof(state), "%s/hold", cfg->base_topic);
    publish_extra_entity(cfg, dev_id, component, object, name, state, NULL, extra, clear);
}

/* Is there a battery storage to charge? One configured for grid charging,
 * or a Vitocharge (EMCU) in the scan. Without one the six entities below
 * would be controls for nothing (textlastig, #27). */
static bool storage_present(void)
{
    sys_cfg_t sys;
    sys_cfg_get(&sys);
    if (sys.grid_ecu) {
        return true;
    }
    char *raw = app_config_read_file(CFG_SYSTEM_PATH);
    cJSON *root = raw ? cJSON_Parse(raw) : NULL;
    free(raw);
    bool found = false;
    const cJSON *dev;
    cJSON_ArrayForEach(dev, cJSON_GetObjectItem(root, "devices")) {
        const cJSON *prop = cJSON_GetObjectItem(dev, "prop");
        if (cJSON_IsString(prop) && strncmp(prop->valuestring, "EMCU", 4) == 0) {
            found = true;
            break;
        }
    }
    cJSON_Delete(root);
    return found;
}

static void ha_disco_grid(const mqtt_cfg_t *cfg, const char *dev_id, bool clear)
{
    /* No storage: retract, so entities announced by an earlier firmware go.
     * Those retractions are not entities of this gateway and are not
     * counted. */
    bool absent = !clear && !storage_present();
    int keep_s = n_sensors, keep_c = n_controls;
    clear = clear || absent;
    publish_hold_entity(cfg, dev_id, "switch", "grid_hold",
        "Aus dem Netz laden",
        "\"value_template\": \"{{ 'ON' if value_json.active else 'OFF' }}\", "
        "\"payload_on\": \"{\\\"mode\\\": \\\"grid\\\", \\\"on\\\": true}\", "
        "\"payload_off\": \"{\\\"mode\\\": \\\"grid\\\", \\\"on\\\": false}\", "
        "\"icon\": \"mdi:transmission-tower-import\"", clear);

    char num[320];
    snprintf(num, sizeof(num),
        "\"value_template\": \"{{ value_json.power }}\", "
        "\"command_template\": \"{\\\"mode\\\": \\\"grid\\\", "
        "\\\"power\\\": {{ value }}}\", "
        "\"min\": 100, \"max\": %d, \"step\": 100, \"mode\": \"box\", "
        "\"unit_of_measurement\": \"W\", \"icon\": \"mdi:flash\"",
        GRID_HOLD_MAX_W);
    publish_hold_entity(cfg, dev_id, "number", "grid_power",
                        "Netzladeleistung", num, clear);

    snprintf(num, sizeof(num),
        "\"value_template\": \"{{ value_json.minutes }}\", "
        "\"command_template\": \"{\\\"mode\\\": \\\"grid\\\", "
        "\\\"minutes\\\": {{ value }}}\", "
        "\"min\": 1, \"max\": %d, \"step\": 1, \"mode\": \"box\", "
        "\"unit_of_measurement\": \"min\", \"icon\": \"mdi:timer-outline\"",
        GRID_HOLD_MAX_S / 60);
    publish_hold_entity(cfg, dev_id, "number", "grid_minutes",
                        "Netzladedauer", num, clear);

    publish_hold_entity(cfg, dev_id, "sensor", "grid_remaining",
        "Netzladen Restzeit",
        "\"value_template\": \"{{ value_json.remainingS }}\", "
        "\"unit_of_measurement\": \"s\", \"device_class\": \"duration\", "
        "\"icon\": \"mdi:timer-sand\"", clear);

    /* The storage's own limits, as a mode rather than two numbers: only the
     * extremes are written, so there is nothing to dial. */
    publish_hold_entity(cfg, dev_id, "select", "storage_mode",
        "Speicher-Betriebsart",
        "\"value_template\": \"{{ value_json.storage }}\", "
        "\"command_template\": \"{\\\"mode\\\": \\\"storage\\\", "
        "\\\"storage\\\": \\\"{{ value }}\\\"}\", "
        "\"options\": [\"normal\", \"steht still\", \"nur laden\", "
        "\"nur entladen\"], \"icon\": \"mdi:battery-lock\"", clear);

    publish_hold_entity(cfg, dev_id, "sensor", "storage_remaining",
        "Speicher-Betriebsart Restzeit",
        "\"value_template\": \"{{ value_json.storageRemainingS }}\", "
        "\"unit_of_measurement\": \"s\", \"device_class\": \"duration\", "
        "\"icon\": \"mdi:timer-sand\"", clear);
    if (absent) {
        n_sensors = keep_s;
        n_controls = keep_c;
    }
}

void ha_disco_counts(int *sensors, int *controls)
{
    if (sensors) {
        *sensors = n_sensors;
    }
    if (controls) {
        *controls = n_controls;
    }
}

/* Last known machine state, as the picture shows it. Unknown means moving:
 * until someone has looked, the picture is the plain one. */
static bool s_plant_comp = true;
static bool s_plant_pump = true;
static int  s_plant_valve = -1;   /* boiler: 0 heating, 2 hot water */
static int  s_plant_burner = -1;  /* boiler: 0 off, 1 burning, -1 unknown */

/* Idle circuits stand still: a style rule appended inside the document
 * overrides the animation the web interface put there. Takes ownership of
 * `svg` and returns the document to publish (the same one when nothing
 * stands still or memory is short). */
static char *plant_styled(char *svg)
{
    bool one_way = s_plant_valve == 0 || s_plant_valve == 2;
    if (s_plant_comp && s_plant_pump && !one_way && s_plant_burner != 0) {
        return svg;
    }
    char *end = strstr(svg, "</svg>");
    if (!end) {
        return svg;
    }
    char rule[160];
    snprintf(rule, sizeof(rule), "<style>%s%s%s</style>",
             (!s_plant_comp && !s_plant_pump) ? ".pipe{animation:none}"
             : !s_plant_comp ? ".hi,.lo{animation:none}"
             : !s_plant_pump ? ".flow,.ret{animation:none}" : "",
             s_plant_valve == 0 ? ".leg-dhw{animation:none}"
             : s_plant_valve == 2 ? ".leg-hk{animation:none}" : "",
             s_plant_burner == 0 ? ".flame{stroke:#6b7280}" : "");
    size_t head = (size_t)(end - svg);
    char *with = malloc(strlen(svg) + strlen(rule) + 1);
    if (!with) {
        return svg;
    }
    memcpy(with, svg, head);
    strcpy(with + head, rule);
    strcat(with, end);
    free(svg);
    return with;
}

/* One image entity's discovery config, or its retraction. */
static void plant_image_config(const mqtt_cfg_t *cfg, const char *dev_id,
                               const char *object, const char *name,
                               const char *image_topic, bool clear)
{
    char conf[352];
    snprintf(conf, sizeof(conf), "%s/image/%s/%s/config", cfg->ha_prefix, dev_id, object);
    if (clear || !cfg->ha_discovery) {
        if (clear) {
            pub_retained(conf, "");
        }
        return;
    }
    o3e_buf_t b;
    o3e_buf_init(&b);
    o3e_buf_adds(&b, "{\"name\": ");
    o3e_buf_add_json_str(&b, name);
    o3e_buf_adds(&b, ", \"image_topic\": ");
    o3e_buf_add_json_str(&b, image_topic);
    o3e_buf_adds(&b, ", \"content_type\": \"image/svg+xml\", \"unique_id\": ");
    char uid[64];
    snprintf(uid, sizeof(uid), "%s_%s", dev_id, object);
    o3e_buf_add_json_str(&b, uid);
    add_entity_id(&b, cfg, "image", name);
    o3e_buf_adds(&b, ", \"device\": {\"identifiers\": [");
    o3e_buf_add_json_str(&b, dev_id);
    o3e_buf_adds(&b, "]}}");
    if (!b.oom && b.buf) {
        pub_retained(conf, b.buf);
    }
    o3e_buf_free(&b);
}

/* `text` Base64-coded, retained on `topic`. */
static void pub_base64(const char *topic, const char *text)
{
    size_t len = strlen(text);
    size_t need = 0;
    mbedtls_base64_encode(NULL, 0, &need, (const unsigned char *)text, len);
    char *b64 = malloc(need + 1);
    if (!b64) {
        return;
    }
    size_t olen = 0;
    if (mbedtls_base64_encode((unsigned char *)b64, need, &olen,
                              (const unsigned char *)text, len) == 0) {
        b64[olen] = '\0';
        mqtt_pub_raw(topic, b64, true);
    }
    free(b64);
}

bool ha_disco_curve_image(int circuit, const char *name, const char *svg)
{
    mqtt_cfg_t cfg;
    mqtt_cfg_get(&cfg);
    if (!cfg.enabled || !mqtt_pub_connected() || circuit < 1 || circuit > 8) {
        return false;
    }
    char dev_id[32];
    device_id(dev_id, sizeof(dev_id));
    char topic[CFG_TOPIC_MAX + 16];
    snprintf(topic, sizeof(topic), "%s/curve/%d", cfg.base_topic, circuit);
    char t64[CFG_TOPIC_MAX + 24];
    snprintf(t64, sizeof(t64), "%s/b64", topic);
    char object[16];
    snprintf(object, sizeof(object), "curve_%d", circuit);
    if (!svg) {
        mqtt_pub_raw(topic, "", true);
        mqtt_pub_raw(t64, "", true);
        /* Not through the ledger: plant_image.c keeps its own record of
         * which curves are out, and a full clear in between would make the
         * ledger forget this one. */
        char conf[352];
        snprintf(conf, sizeof(conf), "%s/image/%s/%s/config", cfg.ha_prefix, dev_id, object);
        mqtt_pub_raw(conf, "", true);
        return true;
    }
    mqtt_pub_raw(topic, svg, true);
    pub_base64(t64, svg);
    char label[96];
    if (name && name[0]) {
        snprintf(label, sizeof(label), "Heizkennlinie %s", name);
    } else {
        snprintf(label, sizeof(label), "Heizkennlinie Heizkreis %d", circuit);
    }
    plant_image_config(&cfg, dev_id, object, label, topic, false);
    return true;
}

void ha_disco_plant_live(const char *svg)
{
    mqtt_cfg_t cfg;
    mqtt_cfg_get(&cfg);
    if (!cfg.enabled || !mqtt_pub_connected() || !svg) {
        return;
    }
    char dev_id[32];
    device_id(dev_id, sizeof(dev_id));
    char topic[CFG_TOPIC_MAX + 16];
    snprintf(topic, sizeof(topic), "%s/plant/live", cfg.base_topic);
    char *copy = strdup(svg);
    if (!copy) {
        return;
    }
    copy = plant_styled(copy);
    pub_retained(topic, copy);
    /* The same picture Base64-coded on <base>/plant/live/b64: Grafana's image
     * panels take a data URL but not raw SVG text (lingej, #22). */
    char t64[CFG_TOPIC_MAX + 24];
    snprintf(t64, sizeof(t64), "%s/plant/live/b64", cfg.base_topic);
    pub_base64(t64, copy);
    free(copy);
    plant_image_config(&cfg, dev_id, "plant_live", "Anlagenschema live", topic, false);
    ledger_flush();
}

void ha_disco_plant_state(bool compressor_running, bool pump_running)
{
    if (compressor_running == s_plant_comp && pump_running == s_plant_pump) {
        return;
    }
    s_plant_comp = compressor_running;
    s_plant_pump = pump_running;
    ha_disco_plant_image(false);
}

void ha_disco_plant_valve(int position)
{
    if (position == s_plant_valve) {
        return;
    }
    s_plant_valve = position;
    ha_disco_plant_image(false);
}

void ha_disco_plant_burner(int burning)
{
    if (burning == s_plant_burner) {
        return;
    }
    s_plant_burner = burning;
    ha_disco_plant_image(false);
}

void ha_disco_plant_image(bool clear)
{
    mqtt_cfg_t cfg;
    mqtt_cfg_get(&cfg);
    if (!cfg.enabled || !mqtt_pub_connected()) {
        return;
    }
    char dev_id[32];
    device_id(dev_id, sizeof(dev_id));
    char topic[CFG_TOPIC_MAX + 16];
    snprintf(topic, sizeof(topic), "%s/plant/svg", cfg.base_topic);
    char conf[352];
    snprintf(conf, sizeof(conf), "%s/image/%s/plant/config", cfg.ha_prefix, dev_id);

    char *svg = clear ? NULL : app_config_read_file(CFG_WWW_DIR "/plant.svg");
    /* Only a real picture goes out; a missing file, or the wrong file handed
     * back by a test stub, must not become a retained payload. */
    bool have = svg && strncmp(svg, "<svg", 4) == 0;
    if (!have) {
        free(svg);
        pub_retained(topic, "");
        pub_retained(conf, "");
        /* The filled picture goes with it; plant_image.c renders a new one
         * within a minute if the template is still there. */
        char live[CFG_TOPIC_MAX + 16];
        snprintf(live, sizeof(live), "%s/plant/live", cfg.base_topic);
        pub_retained(live, "");
        plant_image_config(&cfg, dev_id, "plant_live", "", live, true);
        return;
    }
    svg = plant_styled(svg);
    pub_retained(topic, svg);
    free(svg);
    if (!cfg.ha_discovery) {
        return;
    }
    o3e_buf_t b;
    o3e_buf_init(&b);
    o3e_buf_adds(&b, "{\"name\": \"Anlagenschema\", \"image_topic\": ");
    o3e_buf_add_json_str(&b, topic);
    o3e_buf_adds(&b, ", \"content_type\": \"image/svg+xml\", \"unique_id\": ");
    char uid[48];
    snprintf(uid, sizeof(uid), "%s_plant", dev_id);
    o3e_buf_add_json_str(&b, uid);
    add_entity_id(&b, &cfg, "image", "Anlagenschema");
    o3e_buf_adds(&b, ", \"device\": {\"identifiers\": [");
    o3e_buf_add_json_str(&b, dev_id);
    o3e_buf_adds(&b, "]}}");
    if (!b.oom && b.buf) {
        pub_retained(conf, b.buf);
    }
    o3e_buf_free(&b);
    ledger_flush();
}

void ha_disco_publish_all(void) { ha_disco_walk_selection(false); }
void ha_disco_clear_all(void)   { ha_disco_walk_selection(true); }

/* The two pins: a binary sensor per input, a switch per output.
 *
 * A doorbell is the reason the inputs exist, and a doorbell is worth exactly
 * one entity: it is on while somebody is pressing and off otherwise. The
 * device class is the user's, because only they know whether the thing on
 * the wire is a bell, a door, a float switch or a fault relay -- and the
 * class is what decides the icon and the wording Home Assistant uses for
 * both states.
 *
 * An output is a switch whose command topic is its own <base>/output/<name>/set
 * rather than the shared command topic: ON and OFF as payloads, nothing to
 * template, and it works the same for whoever is not Home Assistant.
 */
/* The DS18B20 probes on a pin in 1-Wire mode (onewire.h): one temperature
 * sensor each, keyed by the probe's ROM address so renaming the pin or adding
 * a second probe keeps its history. Probes announced earlier and gone now are
 * retracted -- as far as this run of the firmware remembers them. */
static uint64_t s_ow_announced[CONTACT_COUNT][ONEWIRE_MAX_PROBES];
static int      s_ow_n[CONTACT_COUNT];

static void ha_disco_probes(const mqtt_cfg_t *cfg, const char *dev_id,
                            const contact_cfg_t *c, int idx, bool clear)
{
    onewire_probe_t pr[ONEWIRE_MAX_PROBES];
    int n = clear ? 0 : onewire_probes(idx, pr, ONEWIRE_MAX_PROBES);
    char object[40];

    for (int k = 0; k < s_ow_n[idx]; k++) {
        bool still = false;
        for (int m = 0; m < n; m++) {
            still |= pr[m].rom == s_ow_announced[idx][k];
        }
        if (!still) {
            snprintf(object, sizeof(object), "ow_%016" PRIx64, s_ow_announced[idx][k]);
            publish_extra_entity(cfg, dev_id, "sensor", object, "", "", NULL, "", true);
        }
    }
    s_ow_n[idx] = n;
    const char *base = c->name[0] ? c->name : contact_default_name(c, idx);
    for (int m = 0; m < n; m++) {
        s_ow_announced[idx][m] = pr[m].rom;
        snprintf(object, sizeof(object), "ow_%016" PRIx64, pr[m].rom);
        char name[CONTACT_NAME_MAX + 8];
        if (n > 1) {
            snprintf(name, sizeof(name), "%s %d", base, m + 1);
        } else {
            snprintf(name, sizeof(name), "%s", base);
        }
        char sub[CONTACT_NAME_MAX * 2 + 32];
        contact_ow_topic(c, idx, pr[m].rom, n, sub, sizeof(sub));
        char state[CFG_TOPIC_MAX + sizeof(sub) + 2];
        snprintf(state, sizeof(state), "%s/%s", cfg->base_topic, sub);
        /* "-" for a failed reading: unknown, not a value of zero. */
        publish_extra_entity(cfg, dev_id, "sensor", object, name, state, NULL,
                             "\"device_class\": \"temperature\", "
                             "\"unit_of_measurement\": \"\u00b0C\", "
                             "\"state_class\": \"measurement\", "
                             "\"suggested_display_precision\": 1, "
                             "\"value_template\": \"{{ value | float(None) }}\"",
                             false);
    }
}

static void ha_disco_contacts(const mqtt_cfg_t *cfg, const char *dev_id, bool clear)
{
    sys_cfg_t sys;
    sys_cfg_get(&sys);

    for (int i = 0; i < CONTACT_COUNT; i++) {
        char object[32];
        snprintf(object, sizeof(object), "contact%d", i + 1);
        bool output = sys.contact[i].mode == CONTACT_MODE_OUTPUT;
        bool onewire = sys.contact[i].mode == CONTACT_MODE_ONEWIRE;

        /* Retracted rather than skipped: switching a pin off has to remove
         * its entity, or Home Assistant keeps one that is permanently
         * unavailable and nothing says why. The same pin may have been the
         * other kind a moment ago, so the other component's entity goes too;
         * retracting what was never announced is a harmless empty publish. */
        char topic[352];
        if (clear || !sys.contact[i].enabled || output || onewire) {
            snprintf(topic, sizeof(topic), "%s/binary_sensor/%s/%s/config",
                     cfg->ha_prefix, dev_id, object);
            pub_retained(topic, "");
        }
        if (clear || !sys.contact[i].enabled || !output) {
            snprintf(topic, sizeof(topic), "%s/switch/%s/%s/config",
                     cfg->ha_prefix, dev_id, object);
            pub_retained(topic, "");
        }
        ha_disco_probes(cfg, dev_id, &sys.contact[i], i,
                        clear || !sys.contact[i].enabled || !onewire);
        if (clear || !sys.contact[i].enabled || onewire) {
            if (clear) {
                *(output ? &n_controls : &n_sensors) += 1;
            }
            continue;
        }

        char slug[CONTACT_NAME_MAX * 2];
        contact_slug(&sys.contact[i], i, slug, sizeof(slug));
        const char *name = sys.contact[i].name[0] ? sys.contact[i].name
                                                  : contact_default_name(&sys.contact[i], i);
        char state[CFG_TOPIC_MAX + sizeof(slug) + 16];

        if (output) {
            snprintf(state, sizeof(state), "%s/output/%s", cfg->base_topic, slug);
            char cmd[sizeof(state) + 4];
            snprintf(cmd, sizeof(cmd), "%s/set", state);
            publish_extra_entity(cfg, dev_id, "switch", object, name, state, cmd,
                                 "\"payload_on\": \"ON\", \"payload_off\": \"OFF\", "
                                 "\"icon\": \"mdi:electric-switch\"", false);
            continue;
        }

        snprintf(state, sizeof(state), "%s/contact/%s", cfg->base_topic, slug);
        char extra[192];
        int o = snprintf(extra, sizeof(extra),
                         "\"payload_on\": \"ON\", \"payload_off\": \"OFF\"");
        if (sys.contact[i].device_class[0]) {
            snprintf(extra + o, sizeof(extra) - o, ", \"device_class\": \"%s\"",
                     sys.contact[i].device_class);
        }
        publish_extra_entity(cfg, dev_id, "binary_sensor", object, name, state,
                             NULL, extra, false);
    }
}
