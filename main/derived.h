#ifndef O3E_DERIVED_H
#define O3E_DERIVED_H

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

/* Called by the poller after every successful read. */
void derived_feed(uint16_t ecu, uint16_t did, const o3e_node_t *codec,
                  const uint8_t *raw, size_t len);

#endif /* O3E_DERIVED_H */
