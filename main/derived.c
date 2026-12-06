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

/* Boiler efficiency (derived.h). */
#define EFF_MAX_AGE_MS 120000u
#define EFF_SETTLE_MS  300000u
#define EFF_WINDOW_MS  300000u
#define EFF_SAMPLES    32
#define EFF_MIN_SAMPLES 3
/* kWh per m³ and kelvin, i.e. W per (l/h) and kelvin: density times
 * specific heat of water at around 40 °C, 992 kg/m³ * 4.18 kJ/(kg K) / 3600.
 * Dreman65 used 977.8 kg/m³ (water at 70 °C), giving 1.138: one percent. */
#define EFF_WATER_KWH_M3K 1.152
/* Outside this, a reading is a transient, not an efficiency. */
#define EFF_MIN_PCT 50.0
#define EFF_MAX_PCT 110.0

enum { EV_POWER, EV_FLOW, EV_RET, EV_VL, EV_VALVE, EV_N };

static struct {
    uint16_t ecu;
    double   v[EV_N];
    uint32_t ms[EV_N];          /* 0 = never read */
    uint32_t heating_since;     /* 0 = not heating with the burner on */
    struct { double heat, power; uint32_t ms; } s[EFF_SAMPLES];
    int      n, head;
    /* What derived_efficiency() reports; written by the poller task only. */
    volatile float    last_pct;
    volatile uint32_t last_ms;  /* 0 = none */
} eff;

/* The number of a decoded datapoint: the value itself, or `field` of an
 * object, or its "Actual" when no field is named. */
static bool decoded_number(const cJSON *v, const char *field, double *out)
{
    const cJSON *n = v;
    if (cJSON_IsObject(v)) {
        n = cJSON_GetObjectItemCaseSensitive(v, field ? field : "Actual");
    }
    if (!cJSON_IsNumber(n)) {
        return false;
    }
    *out = n->valuedouble;
    return true;
}

static cJSON *decode(const o3e_node_t *codec, const uint8_t *raw, size_t len)
{
    char *json = o3e_codec_decode_json(codec, raw, len);
    cJSON *v = json ? cJSON_Parse(json) : NULL;
    free(json);
    return v;
}

static uint32_t now_ms(void)
{
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    return now ? now : 1;
}

static void publish(uint16_t ecu, const char *name, const char *text)
{
    char topic[160];
    mqtt_pub_topic(topic, sizeof(topic), ecu, 0, "", "", name);
    mqtt_pub_raw(topic, text, true);
}

static void feed_cop(uint16_t ecu, uint16_t did, double x, uint32_t now)
{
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
    publish(ecu, DERIVED_COP_TOPIC, text);
}

static void eff_none(uint16_t ecu)
{
    eff.last_ms = 0;
    publish(ecu, DERIVED_EFF_TOPIC, "-");
}

/* A new value is in; a sample is taken each time the burner power is read,
 * so one per polling round. */
static void feed_eff(uint16_t ecu, uint16_t did, const cJSON *v, uint32_t now)
{
    /* A heat pump answers 1190, 1043 and 268 as well, but it has its COP;
     * its controller also rejects 386, so this is belt and braces. */
    if (cop.ecu == ecu && cop.heat_ms) {
        return;
    }
    if (eff.ecu != ecu) {
        eff.ecu = ecu;
        for (int i = 0; i < EV_N; i++) {
            eff.ms[i] = 0;
        }
        eff.heating_since = 0;
        eff.n = 0;
    }
    double x;
    switch (did) {
    case DERIVED_EFF_POWER_DID:
        if (!decoded_number(v, "Power", &x)) return;
        eff.v[EV_POWER] = x; eff.ms[EV_POWER] = now;
        break;
    case DERIVED_EFF_FLOW_DID:
        if (decoded_number(v, "Actual", &x)) { eff.v[EV_FLOW] = x; eff.ms[EV_FLOW] = now; }
        if (decoded_number(v, "Temperature", &x)) { eff.v[EV_RET] = x; eff.ms[EV_RET] = now; }
        return;
    case DERIVED_EFF_VL_DID:
        if (decoded_number(v, "Actual", &x)) { eff.v[EV_VL] = x; eff.ms[EV_VL] = now; }
        return;
    case DERIVED_EFF_VALVE_DID:
        if (decoded_number(v, NULL, &x)) { eff.v[EV_VALVE] = x; eff.ms[EV_VALVE] = now; }
        return;
    default:
        return;
    }

    /* Only the burner power gets this far. Without all of the others, fresh,
     * this is not a boiler with a flow sensor, or not all are selected. */
    for (int i = 0; i < EV_N; i++) {
        if (!eff.ms[i] || now - eff.ms[i] > EFF_MAX_AGE_MS) {
            return;
        }
    }
    if ((int)eff.v[EV_VALVE] != 0 || eff.v[EV_POWER] <= 0) {
        /* hot water, or the burner is off: start over when it heats again */
        eff.heating_since = 0;
        eff.n = 0;
        eff_none(ecu);
        return;
    }
    if (!eff.heating_since) {
        eff.heating_since = now;
    }
    if (now - eff.heating_since < EFF_SETTLE_MS) {
        eff_none(ecu);
        return;
    }

    double heat = eff.v[EV_FLOW] / 1000.0 * EFF_WATER_KWH_M3K
                  * (eff.v[EV_VL] - eff.v[EV_RET]);
    eff.s[eff.head].heat = heat;
    eff.s[eff.head].power = eff.v[EV_POWER];
    eff.s[eff.head].ms = now;
    eff.head = (eff.head + 1) % EFF_SAMPLES;
    if (eff.n < EFF_SAMPLES) {
        eff.n++;
    }

    /* Energy in over energy out across the window, not a mean of ratios:
     * a sample at low power with a coarse 0.1 kW step weighs less. */
    double sh = 0, sp = 0;
    int used = 0;
    for (int i = 0; i < eff.n; i++) {
        int k = (eff.head - 1 - i + EFF_SAMPLES) % EFF_SAMPLES;
        if (now - eff.s[k].ms > EFF_WINDOW_MS) {
            break;
        }
        sh += eff.s[k].heat;
        sp += eff.s[k].power;
        used++;
    }
    eff.n = used;
    if (used < EFF_MIN_SAMPLES || sp <= 0) {
        eff_none(ecu);
        return;
    }
    double pct = sh / sp * 100.0;
    if (pct < EFF_MIN_PCT || pct > EFF_MAX_PCT) {
        eff_none(ecu);
        return;
    }
    eff.last_pct = (float)pct;
    eff.last_ms = now;
    char text[16];
    snprintf(text, sizeof(text), "%.1f", pct);
    publish(ecu, DERIVED_EFF_TOPIC, text);
}

bool derived_efficiency(double *pct)
{
    uint32_t at = eff.last_ms;
    if (!at || now_ms() - at > EFF_MAX_AGE_MS) {
        return false;
    }
    *pct = eff.last_pct;
    return true;
}

void derived_feed(uint16_t ecu, uint16_t did, const o3e_node_t *codec,
                  const uint8_t *raw, size_t len)
{
    bool is_cop = did == DERIVED_COP_HEAT_DID || did == DERIVED_COP_EL_DID;
    bool is_eff = did == DERIVED_EFF_POWER_DID || did == DERIVED_EFF_FLOW_DID
                  || did == DERIVED_EFF_VL_DID || did == DERIVED_EFF_VALVE_DID;
    if (!codec || (!is_cop && !is_eff)) {
        return;
    }
    cJSON *v = decode(codec, raw, len);
    if (!v) {
        return;
    }
    uint32_t now = now_ms();
    double x;
    if (is_cop && decoded_number(v, NULL, &x)) {
        feed_cop(ecu, did, x, now);
    }
    if (is_eff) {
        feed_eff(ecu, did, v, now);
    }
    cJSON_Delete(v);
}
