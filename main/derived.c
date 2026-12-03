#include "derived.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#include "cJSON.h"
#include "esp_timer.h"

#include "mqtt_pub.h"

/* Two readings belong together only if neither is much older than the
 * other's polling interval allows; a heat value from before the compressor
 * stopped divided by a fresh standstill reading is not a COP. */
#define COP_MAX_AGE_MS 120000u

static struct {
    uint16_t ecu;
    double   heat, el;
    uint32_t heat_ms, el_ms;   /* 0 = never read */
} cop;

static bool scalar_value(const o3e_node_t *codec, const uint8_t *raw, size_t len,
                         double *out)
{
    char *json = o3e_codec_decode_json(codec, raw, len);
    cJSON *v = json ? cJSON_Parse(json) : NULL;
    free(json);
    const cJSON *n = v;
    if (cJSON_IsObject(v)) {
        n = cJSON_GetObjectItemCaseSensitive(v, "Actual");
    }
    bool ok = cJSON_IsNumber(n);
    if (ok) {
        *out = n->valuedouble;
    }
    cJSON_Delete(v);
    return ok;
}

void derived_feed(uint16_t ecu, uint16_t did, const o3e_node_t *codec,
                  const uint8_t *raw, size_t len)
{
    if (did != DERIVED_COP_HEAT_DID && did != DERIVED_COP_EL_DID) {
        return;
    }
    double x;
    if (!codec || !scalar_value(codec, raw, len, &x)) {
        return;
    }
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    if (now == 0) {
        now = 1;
    }
    /* One heat pump per gateway; should two units report both, the last
     * one to be read wins rather than mixing them. */
    if (cop.ecu != ecu) {
        cop.ecu = ecu;
        cop.heat_ms = cop.el_ms = 0;
    }
    if (did == DERIVED_COP_HEAT_DID) {
        cop.heat = x;
        cop.heat_ms = now;
    } else {
        cop.el = x;
        cop.el_ms = now;
    }
    if (!cop.heat_ms || !cop.el_ms
        || now - cop.heat_ms > COP_MAX_AGE_MS || now - cop.el_ms > COP_MAX_AGE_MS) {
        return;
    }

    char text[16];
    if (cop.heat > 0 && cop.el > 0) {
        snprintf(text, sizeof(text), "%.2f", cop.heat / cop.el);
    } else {
        snprintf(text, sizeof(text), "-");
    }
    char topic[160];
    mqtt_pub_topic(topic, sizeof(topic), ecu, 0, "", "", DERIVED_COP_TOPIC);
    mqtt_pub_raw(topic, text, true);
}
