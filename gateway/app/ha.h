#ifndef HA_H
#define HA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "tado.h"

/* MQTT topics and payloads for Home Assistant (docs/PLAN.md 3.7): retained
 * JSON state per device and per zone, and a discovery config per sensor.
 * M2 publishes sensors only; the zone's climate entity comes with its
 * setpoint command in M3.
 *
 * Writers return the length written (without the NUL), or 0 when it did not
 * fit cap. Temperatures go out in degrees C, two decimals, as reported. */

#define HA_STATUS_TOPIC "tado/gateway/status"
#define HA_LOG_TOPIC    "tado/gateway/log"
#define HA_PAIR_TOPIC   "tado/gateway/pair/set"
#define HA_ONLINE       "online"
#define HA_OFFLINE      "offline"
/* Home or away, for the whole home: retained state, and the command. */
#define HA_HOME_STATE_TOPIC "tado/home/state"
#define HA_HOME_SET_TOPIC   "tado/home/set"
#define HA_HOME             "home"
#define HA_AWAY             "away"

/* The longest discovery config (a room's climate, zone 255 and the longest
 * name) and state fit this; the MQTT side's buffer (2 KB) takes it with
 * its topic. */
#define HA_PAYLOAD_MAX 1792

enum ha_entity {
    HA_TEMPERATURE,
    HA_HUMIDITY,
    HA_BATTERY,
    HA_BATTERY_LEVEL, /* % (ha_battery_percent) */
    HA_BATTERY_LOW,   /* binary */
    HA_SIGNAL,
    HA_LAST_SEEN,
    HA_CHILD_LOCK, /* a valve's child lock: a switch */
    HA_STATUS,      /* its fault word, named: "ok", "notMounted", "lowVoltage", ... */
    HA_CALIBRATION, /* "idle", "started", "done", "failed (<why>)" */
    HA_PROBLEM,     /* a binary sensor: a fault or a device warning in the fault word */
    /* The boiler, as the wall thermostat reports it (hvac/..., c/<n>/act). */
    HA_BURNER,          /* binary: the flame is on */
    HA_HEATING,         /* binary: the circuit heats */
    HA_MODULATION,
    HA_FLOW,
    HA_RETURN,
    HA_OUTSIDE,
    HA_FLOW_SETPOINT,
    HA_DHW_TEMPERATURE,
    HA_DHW_SETPOINT,
    HA_FLAME_CURRENT,
    HA_BOILER_DEMAND,
    HA_FLOW_LIMIT,      /* the maximum flow the boiler took (046f): the flow limit applied */
    HA_BOILER_CODE,     /* "S.<nn>" (its status), "fault <n>" or "fault" */
    HA_BOILER_PROBLEM,  /* binary: the boiler reports a fault */
    HA_MODULE,          /* its boiler interface module id and family, "80 (ebus_a)" */
    HA_VALVE_0265,      /* a valve's motor counters, raw (TADO_VALVE_0265) */
    HA_VALVE_0294,
    HA_ZONE_TEMPERATURE,
    HA_ZONE_HUMIDITY,     /* its measuring device's */
    HA_ZONE_SETPOINT,
    HA_ZONE_DEMAND,
    HA_ZONE_NEXT_CHANGE,  /* in Auto: when the schedule next changes (timestamp) */
    HA_ZONE_NEXT_TARGET,  /* and to what: "17.0 °C" or "off" */
    HA_ZONE_WINDOW,       /* binary: the room holds off for an open window */
    HA_ZONE_WINDOW_RESET, /* a button: closes it (tado/zone/<n>/window/set "reset") */
    HA_ZONE_CLIMATE, /* the room's thermostat: set its setpoint from Home Assistant */
};
#define HA_DEVICE_LAST HA_VALVE_0294
#define HA_ZONE_FIRST HA_ZONE_TEMPERATURE
#define HA_ZONE_LAST  HA_ZONE_CLIMATE

/* What Home Assistant sends a room: tado/zone/<n>/setpoint/set (degrees C,
 * e.g. "21.5") and tado/zone/<n>/preset/set ("boost" or "none"). The
 * subscription for all, and what a topic is, with its zone. */
#define HA_ZONE_COMMANDS "tado/zone/+/+/set"
enum ha_zone_command {
    HA_ZONE_NO_COMMAND,
    HA_ZONE_SETPOINT_SET,
    HA_ZONE_MODE_SET,
    HA_ZONE_PRESET_SET,
    HA_ZONE_SCHEDULE_SET, /* tado/zone/<n>/schedule/set: the week in schedule.h's text form */
    HA_ZONE_WINDOW_SET,   /* tado/zone/<n>/window/set: "open", "closed" (a window sensor) or "reset" (a person) */
    HA_ZONE_SOURCE_SET,   /* tado/zone/<n>/source/set: the name of what sends its week (install_source_ok), or "none" */
    HA_ZONE_TEMPERATURE_SET, /* tado/zone/<n>/temperature/set: the room's temperature, degrees C, or "none" */
};
enum ha_zone_command ha_zone_command(const char *topic, unsigned *zone);
/* What Home Assistant sends a valve: tado/device/<serial>/lock/set, "ON" or
 * "OFF". The subscription, and the serial of a topic (false: not this one). */
#define HA_DEVICE_COMMANDS "tado/device/+/lock/set"
bool ha_lock_command(const char *topic, char *serial, size_t cap);
/* What tado's own app offers. */
#define HA_SETPOINT_MIN 500  /* centi-degrees C */
#define HA_SETPOINT_MAX 2500

static inline bool ha_setpoint_ok(int32_t centi) { return centi >= HA_SETPOINT_MIN && centi <= HA_SETPOINT_MAX; }

/* What the gateway knows of a device: every report merged, newest wins. */
/* What a device is, from its serial's two letters (freedo's naming): the one
 * place that reads them in the application. */
enum ha_kind { HA_KIND_UNKNOWN, HA_KIND_SENSOR, HA_KIND_VALVE, HA_KIND_THERMOSTAT };
enum ha_kind ha_kind_of(const char *serial);

/* A device's battery as freedo rates it (docs/API.md, low_battery_cell_mv):
 * its level is the highest reading of the last few hours (here of the
 * current and the previous HA_BATTERY_BUCKET_MS), since a cell sags while
 * the radio or motor runs; low below 1.10 V a cell, and no longer low above
 * 1.15 V a cell; 0 % at 1.10 V and 100 % at 1.50 V a cell, linear. */
#define HA_BATTERY_LOW_CELL_MV  1100u
#define HA_BATTERY_BACK_CELL_MV 1150u
#define HA_BATTERY_FULL_CELL_MV 1500u
#define HA_BATTERY_BUCKET_MS    (90u * 60000u)
struct ha_battery {
    bool known, low;
    uint16_t peak[2]; /* the highest reading of this bucket and of the one before */
    uint32_t bucket_ms;
};

/* Its cells, from its kind: a valve two (freedo), the wall thermostat three
 * (freedo), the sensor three (it reports 4 V and more: more than two
 * cells); 0 for a device of unknown kind, which then gets no level. */
unsigned ha_battery_cells(enum ha_kind kind);
void ha_battery_update(struct ha_battery *b, unsigned cells, uint16_t mv, uint32_t now_ms);
/* 0-100; 0 when its level is not known. */
unsigned ha_battery_percent(const struct ha_battery *b, unsigned cells);

struct ha_device {
    char serial[16];         /* from d/<serial>/...; "" until one came */
    struct tado_report r;
    bool has_rssi;
    int8_t rssi;
    uint32_t last_seen;      /* Unix seconds, 0 when the clock was not set */
    enum ha_kind kind;       /* from its serial; a valve has a child lock */
    bool locked;             /* its child lock, as the gateway keeps it */
    uint16_t module;         /* a wall thermostat's interface module id, held, served and kept; 0: none */
    bool module_missing;     /* none held for GATEWAY_MODULE_MISSING_MS: it drives no boiler */
    struct ha_battery battery;
    /* The thermostat's outside temperature (044f) is the boiler's own
     * sensor; with none fitted it reads 0 (on our Vaillant over eBUS), shown
     * unknown until it ever read another value since the gateway started: a
     * real sensor at exactly 0.00 C after a restart shows unknown until it
     * moves. */
    bool outside_seen;
};

/* A setpoint as Home Assistant and the page send it: degrees C ("21",
 * "21.5", "20.200000000000003"), spaces around allowed; centi-C, rounded, or
 * -1 for anything else. */
int32_t ha_parse_centi(const char *s, size_t len);

/* A temperature as a sensor publishes it: Zigbee2MQTT's JSON object with
 * "temperature" ({"battery":90,"temperature":21.73}), or a plain number.
 * Centi-C as ha_parse_centi, or -1 (none in it, or not a number >= 0). */
int32_t ha_sensor_centi(const char *s, size_t len);

/* The same, below zero too (an outdoor sensor): false for none. */
bool ha_sensor_signed_centi(const char *s, size_t len, int32_t *centi);

/* A serial as it may go into a topic: 4-15 letters and digits. */
bool ha_serial_ok(const char *serial, size_t len);

/* The fault word as freedo names it: "ok", the valve's state code when it
 * has one ("notMounted", "lowVoltage", ...), else the first flag
 * ("noNeighbour", "storeWrite", ...), else "unknown". */
const char *ha_fault_name(uint32_t word);
/* Whether the word holds a fault or a device warning: a state code, a store
 * or stack flag, or a bit freedo does not know. The radio link warnings
 * (noNeighbour, noConfigAnswer) are not problems, as freedo rates them. */
bool ha_fault_problem(uint32_t word);

/* Copies the fields present in from into into. */
void ha_merge(struct tado_report *into, const struct tado_report *from);

/* The entities that have a value (a room's climate entity always): bits of
 * 1ull << enum ha_entity. */
uint64_t ha_device_entities(const struct ha_device *d);
struct ha_target;
uint64_t ha_zone_entities(const struct tado_report *zone, const struct ha_target *target);

size_t ha_device_state_topic(char *out, size_t cap, const char *serial);
size_t ha_device_state(char *out, size_t cap, const struct ha_device *d);
size_t ha_zone_state_topic(char *out, size_t cap, unsigned zone);
/* What the gateway has a room heat to now (its setpoint, away temperature or
 * boost: its own word, which Home Assistant's climate entity shows), and
 * whether the device confirmed it: no write pending and its report says so.
 * Zeroed when there is none to show. */
struct ha_target {
    bool known;
    bool on;
    bool off;          /* the room is switched off (its mode, not only 61e0=0) */
    uint16_t setpoint; /* centi-degrees C, when on; when off, the one for on again */
    bool confirmed;
    bool stale; /* unconfirmed for longer than the gateway's stale time */
    bool boost; /* a boost the gateway started runs */
    bool auto_mode; /* the room follows its schedule (mode "auto") */
    bool served;    /* it has a device, so a window can hold it */
    bool window;    /* it holds off for an open window */
    bool has_next;  /* in Auto, when its schedule next changes */
    uint32_t next_unix;
    uint16_t next_setpoint; /* centi-degrees C, 0: off */
};

/* The setpoint the device reported it heats to (an overlay's, else its own);
 * false when it reported none. */
bool ha_reported_setpoint(const struct tado_report *zone, uint16_t *centi);

size_t ha_zone_state(char *out, size_t cap, const struct tado_report *zone, const struct ha_target *target);

/* The discovery topic and config of one entity of a device (by serial) or a
 * zone, which Home Assistant shows under the room's name (no quotes or
 * backslashes: install_name_ok); false when it does not fit or e belongs to
 * the other kind. */
bool ha_device_discovery(char *topic, size_t tcap, char *payload, size_t pcap, const char *serial,
                         enum ha_entity e);
bool ha_zone_discovery(char *topic, size_t tcap, char *payload, size_t pcap, unsigned zone, const char *name,
                       enum ha_entity e);

/* The Away switch of the whole home, on the gateway's own device. */
bool ha_away_discovery(char *topic, size_t tcap, char *payload, size_t pcap);

/* The gateway's own sensors, on HA_GATEWAY_STATE_TOPIC: the outdoor
 * temperature it reads (its sensor's topic) and the flow limit it serves
 * (the weather curve's, or the one set). */
#define HA_GATEWAY_STATE_TOPIC "tado/gateway/state"
enum ha_gateway_sensor { HA_GATEWAY_OUTDOOR, HA_GATEWAY_FLOW_LIMIT };
bool ha_gateway_sensor_discovery(char *topic, size_t tcap, char *payload, size_t pcap, enum ha_gateway_sensor which);
/* {"outdoor":<C or absent>,"flow_limit":<C, absent for none>} */
size_t ha_gateway_state(char *out, size_t cap, bool has_outdoor, int16_t outdoor_centi, uint8_t flow_limit_c);

#endif
