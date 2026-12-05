#ifndef WEB_H
#define WEB_H

#include <stdbool.h>
#include <stddef.h>

#include "gateway.h"
#include "schedule.h"

/* The setup page's JSON API (docs/PLAN.md 3.9), without the HTTP server: the
 * ESP32 build hands each request to web_handle on the gateway's task.
 *
 *   GET  /api/state                   pair window, rooms, devices
 *   GET  /api/sensors                 Zigbee2MQTT's temperature sensors as
 *                                     topics: {"topics":["zigbee2mqtt/..."]}
 *   POST /api/pair                    opens a pair window
 *   POST /api/pair/close
 *   POST /api/rooms                   name=<name>: a new room
 *   POST /api/home                    away=1|0: the whole home away or home
 *   POST /api/settings                stale_minutes=<n>: a room unconfirmed this
 *                                     long shows as unavailable (0: never);
 *                                     flow_limit=<C>|0; timezone=<POSIX TZ>
 *                                     [&timezone_name=<zone>, as picked]
 *   POST /api/rooms/<zone>/measure    by=gateway|device: who measures it;
 *                                     topic=<topic>: its temperature from
 *                                     there too ("" none)
 *   POST /api/rooms/<zone>            name=<name>: renames it;
 *                                     setpoint=<C>: sets its setpoint (in
 *                                     Auto: until the schedule's next change);
 *                                     away_setpoint=<C>|off: in away;
 *                                     off=1|0: switches it off or on;
 *                                     mode=auto|heat: its schedule or its own
 *                                     setpoint (and on), not with off, boost
 *                                     or setpoint;
 *                                     boost=1|0: starts or ends its boost
 *   GET  /api/rooms/<zone>/schedule   {"schedule": its week, schedule.h's form}
 *   POST /api/rooms/<zone>/schedule   schedule=<week>: a new one
 *   GET  /api/rooms/<zone>/options    its controller gains and open-window
 *                                     detection, as served, with the bounds
 *   POST /api/rooms/<zone>/options    kp=&ki=&kd= (all three), window=1|0,
 *                                     window_minutes=<n>; or defaults=1
 *   POST /api/rooms/<zone>/window     state=open|closed: a window sensor's
 *                                     word; state=reset: a person closed it
 *   POST /api/rooms/<zone>/delete     its devices go to no room
 *   POST /api/devices/<eui>           zone=<zone>: puts it in a room, 0: none;
 *                                     lock=1|0: a valve's child lock;
 *                                     module=<id>[&current=<id>]: a wall
 *                                     thermostat's boiler interface id;
 *                                     config=1: writes a valve its config;
 *                                     reboot=1: restarts the device
 *
 * Bodies are form-encoded (application/x-www-form-urlencoded); answers are
 * JSON, {"error": "..."} with a 4xx status when refused. */

/* A room's week is the longest body: form-encoded, its ":" "=" "," ";" may
 * come as %xx, up to half again as long, plus "schedule=". */
#define WEB_MAX_BODY (SCHEDULE_TEXT_MAX * 2)

/* Returns the HTTP status; the JSON answer is in out (NUL-terminated). */
int web_handle(struct gateway *g, const char *method, const char *path, const char *body, size_t body_len,
               char *out, size_t cap);

/* The value of key in a form-encoded body, decoded into out. */
enum web_field { WEB_FIELD_MISSING, WEB_FIELD_OK, WEB_FIELD_BAD /* malformed, or longer than cap */ };
enum web_field web_form(const char *body, size_t len, const char *key, char *out, size_t cap);

/* Whether an Authorization header is HTTP Basic for user and password. */
bool web_auth_ok(const char *header, const char *user, const char *password);

#endif
