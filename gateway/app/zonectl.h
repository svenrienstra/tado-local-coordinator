#ifndef ZONECTL_H
#define ZONECTL_H

#include <stdbool.h>
#include <stdint.h>

/* The zone controller of a tado valve, for a room the gateway measures
 * itself (docs/PLAN.md "Virtual devices"). It is the valve's own
 * (ctrl_pct_update, freedo tado/zone_pid.go), in centi-degrees and percent:
 *
 *   Kp*(SP-T)/2000 + Ki*integ/30000 - Kd*(T-Tref)/2000, clamped to 0..100
 *
 * integ sums the error once a step, within 0..3000000/Ki (0 when Ki is 0);
 * Tref is the temperature ZONECTL_TREF_STEPS steps back (the oldest held
 * until there are that many). It is stepped every ZONECTL_STEP_MS, as freedo
 * steps it: the step is part of the gain, since the integrator sums per step.
 * Worked in integers, exactly as freedo's float form rounds (half up, after
 * the clamp). A change of Ki needs a reset (the valve resets on any new
 * zone document). */
#define ZONECTL_STEP_MS    60000u
#define ZONECTL_TREF_STEPS 10

struct zonectl {
    int32_t integ_ki; /* Ki times the integrator, so its bound (Ki*3000000/Ki) is exact */
    int16_t hist[ZONECTL_TREF_STEPS + 1]; /* the temperatures of the last steps, oldest first */
    uint8_t n;
};

/* Back to the start: as the valve does when it reads its zone document. */
void zonectl_reset(struct zonectl *c);

/* One step: the demand in percent for setpoint and temperature (centi-
 * degrees C) under the gains as served (no zeroes for the defaults). */
uint8_t zonectl_step(struct zonectl *c, uint16_t kp, uint16_t ki, uint16_t kd, int16_t setpoint, int16_t temperature);

#endif
