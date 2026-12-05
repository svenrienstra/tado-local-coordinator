#include "zonectl.h"

#include <string.h>

void zonectl_reset(struct zonectl *c)
{
    memset(c, 0, sizeof *c);
}

uint8_t zonectl_step(struct zonectl *c, uint16_t kp, uint16_t ki, uint16_t kd, int16_t setpoint, int16_t temperature)
{
    int32_t error = (int32_t)setpoint - temperature;
    if (ki) {
        int32_t integ_ki = c->integ_ki + (int32_t)ki * error; /* Ki*integ: its bound 3000000 exact for any Ki */
        c->integ_ki = integ_ki < 0 ? 0 : integ_ki > 3000000 ? 3000000 : integ_ki;
    } else {
        c->integ_ki = 0;
    }
    if (c->n == ZONECTL_TREF_STEPS + 1) {
        memmove(&c->hist[0], &c->hist[1], ZONECTL_TREF_STEPS * sizeof c->hist[0]);
        c->n--;
    }
    c->hist[c->n++] = temperature;
    int32_t rise = (int32_t)temperature - c->hist[0];
    /* Over 30000: Kp*e/2000 is Kp*e*15/30000, Kd*rise/2000 is Kd*rise*15/30000. */
    int64_t out = (int64_t)kp * error * 15 + c->integ_ki - (int64_t)kd * rise * 15;
    if (out < 0)
        out = 0;
    if (out > 100 * 30000)
        out = 100 * 30000;
    return (uint8_t)((out + 15000) / 30000);
}
