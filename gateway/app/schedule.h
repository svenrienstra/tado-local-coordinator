#ifndef SCHEDULE_H
#define SCHEDULE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A room's weekly program, which the gateway runs while the room is in Auto
 * (docs/PLAN.md 3.8): per day up to SCHEDULE_DAY_BLOCKS blocks, each from its
 * start to the next one's, the first from midnight, the last to midnight. A
 * block heats to its setpoint or is off. Times are the home's local time. */

#define SCHEDULE_DAYS       7 /* Monday first */
#define SCHEDULE_DAY_BLOCKS 12 /* a day program of 12 is about 130 of the devices' 255 bytes */
#define SCHEDULE_OFF        0 /* a block's setpoint: no heating */
#define SCHEDULE_TEXT_MAX   (SCHEDULE_DAYS * SCHEDULE_DAY_BLOCKS * 12 + 8)

struct schedule_block {
    uint16_t start;    /* minutes after midnight, 0-1439 */
    uint16_t setpoint; /* centi-degrees C (HA_SETPOINT_MIN to _MAX), or SCHEDULE_OFF */
};

struct schedule_day {
    uint8_t n;
    struct schedule_block b[SCHEDULE_DAY_BLOCKS];
};

struct schedule {
    struct schedule_day day[SCHEDULE_DAYS];
};

/* Each day has 1 to SCHEDULE_DAY_BLOCKS blocks, the first at 00:00, the
 * others later in the day, each later than the one before, each setpoint off
 * or in the setpoint range. */
bool schedule_valid(const struct schedule *s);

/* The same blocks every day (what is past each day's n does not count). */
bool schedule_equal(const struct schedule *a, const struct schedule *b);

/* The whole week at one setpoint. */
void schedule_all_day(struct schedule *s, uint16_t setpoint);

/* The text form, the same over HTTP and MQTT: the seven days Monday first,
 * separated by ';', each its blocks separated by ',', a block HH:MM=T with T
 * in degrees C ("21", "20.5") or "off":
 *   00:00=17,06:30=21,22:30=17;00:00=17,...
 * Spaces are not allowed. Parse is false for anything else or an invalid
 * schedule, and leaves out untouched then. Format returns the length, 0 when
 * it does not fit. */
bool schedule_parse(const char *text, size_t len, struct schedule *out);
size_t schedule_format(const struct schedule *s, char *out, size_t cap);

/* A setpoint as the text form writes it: "21", "20.5", "20.25" or "off". */
void schedule_degrees(char out[8], uint16_t setpoint);

/* The week as a device reads it for its own program (tado_week_document):
 * one program per set of days with the same blocks, an off block not on.
 * The length, 0 when it does not fit. */
#define SCHEDULE_DEVICE_MAX (SCHEDULE_DAYS * (4 + SCHEDULE_DAY_BLOCKS * 10))
size_t schedule_device_document(const struct schedule *s, uint8_t *out, size_t cap);

/* A point in the week: day 0 Monday, minute after midnight. */
struct schedule_point {
    uint8_t day;
    uint16_t minute;
};

/* The block in force at p: its setpoint, and where it started in *start. */
uint16_t schedule_at(const struct schedule *s, struct schedule_point p, struct schedule_point *start);

/* The next block after p whose setpoint differs from the one in force at p,
 * within the coming week: its start in *at, its setpoint returned through
 * *setpoint. False when the whole week has one setpoint. */
bool schedule_next(const struct schedule *s, struct schedule_point p, struct schedule_point *at, uint16_t *setpoint);

#endif
