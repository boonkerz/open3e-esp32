#ifndef O3E_DERIVED_H
#define O3E_DERIVED_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "o3e_codec.h"

/*
 * Values the gateway works out from datapoints it reads anyway.
 *
 * COP of a heat pump: thermal power of the refrigerant circuit (DID 2494)
 * over its electrical power (DID 2486), the same two numbers the plant
 * picture shows as "Wärme" and "elektrisch". Published on <base>/COP each
 * time one of the two is read, as long as the other is recent; "-" while
 * the compressor stands, when there is no COP to speak of.
 */
#define DERIVED_COP_HEAT_DID 2494
#define DERIVED_COP_EL_DID   2486
#define DERIVED_COP_TOPIC    "COP"

/*
 * Efficiency of a gas boiler (discussion #30, Dreman65): heat into the water,
 * flow rate (1043 Actual, l/h) times flow minus return (268 Actual, 1043
 * Temperature), over the burner's thermal power (1190 Power, kW). Only
 * while the diverter valve (386) stands on heating and the burner runs, and
 * only once both have done so for EFF_SETTLE_MS: after a switch from hot
 * water, flow, return and power swing for minutes and give nonsense, even
 * below zero. Averaged over EFF_WINDOW_MS because 1190 comes in steps of
 * 0.1 kW. Published as a percentage on <base>/Efficiency, "-" otherwise.
 * Only devices with a flow sensor (Vitodens 3xx) have 1043.
 */
#define DERIVED_EFF_POWER_DID 1190
#define DERIVED_EFF_FLOW_DID  1043   /* flow rate and return temperature */
#define DERIVED_EFF_VL_DID    268
#define DERIVED_EFF_VALVE_DID 386
#define DERIVED_EFF_TOPIC     "Efficiency"

/* The efficiency last published, in percent; false while there is none. */
bool derived_efficiency(double *pct);

/* Called by the poller after every successful read. */
void derived_feed(uint16_t ecu, uint16_t did, const o3e_node_t *codec,
                  const uint8_t *raw, size_t len);

#endif /* O3E_DERIVED_H */
