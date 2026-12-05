/* The zone controller against freedo's float form of the valve's
 * (tado/zone_pid.go, internal/daemon/zone_owner.go update()): the demands
 * below are that form, step by step, transliterated and run once. */

#include <string.h>

#include "harness.h"
#include "zonectl.h"

static void run(uint16_t kp, uint16_t ki, uint16_t kd, const int16_t *sp, const int16_t *t, const uint8_t *want, size_t n)
{
    struct zonectl c;
    zonectl_reset(&c);
    size_t same = 0;
    for (size_t i = 0; i < n; i++)
        same += zonectl_step(&c, kp, ki, kd, sp[i], t[i]) == want[i];
    CHECK(same == n);
}

/* tado's gains, a room warming 0.08 C a minute from 18 C to 21 C: the demand
 * holds 100 % while the error is large, then eases as the room rises (the
 * derivative over 10 minutes and the integrator at its bound). */
static void a_room_warming_up(void)
{
    enum { N = 45 };
    int16_t sp[N], t[N];
    for (size_t i = 0; i < N; i++)
        sp[i] = 2100, t[i] = (int16_t)(1800 + 8 * i);
    static const uint8_t want[N] = {100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 98, 97, 97, 96, 95,
                                    94,  93,  92,  90,  89,  87,  85,  83,  81,  79,  77, 74, 72, 69, 66,
                                    63,  60,  57,  53,  50,  46,  42,  38,  34,  30,  26, 21, 17, 12, 7};
    run(1000, 500, 1500, sp, t, want, N);
}

/* Ki 700: the integrator's bound, 3000000/700 = 4285.71, is not whole. After
 * 20 cold minutes it sits there; as the room passes the setpoint the demand
 * eases off it exactly as freedo's float does. */
static void the_integrator_bound_is_exact(void)
{
    enum { N = 45 };
    int16_t sp[N], t[N];
    for (size_t i = 0; i < N; i++)
        sp[i] = 2100, t[i] = (int16_t)(i < 20 ? 1700 : 2090 + (i - 20));
    static const uint8_t want[N] = {69,  79,  88,  97,  100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100,
                                    100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100,
                                    100, 100, 100, 99,  99,  99,  99,  98,  98,  98,  97,  97,  96,  96,  95};
    run(300, 700, 0, sp, t, want, N);
}

/* Strong's gains: above the setpoint the demand is 0 and the integrator
 * empties; cooling back, the derivative of the fall brings heat early. */
static void overshoot_and_back(void)
{
    enum { N = 30 };
    int16_t sp[N], t[N];
    for (size_t i = 0; i < N; i++)
        sp[i] = 2000, t[i] = (int16_t)(i < 15 ? 2000 + 5 * i : 2070 - 5 * (i - 15));
    static const uint8_t want[N] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                    0, 0, 0, 0, 0, 0, 0, 2, 17, 32, 41, 45, 49, 53, 56};
    run(1500, 750, 2250, sp, t, want, N);
}

/* Half a percent rounds up, as Go's math.Round does after the clamp. */
static void half_a_percent_rounds_up(void)
{
    static const int16_t sp[] = {2101, 2103}, t[] = {2100, 2100};
    static const uint8_t want[] = {1, 2}; /* 0.5 and 1.5 */
    run(1000, 0, 0, sp, t, want, 2);
}

/* A reset starts over: no integrator, and Tref the next temperature. */
static void a_reset_starts_over(void)
{
    struct zonectl c;
    zonectl_reset(&c);
    for (int i = 0; i < 30; i++)
        zonectl_step(&c, 1000, 500, 1500, 2100, 1900);
    CHECK(c.integ_ki == 3000000);
    zonectl_reset(&c);
    CHECK(zonectl_step(&c, 1000, 500, 1500, 2100, 2090) == 5 + 0 && c.n == 1); /* 1000*10/2000 + 500*10/30000 */
}

void run_zonectl_tests(void)
{
    a_room_warming_up();
    the_integrator_bound_is_exact();
    overshoot_and_back();
    half_a_percent_rounds_up();
    a_reset_starts_over();
}
