#ifndef GATEWAY_HARNESS_H
#define GATEWAY_HARNESS_H

/* The gateway's tests: the shared harness plus the suites in other files. */
#include "../../firmware/test/harness.h"
#include <string.h>

#include "session.h"
#include "tado.h"

/* Shorthands the tests use; the gateway builds these from its rooms. */

/* A sensor's configuration (trace off, home_id, its zone roles). */
static inline size_t tado_device_config(uint8_t *out, size_t cap, uint32_t home_id,
                                        const struct tado_zone_role *roles, size_t n_roles)
{
    struct tado_device_doc d = {.shape = TADO_DOC_SENSOR, .home_id = home_id, .roles = roles, .n_roles = n_roles};
    return tado_device_document(out, cap, &d);
}

/* A heating zone with owner as its only member, owner and measuring endpoint. */
static inline size_t tado_zone_with_owner(uint8_t *out, size_t cap, const uint8_t owner[8])
{
    struct tado_zone_member m = {.valve = false};
    memcpy(m.eui, owner, 8);
    struct tado_zone_doc z = {.members = &m, .n_members = 1};
    return tado_zone_document(out, cap, &z);
}

/* owner (a sensor) as the zone's only member. */
static inline bool session_set_zone(struct session *s, uint8_t zone, const uint8_t owner[8])
{
    struct tado_zone_member m = {.valve = false};
    memcpy(m.eui, owner, 8);
    return session_set_zone_members(s, zone, &m, 1);
}

/* A zone at home and on at setpoint (centi-C); with overlay >= 0 a manual
 * overlay at that setpoint, else 6240=0: the shape most tests need. */
static inline size_t home_state(uint8_t *out, size_t cap, uint16_t setpoint, int32_t overlay)
{
    struct tado_zone_block b = {.on = true, .setpoint = setpoint};
    if (overlay >= 0) {
        b.overlay = TADO_OVERLAY_MANUAL;
        b.overlay_on = true;
        b.overlay_setpoint = (uint16_t)overlay;
    }
    return tado_zone_block(out, cap, &b);
}

void run_session_tests(void);
void run_hlc_tests(void);
void run_gateway_tests(void);
void run_ha_tests(void);
void run_schedule_tests(void);
void run_zonectl_tests(void);
void run_z2m_tests(void);
void run_logbook_tests(void);
void run_netcfg_tests(void);
void run_web_tests(void);

#endif
