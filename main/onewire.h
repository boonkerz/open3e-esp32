/* DS18B20 temperature probes on the two spare pins (discussion #27).
 *
 * A pin set to the 1-Wire mode under Einstellungen -> Gerät becomes a 1-Wire
 * bus: the probes on it are found by their ROM address, read every
 * `ow_interval_s` seconds, and published retained on
 * <base>/temperature/<slug> -- or <slug>_<address> when several share the
 * pin -- with a Home Assistant sensor each, whose unique_id is the probe's
 * address, so it survives renaming the pin and reordering the probes.
 *
 * The bit timing comes from the RMT peripheral (espressif/onewire_bus), so
 * WiFi interrupts and the CAN receive path cannot stretch a time slot. A
 * reading costs 800 ms of waiting for the conversion, spent in this task's
 * own vTaskDelay.
 *
 * The pins are unprotected and on the logic side of the board: only the CAN
 * part is isolated. Short leads, 4.7 kOhm to 3V3; see docs/kontakte.md.
 */
#ifndef O3E_ONEWIRE_H
#define O3E_ONEWIRE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "contact.h"

#define ONEWIRE_MAX_PROBES 8

typedef struct {
    uint64_t rom;          /* 64-bit ROM address, family code in the low byte */
    float    temp_c;
    bool     valid;        /* the last reading succeeded */
} onewire_probe_t;

/* (Re)configure from the settings and start the task once. Called together
 * with contact_start(). */
void onewire_start(void);

/* The probes found on pin `idx` (0 or 1); returns how many, up to `max`. */
int onewire_probes(int idx, onewire_probe_t *out, int max);

/* Republish the last readings, retained, after an MQTT (re)connect. */
void onewire_publish(void);

#endif /* O3E_ONEWIRE_H */
