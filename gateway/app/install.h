#ifndef INSTALL_H
#define INSTALL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "schedule.h"
#include "session.h"

/* The installation as it is kept in flash: the rooms and the devices joined
 * to us, each in a room or in none (docs/PLAN.md 3.8, 3.9).
 *
 * Encoded as version 3: the version byte, then records of tag, length and
 * value (little-endian), ending with an empty end record:
 *   settings: flags (bit 0 away), next_zone, stale_minutes u16[, flow_limit_c[, tz_len, tz[, tz_name_len, tz_name]]]
 *   room:     zone, setpoint u16, away_setpoint u16, name_len, name[, flags]
 *   device:   eui[8], zone, serial_len, serial[, flags[, module u16]]
 * The rooms' schedules go in a blob of their own (install_encode_schedules),
 * written only when one changes, not with every setpoint: the same version
 * byte, a day record per room and day, the end record:
 *   day:      zone, day (0 Monday), n, n x (start minute u16, setpoint u16)
 * A later version may append fields to a record or add records: a decoder
 * skips what it does not know, so rooms and devices survive an update.
 * A room's zone is 1-255, a device's 0 when it is in no room. A room's flags
 * (bit 0: off) came after its name later; a room without them is on. So did a
 * device's (bit 0: child lock on), after its serial, and after them a wall
 * thermostat's interface module id (0: not known). The settings' flow limit
 * (circuit 1, whole degrees C, 0: none) came after stale_minutes later. A
 * room's flag bit 1 is Auto (it follows its schedule), bit 3 that the gateway
 * measures it (INSTALL_MEASURED_ZONE_MAX); a room without all
 * seven valid days of schedule gets one block all week at its setpoint.
 * After a room's flags came its controller and open-window options: kp, ki,
 * kd, window_s u16 (tado_zone_options; all 0: the defaults), with flag bit 2
 * for open-window detection off; a room without them, or with values out of
 * install_options_ok, gets the defaults. After them came the room's week
 * source: source_len, source (install_source_ok; empty: the week is edited
 * here). After it came the topic its temperature is read from: topic_len,
 * topic (install_topic_ok; empty: none). */

#define INSTALL_MAX_ROOMS   SESSION_MAX_ZONES
#define INSTALL_MAX_DEVICES 16
#define INSTALL_NAME_MAX    23 /* bytes of UTF-8 */
#define INSTALL_SERIAL_MAX  15
#define INSTALL_TIMEZONE_MAX 47
#define INSTALL_SOURCE_MAX  63 /* bytes of UTF-8 */
#define INSTALL_TOPIC_MAX   63 /* a room's temperature topic, without its "/availability" */
#define INSTALL_VERSION     3 /* 1 and 2 never ran on a gateway: nothing to read them from */
#define INSTALL_TAG_END      0
#define INSTALL_TAG_SETTINGS 1
#define INSTALL_TAG_ROOM     2
#define INSTALL_TAG_DEVICE   3
#define INSTALL_TAG_DAY      4
#define INSTALL_FLAG_AWAY    0x01
#define INSTALL_FLAG_FLOW_CURVE 0x01 /* in the settings' second flags byte */
#define INSTALL_ROOM_OFF     0x01
#define INSTALL_ROOM_AUTO    0x02
#define INSTALL_ROOM_NO_WINDOW 0x04
#define INSTALL_ROOM_GATEWAY_MEASURES 0x08
#define INSTALL_ROOM_GATEWAY_DRIVES   0x10 /* only with GATEWAY_MEASURES */
/* A room the gateway measures is served its measure on z<N>, which the wall
 * thermostat's path field holds with two digits at most (freedo
 * tado/zone_owner.go ownerZoneResource). */
#define INSTALL_MEASURED_ZONE_MAX 99
#define INSTALL_DEVICE_LOCKED 0x01
/* After how long unconfirmed a room shows as unavailable (gateway.h). */
#define INSTALL_STALE_MINUTES_DEFAULT 30
#define INSTALL_STALE_MINUTES_MAX     1440
#define INSTALL_MAX_BLOB \
    (1 + 11 + 2 * INSTALL_TIMEZONE_MAX + INSTALL_TOPIC_MAX + INSTALL_MAX_ROOMS * (19 + INSTALL_NAME_MAX + INSTALL_SOURCE_MAX + INSTALL_TOPIC_MAX) + INSTALL_MAX_DEVICES * (15 + INSTALL_SERIAL_MAX) + 2)
#define INSTALL_MAX_SCHEDULES_BLOB (1 + INSTALL_MAX_ROOMS * SCHEDULE_DAYS * (5 + 4 * SCHEDULE_DAY_BLOCKS) + 2)

struct install_room {
    uint8_t zone;
    uint16_t setpoint;      /* centi-degrees C, at home */
    uint16_t away_setpoint; /* in away; 0: off */
    char name[INSTALL_NAME_MAX + 1];
    bool off;               /* switched off: no heating, home or away */
    bool auto_mode;         /* follows its schedule */
    bool gateway_measures;  /* measured by the gateway (a temperature sent over MQTT): zones 1-99 */
    bool gateway_drives;    /* and the gateway owns it on air, its devices following (docs/PLAN.md phase B) */
    struct tado_zone_options options; /* zeroed: the defaults */
    char source[INSTALL_SOURCE_MAX + 1]; /* who edits its week: "" here, else what sends it over MQTT */
    char measure_topic[INSTALL_TOPIC_MAX + 1]; /* its temperature's topic (install_topic_ok), "" none */
    struct schedule schedule;
};

struct install_device {
    uint8_t eui[8];
    uint8_t zone;
    char serial[INSTALL_SERIAL_MAX + 1];
    bool locked;            /* a valve's child lock */
    uint16_t module;        /* a wall thermostat's interface module id (015d), as it reported it; 0: none */
};

struct install {
    bool away;          /* the whole home */
    uint8_t next_zone; /* where a new room's number is looked for (gateway.h) */
    uint16_t stale_minutes; /* 0: never */
    uint8_t flow_limit_c;   /* circuit 1's flow limit, TADO_FLOW_LIMIT_MIN_C to _MAX_C; 0: none */
    char timezone[INSTALL_TIMEZONE_MAX + 1]; /* POSIX TZ, "" for UTC */
    char timezone_name[INSTALL_TIMEZONE_MAX + 1]; /* the zone it was picked as ("Europe/Amsterdam"), "" for none */
    char outdoor_topic[INSTALL_TOPIC_MAX + 1]; /* the outdoor temperature's topic (install_topic_ok), "" none */
    bool flow_curve;    /* the flow limit follows the weather (gateway.h), below flow_limit_c */
    size_t n_rooms;
    struct install_room rooms[INSTALL_MAX_ROOMS];
    size_t n_devices;
    struct install_device devices[INSTALL_MAX_DEVICES];
};

/* A room name: 1-23 bytes of valid UTF-8, no control characters, quotes or
 * backslashes, so it goes into JSON and MQTT payloads as it is. */
bool install_name_ok(const char *name, size_t len);

/* A room's week source, the name of what sends its week over MQTT: as a room
 * name (install_name_ok), up to INSTALL_SOURCE_MAX bytes. */
bool install_source_ok(const char *source, size_t len);

/* A topic to read a room's temperature from, such as Zigbee2MQTT's
 * "zigbee2mqtt/Living room sensor": as a source, up to INSTALL_TOPIC_MAX
 * bytes, no MQTT wildcards ('+', '#'), and not under the gateway's own
 * "tado/". */
bool install_topic_ok(const char *topic, size_t len);

/* A time zone: up to INSTALL_TIMEZONE_MAX printable characters, none that
 * JSON or a form would need escaped (quotes, backslash, '&', '='). */
bool install_timezone_ok(const char *tz, size_t len);

/* A room's controller and open-window options as the gateway takes them:
 * all zero (the defaults), or Kp INSTALL_KP_MIN to _MAX, Ki 0 to
 * INSTALL_KI_MAX, Kd 0 to INSTALL_KD_MAX; and a window time of 0 (the
 * default) or INSTALL_WINDOW_S_MIN to _MAX in whole minutes. The valve takes
 * any gain unclamped: these bounds are ours, five times the defaults (four
 * for Ki), Kp at least a tenth of its default so the room still heats. */
#define INSTALL_KP_MIN 100
#define INSTALL_KP_MAX 5000
#define INSTALL_KI_MAX 2000
#define INSTALL_KD_MAX 7500
#define INSTALL_WINDOW_S_MIN 300
#define INSTALL_WINDOW_S_MAX 3600
bool install_options_ok(const struct tado_zone_options *o);
/* The same bounds on options as served (no zero standing for a default). */
bool install_served_options_ok(const struct tado_zone_options *served);

/* A flow limit: 0 (none) or whole degrees TADO_FLOW_LIMIT_MIN_C to _MAX_C. */
bool install_flow_limit_ok(uint8_t c);

/* Returns the length, 0 when it does not fit cap. */
size_t install_encode(const struct install *in, uint8_t *out, size_t cap);
size_t install_encode_schedules(const struct install *in, uint8_t *out, size_t cap);

/* The schedules' blob into the rooms install_decode read: true when it was
 * whole. A room it holds no valid week for keeps the all-week default. */
bool install_decode_schedules(const uint8_t *blob, size_t len, struct install *in);

/* No rooms and no devices, and the default settings: before the first save. */
void install_empty(struct install *in);

/* False, with *in emptied (install_empty), for anything but a whole blob of
 * this version. */
bool install_decode(const uint8_t *blob, size_t len, struct install *in);

#endif
