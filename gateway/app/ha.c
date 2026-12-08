#include "ha.h"
#include "schedule.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "out.h"

/* A fixed-point value with `decimals` digits after the point: 1866, 2 -> 18.66. */
static void put_bool(struct out *o, const char *key, bool v)
{
    put(o, "%s\"%s\":%s", o->len > 1 ? "," : "", key, v ? "true" : "false");
}

static void put_fixed(struct out *o, const char *key, int32_t value, unsigned decimals)
{
    static const uint32_t scale[] = {1, 10, 100, 1000};
    uint32_t mag = value < 0 ? (uint32_t)(-(int64_t)value) : (uint32_t)value;
    if (decimals == 0)
        put(o, "%s\"%s\":%s%lu", o->len > 1 ? "," : "", key, value < 0 ? "-" : "", (unsigned long)mag);
    else
        put(o, "%s\"%s\":%s%lu.%0*lu", o->len > 1 ? "," : "", key, value < 0 ? "-" : "",
            (unsigned long)(mag / scale[decimals]), (int)decimals, (unsigned long)(mag % scale[decimals]));
}

/* --- state ------------------------------------------------------------------ */

bool ha_serial_ok(const char *serial, size_t len)
{
    if (len < 4 || len > 15)
        return false;
    for (size_t i = 0; i < len; i++) {
        char c = serial[i];
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')))
            return false;
    }
    return true;
}

void ha_merge(struct tado_report *into, const struct tado_report *from)
{
    uint32_t f = from->fields;
    if (f & TADO_TEMPERATURE)
        into->temperature = from->temperature;
    if (f & TADO_TEMPERATURE_RAW)
        into->temperature_raw = from->temperature_raw;
    if (f & TADO_ZONE_TEMPERATURE)
        into->zone_temperature = from->zone_temperature;
    if (f & TADO_HUMIDITY)
        into->humidity = from->humidity;
    if (f & TADO_BATTERY)
        into->battery_mv = from->battery_mv;
    if (f & TADO_LIGHT)
        into->light = from->light;
    if (f & TADO_DEMAND)
        into->demand = from->demand;
    if (f & TADO_SETPOINT)
        into->setpoint = from->setpoint;
    if (f & TADO_OVERLAY)
        into->overlay = from->overlay;
    if (f & TADO_OVERLAY_ON)
        into->overlay_on = from->overlay_on;
    if (f & TADO_OVERLAY_SETPOINT)
        into->overlay_setpoint = from->overlay_setpoint;
    if (f & TADO_ON)
        into->on = from->on;
    if (f & TADO_FAULT)
        into->fault = from->fault;
    if (f & TADO_CALIBRATION) {
        into->calibration = from->calibration;
        into->calibration_error = from->calibration_error;
    }
    if (f & TADO_MODULE)
        into->module = from->module;
    if (f & TADO_BOILER_CODE) {
        into->boiler_fault = from->boiler_fault;
        into->boiler_code = from->boiler_code;
    }
    if (f & TADO_VALVE_0265)
        into->valve_0265 = from->valve_0265;
    if (f & TADO_VALVE_0294)
        into->valve_0294 = from->valve_0294;
    if (f & TADO_FLAME)
        into->flame = from->flame;
    if (f & TADO_MODULATION)
        into->modulation = from->modulation;
    if (f & TADO_FLAME_CURRENT)
        into->flame_current = from->flame_current;
    if (f & TADO_FLOW)
        into->flow = from->flow;
    if (f & TADO_RETURN)
        into->return_water = from->return_water;
    if (f & TADO_OUTSIDE)
        into->outside = from->outside;
    if (f & TADO_CONTROL_SETPOINT)
        into->control_setpoint = from->control_setpoint;
    if (f & TADO_DHW_TEMPERATURE)
        into->dhw_temperature = from->dhw_temperature;
    if (f & TADO_DHW_SETPOINT)
        into->dhw_setpoint = from->dhw_setpoint;
    if (f & TADO_HEAT_ACTIVE)
        into->heat_active = from->heat_active;
    if (f & TADO_CIRCUIT_DEMAND)
        into->circuit_demand = from->circuit_demand;
    if (f & TADO_FLOW_LIMIT)
        into->flow_limit = from->flow_limit;
    into->fields |= f;
}

unsigned ha_battery_cells(enum ha_kind kind)
{
    return kind == HA_KIND_VALVE ? 2 : kind == HA_KIND_SENSOR || kind == HA_KIND_THERMOSTAT ? 3 : 0;
}

/* Its level: the highest reading of this bucket and the one before. */
static uint32_t battery_level(const struct ha_battery *b) { return b->peak[0] > b->peak[1] ? b->peak[0] : b->peak[1]; }

void ha_battery_update(struct ha_battery *b, unsigned cells, uint16_t mv, uint32_t now_ms)
{
    if (!b->known || now_ms - b->bucket_ms >= 2 * HA_BATTERY_BUCKET_MS) {
        *b = (struct ha_battery){.known = true, .low = b->known && b->low, .bucket_ms = now_ms};
    } else if (now_ms - b->bucket_ms >= HA_BATTERY_BUCKET_MS) {
        b->peak[1] = b->peak[0];
        b->peak[0] = 0;
        b->bucket_ms += HA_BATTERY_BUCKET_MS;
    }
    if (mv > b->peak[0])
        b->peak[0] = mv;
    uint32_t level = battery_level(b);
    if (level < HA_BATTERY_LOW_CELL_MV * cells)
        b->low = true;
    else if (level > HA_BATTERY_BACK_CELL_MV * cells)
        b->low = false;
}

unsigned ha_battery_percent(const struct ha_battery *b, unsigned cells)
{
    uint32_t level = battery_level(b);
    if (!b->known || !cells || level <= HA_BATTERY_LOW_CELL_MV * cells)
        return 0;
    uint32_t pct = (level - HA_BATTERY_LOW_CELL_MV * cells) * 100u /
                   ((HA_BATTERY_FULL_CELL_MV - HA_BATTERY_LOW_CELL_MV) * cells);
    return pct > 100 ? 100 : pct;
}

uint64_t ha_device_entities(const struct ha_device *d)
{
    uint64_t e = 0;
    if (d->r.fields & TADO_TEMPERATURE)
        e |= 1ull << HA_TEMPERATURE;
    if (d->r.fields & TADO_HUMIDITY)
        e |= 1ull << HA_HUMIDITY;
    if (d->r.fields & TADO_BATTERY)
        e |= 1ull << HA_BATTERY;
    if (d->battery.known && ha_battery_cells(d->kind))
        e |= 1ull << HA_BATTERY_LEVEL | 1ull << HA_BATTERY_LOW;
    if (d->has_rssi)
        e |= 1ull << HA_SIGNAL;
    if (d->last_seen)
        e |= 1ull << HA_LAST_SEEN;
    if (d->kind == HA_KIND_VALVE)
        e |= 1ull << HA_CHILD_LOCK;
    if (d->r.fields & TADO_FAULT)
        e |= 1ull << HA_STATUS | 1ull << HA_PROBLEM;
    if (d->r.fields & TADO_CALIBRATION)
        e |= 1ull << HA_CALIBRATION;
    static const struct { uint32_t field; enum ha_entity e; } BOILER[] = {
        {TADO_FLAME, HA_BURNER}, {TADO_HEAT_ACTIVE, HA_HEATING}, {TADO_MODULATION, HA_MODULATION},
        {TADO_FLOW, HA_FLOW}, {TADO_RETURN, HA_RETURN}, {TADO_OUTSIDE, HA_OUTSIDE},
        {TADO_CONTROL_SETPOINT, HA_FLOW_SETPOINT}, {TADO_DHW_TEMPERATURE, HA_DHW_TEMPERATURE},
        {TADO_DHW_SETPOINT, HA_DHW_SETPOINT}, {TADO_FLAME_CURRENT, HA_FLAME_CURRENT},
        {TADO_CIRCUIT_DEMAND, HA_BOILER_DEMAND}, {TADO_FLOW_LIMIT, HA_FLOW_LIMIT},
        {TADO_VALVE_0265, HA_VALVE_0265}, {TADO_VALVE_0294, HA_VALVE_0294},
    };
    for (size_t i = 0; i < sizeof BOILER / sizeof BOILER[0]; i++)
        if (d->r.fields & BOILER[i].field)
            e |= 1ull << BOILER[i].e;
    if (d->r.fields & TADO_BOILER_CODE)
        e |= 1ull << HA_BOILER_CODE | 1ull << HA_BOILER_PROBLEM;
    if (d->kind == HA_KIND_THERMOSTAT)
        e |= 1ull << HA_MODULE | 1ull << HA_BOILER_PROBLEM;
    return e;
}

/* The zone's measure: its own (4060) when the owner sends one, else the
 * owner's temperature. */
static bool zone_temperature(const struct tado_report *z, int16_t *t)
{
    if (z->fields & TADO_ZONE_TEMPERATURE)
        *t = z->zone_temperature;
    else if (z->fields & TADO_TEMPERATURE)
        *t = z->temperature;
    else
        return false;
    return true;
}

/* What the zone heats to: a running overlay's setpoint, else its own. */
bool ha_reported_setpoint(const struct tado_report *z, uint16_t *c)
{
    if ((z->fields & TADO_OVERLAY) && z->overlay != 0 && (z->fields & TADO_OVERLAY_SETPOINT))
        *c = z->overlay_setpoint;
    else if (z->fields & TADO_SETPOINT)
        *c = z->setpoint;
    else
        return false;
    return true;
}

uint64_t ha_zone_entities(const struct tado_report *z, const struct ha_target *target)
{
    int16_t t;
    uint16_t c;
    uint64_t e = 0;
    if (zone_temperature(z, &t))
        e |= 1ull << HA_ZONE_TEMPERATURE;
    if (z->fields & TADO_HUMIDITY)
        e |= 1ull << HA_ZONE_HUMIDITY;
    if (ha_reported_setpoint(z, &c))
        e |= 1ull << HA_ZONE_SETPOINT;
    if (z->fields & TADO_DEMAND)
        e |= 1ull << HA_ZONE_DEMAND;
    if (target->auto_mode)
        e |= 1ull << HA_ZONE_NEXT_CHANGE | 1ull << HA_ZONE_NEXT_TARGET;
    if (target->served)
        e |= 1ull << HA_ZONE_WINDOW | 1ull << HA_ZONE_WINDOW_RESET;
    return e | 1ull << HA_ZONE_CLIMATE;
}

enum ha_zone_command ha_zone_command(const char *topic, unsigned *zone)
{
    int end = 0;
    if (sscanf(topic, "tado/zone/%3u/%n", zone, &end) != 1 || end == 0 || *zone < 1 || *zone > 255)
        return HA_ZONE_NO_COMMAND;
    if (strcmp(topic + end, "setpoint/set") == 0)
        return HA_ZONE_SETPOINT_SET;
    if (strcmp(topic + end, "mode/set") == 0)
        return HA_ZONE_MODE_SET;
    if (strcmp(topic + end, "preset/set") == 0)
        return HA_ZONE_PRESET_SET;
    if (strcmp(topic + end, "schedule/set") == 0)
        return HA_ZONE_SCHEDULE_SET;
    if (strcmp(topic + end, "window/set") == 0)
        return HA_ZONE_WINDOW_SET;
    if (strcmp(topic + end, "source/set") == 0)
        return HA_ZONE_SOURCE_SET;
    if (strcmp(topic + end, "temperature/set") == 0)
        return HA_ZONE_TEMPERATURE_SET;
    return HA_ZONE_NO_COMMAND;
}

/* freedo's names of the valve's state codes (PROTOCOL.md, d/<serial>/err). */
static const char *const FAULT_CODES[32] = {
    [1] = "calibrationNoPinContact", [2] = "calibrationNoEndStop", [3] = "calibrationTravel",
    [4] = "shortTravel", [5] = "lowVoltage", [6] = "calibrationPower", [7] = "lowVoltage",
    [8] = "notMounted", [9] = "stall", [10] = "recalibrating", [11] = "unknownResult",
    [12] = "state12", [13] = "lowVoltage", [14] = "earlyStall", [15] = "state15",
};

#define FAULT_KNOWN (TADO_FAULT_NO_NEIGHBOUR | TADO_FAULT_STORE_WRITE | TADO_FAULT_CONFIG_WRITE | \
                     TADO_FAULT_NO_CONFIG | 0xf800u | TADO_FAULT_STACK_LOW | TADO_FAULT_IGNORED)

const char *ha_fault_name(uint32_t word)
{
    word &= ~TADO_FAULT_IGNORED;
    uint32_t code = TADO_FAULT_CODE(word);
    if (code)
        return FAULT_CODES[code] ? FAULT_CODES[code] : "unknown";
    if (word & TADO_FAULT_STORE_WRITE)
        return "storeWrite";
    if (word & TADO_FAULT_CONFIG_WRITE)
        return "configWrite";
    if (word & TADO_FAULT_STACK_LOW)
        return "stackLow";
    if (word & ~FAULT_KNOWN)
        return "unknown";
    if (word & TADO_FAULT_NO_NEIGHBOUR)
        return "noNeighbour";
    if (word & TADO_FAULT_NO_CONFIG)
        return "noConfigAnswer";
    return "ok";
}

bool ha_fault_problem(uint32_t word)
{
    return TADO_FAULT_CODE(word) != 0 ||
           (word & (TADO_FAULT_STORE_WRITE | TADO_FAULT_CONFIG_WRITE | TADO_FAULT_STACK_LOW)) ||
           (word & ~FAULT_KNOWN);
}

/* 01fa, with 01fb's reason when it failed (freedo PROTOCOL.md, d/<serial>/mnt). */
static void put_calibration(struct out *o, const struct tado_report *r)
{
    static const char *const STATES[] = {"idle", "started", "done", "failed"};
    static const char *const ERRORS[8] = {[1] = "noPinContact", [2] = "noEndStop", [3] = "shortTravel",
                                           [6] = "lowVoltage"};
    const char *sep = o->len > 1 ? "," : "";
    if (r->calibration != TADO_CALIB_FAILED || r->calibration_error == 0)
        put(o, "%s\"calibration\":\"%s\"", sep, r->calibration < 4 ? STATES[r->calibration] : "unknown");
    else if (r->calibration_error < 8 && ERRORS[r->calibration_error])
        put(o, "%s\"calibration\":\"failed (%s)\"", sep, ERRORS[r->calibration_error]);
    else
        put(o, "%s\"calibration\":\"failed (error %u)\"", sep, r->calibration_error);
}

/* The wall thermostat's boiler values (centi-C as degrees). */
static void put_boiler(struct out *o, const struct tado_report *r, bool outside_seen)
{
    uint32_t f = r->fields;
    if (f & TADO_FLAME)
        put_bool(o, "burner", r->flame);
    if (f & TADO_HEAT_ACTIVE)
        put_bool(o, "heating", r->heat_active);
    if (f & TADO_MODULATION)
        put_fixed(o, "modulation", r->modulation, 0);
    if (f & TADO_FLOW)
        put_fixed(o, "flow", r->flow, 2);
    if (f & TADO_RETURN)
        put_fixed(o, "return", r->return_water, 2);
    if ((f & TADO_OUTSIDE) && (r->outside != 0 || outside_seen)) /* 0: no sensor on the boiler */
        put_fixed(o, "outside", r->outside, 2);
    if (f & TADO_CONTROL_SETPOINT)
        put_fixed(o, "flow_setpoint", r->control_setpoint, 2);
    if (f & TADO_DHW_TEMPERATURE)
        put_fixed(o, "dhw_temperature", r->dhw_temperature, 2);
    if (f & TADO_DHW_SETPOINT)
        put_fixed(o, "dhw_setpoint", r->dhw_setpoint, 2);
    if (f & TADO_FLAME_CURRENT) /* raw: high with the burner off, low in a burn, on our Vaillant */
        put_fixed(o, "flame_current", r->flame_current, 0);
    if (f & TADO_CIRCUIT_DEMAND)
        put_fixed(o, "boiler_demand", r->circuit_demand, 0);
    if (f & TADO_FLOW_LIMIT)
        put_fixed(o, "flow_limit", r->flow_limit, 2);
    if (f & TADO_VALVE_0265)
        put_fixed(o, "valve_0265", r->valve_0265, 0);
    if (f & TADO_VALVE_0294)
        put_fixed(o, "valve_0294", r->valve_0294, 0);
    if (f & TADO_BOILER_CODE) {
        /* A diagnostic is the boiler's status (on our Vaillant its S.xx:
         * S.02 pump pre-run, S.04 burner on, S.07 pump overrun, S.08
         * anti-cycling, seen through a burn). */
        const char *sep = o->len > 1 ? "," : "";
        if (r->boiler_fault && r->boiler_code)
            put(o, "%s\"boiler_code\":\"fault %u\"", sep, r->boiler_code);
        else if (r->boiler_fault)
            put(o, "%s\"boiler_code\":\"fault\"", sep);
        else
            put(o, "%s\"boiler_code\":\"S.%02u\"", sep, r->boiler_code);
    }
}

bool ha_lock_command(const char *topic, char *serial, size_t cap)
{
    static const char prefix[] = "tado/device/", suffix[] = "/lock/set";
    size_t n = strlen(topic), p = sizeof prefix - 1, x = sizeof suffix - 1;
    if (n <= p + x || strncmp(topic, prefix, p) != 0 || strcmp(topic + n - x, suffix) != 0)
        return false;
    size_t len = n - p - x;
    if (len >= cap || !ha_serial_ok(topic + p, len))
        return false;
    memcpy(serial, topic + p, len);
    serial[len] = '\0';
    return true;
}

int32_t ha_parse_centi(const char *s, size_t len)
{
    while (len && (*s == ' ' || *s == '\n' || *s == '\r'))
        s++, len--;
    while (len && (s[len - 1] == ' ' || s[len - 1] == '\n' || s[len - 1] == '\r'))
        len--;
    int32_t whole = 0, frac = 0;
    size_t i = 0, digits = 0, decimals = 0;
    bool round_up = false;
    for (; i < len && s[i] >= '0' && s[i] <= '9' && digits < 3; i++, digits++)
        whole = whole * 10 + (s[i] - '0');
    if (i < len && s[i] == '.')
        for (i++; i < len && s[i] >= '0' && s[i] <= '9'; i++, decimals++) {
            if (decimals < 2)
                frac = frac * 10 + (s[i] - '0');
            else if (decimals == 2)
                round_up = s[i] >= '5'; /* a float as Home Assistant prints it: 20.200000000000003 */
        }
    if (digits == 0 || i != len)
        return -1;
    return whole * 100 + (decimals == 1 ? frac * 10 : frac) + round_up;
}

/* Where the value of "temperature" is in s (its sign included), or the
 * whole of s when it has no such key: a plain number. */
static void temperature_span(const char *s, size_t len, size_t *from, size_t *to)
{
    static const char key[] = "\"temperature\"";
    size_t k = sizeof key - 1;
    for (size_t i = 0; i + k <= len; i++) {
        if (memcmp(s + i, key, k) != 0)
            continue;
        size_t at = i + k;
        while (at < len && s[at] == ' ')
            at++;
        if (at >= len || s[at] != ':')
            continue; /* the word as a value ("mode":"temperature"): the key may come later */
        at++;
        while (at < len && s[at] == ' ')
            at++;
        size_t end = at < len && s[at] == '-' ? at + 1 : at;
        while (end < len && ((s[end] >= '0' && s[end] <= '9') || s[end] == '.'))
            end++;
        *from = at, *to = end;
        return;
    }
    *from = 0, *to = len;
}

int32_t ha_sensor_centi(const char *s, size_t len)
{
    size_t a, b;
    temperature_span(s, len, &a, &b);
    return ha_parse_centi(s + a, b - a);
}

bool ha_sensor_signed_centi(const char *s, size_t len, int32_t *centi)
{
    size_t a, b;
    temperature_span(s, len, &a, &b);
    while (a < b && (s[a] == ' ' || s[a] == '\n' || s[a] == '\r' || s[a] == '\t'))
        a++;
    bool minus = a < b && s[a] == '-';
    if (minus && (a + 1 >= b || s[a + 1] < '0' || s[a + 1] > '9'))
        return false; /* "- 5", "-": no number */
    int32_t v = ha_parse_centi(s + a + minus, b - a - minus);
    if (v < 0)
        return false;
    *centi = minus ? -v : v;
    return true;
}

size_t ha_device_state_topic(char *out, size_t cap, const char *serial)
{
    struct out o = {out, cap, 0, false};
    put(&o, "tado/device/%s/state", serial);
    return done(&o);
}

/* "key":"<ISO 8601 UTC>", as Home Assistant reads a timestamp. */
static void put_time(struct out *o, const char *key, uint32_t unix)
{
    time_t t = (time_t)unix;
    struct tm tm;
    char iso[24];
    gmtime_r(&t, &tm);
    strftime(iso, sizeof iso, "%Y-%m-%dT%H:%M:%SZ", &tm);
    put(o, "%s\"%s\":\"%s\"", o->len > 1 ? "," : "", key, iso);
}

size_t ha_device_state(char *out, size_t cap, const struct ha_device *d)
{
    struct out o = {out, cap, 0, false};
    put(&o, "{");
    if (d->r.fields & TADO_TEMPERATURE)
        put_fixed(&o, "temperature", d->r.temperature, 2);
    if (d->r.fields & TADO_HUMIDITY)
        put_fixed(&o, "humidity", d->r.humidity, 1);
    if (d->r.fields & TADO_BATTERY)
        put_fixed(&o, "battery", d->r.battery_mv, 3);
    unsigned cells = ha_battery_cells(d->kind);
    if (d->battery.known && cells) {
        put_fixed(&o, "battery_level", (int32_t)ha_battery_percent(&d->battery, cells), 0);
        put_bool(&o, "battery_low", d->battery.low);
    }
    if (d->has_rssi)
        put_fixed(&o, "rssi", d->rssi, 0);
    if (d->last_seen)
        put_time(&o, "last_seen", d->last_seen);
    if (d->kind == HA_KIND_VALVE)
        put_bool(&o, "child_lock", d->locked);
    if (d->r.fields & TADO_FAULT) {
        put(&o, "%s\"status\":\"%s\"", o.len > 1 ? "," : "", ha_fault_name(d->r.fault));
        put_bool(&o, "problem", ha_fault_problem(d->r.fault));
    }
    if (d->r.fields & TADO_CALIBRATION)
        put_calibration(&o, &d->r);
    put_boiler(&o, &d->r, d->outside_seen);
    bool thermostat = d->kind == HA_KIND_THERMOSTAT;
    if ((d->r.fields & TADO_BOILER_CODE) || thermostat)
        put_bool(&o, "boiler_problem", ((d->r.fields & TADO_BOILER_CODE) && d->r.boiler_fault) || d->module_missing);
    if (thermostat) {
        if (d->module)
            put(&o, ",\"module\":\"%u (%s)\"", d->module, tado_module_family(d->module));
        else
            put(&o, ",\"module\":\"not set: set it on the setup page\"");
    }
    put(&o, "}");
    return done(&o);
}

size_t ha_zone_state_topic(char *out, size_t cap, unsigned zone)
{
    struct out o = {out, cap, 0, false};
    put(&o, "tado/zone/%u/state", zone);
    return done(&o);
}

size_t ha_zone_state(char *out, size_t cap, const struct tado_report *z, const struct ha_target *target)
{
    struct out o = {out, cap, 0, false};
    int16_t t;
    uint16_t c;
    put(&o, "{");
    if (zone_temperature(z, &t))
        put_fixed(&o, "temperature", t, 2);
    if (z->fields & TADO_HUMIDITY)
        put_fixed(&o, "humidity", z->humidity, 1);
    if (ha_reported_setpoint(z, &c))
        put_fixed(&o, "setpoint", c, 2);
    if (z->fields & TADO_DEMAND)
        put_fixed(&o, "demand", z->demand, 0);
    if (target->boost)
        put_bool(&o, "boost", true);
    if (target->known) {
        put(&o, "%s\"mode\":\"%s\"", o.len > 1 ? "," : "",
            target->off ? "off" : target->auto_mode ? "auto" : "heat");
        if (target->on || target->off)
            put_fixed(&o, "target", target->setpoint, 2);
        put_bool(&o, "confirmed", target->confirmed);
        if (target->window)
            put_bool(&o, "window", true);
        if (target->stale)
            put_bool(&o, "stale", true);
        if (target->auto_mode && !target->off) {
            if (target->has_next) {
                put_time(&o, "next_change", target->next_unix);
                char t[8];
                schedule_degrees(t, target->next_setpoint);
                put(&o, ",\"next_target\":\"%s%s\"", t, target->next_setpoint ? " \xc2\xb0" "C" : "");
            } else {
                put(&o, ",\"next_change\":null,\"next_target\":\"none\"");
            }
        }
    }
    put(&o, "}");
    return done(&o);
}

/* --- discovery -------------------------------------------------------------- */

struct entity {
    const char *key;   /* object id and JSON key */
    const char *name;
    const char *device_class;
    const char *unit;
    bool measurement;
    bool diagnostic;
    const char *icon;
    bool binary;       /* a binary_sensor on a JSON bool */
};

#define DEGREES_C "\xc2\xb0" "C"

static const struct entity ENTITIES[] = {
    [HA_TEMPERATURE] = {"temperature", "Temperature", "temperature", DEGREES_C, true, false, NULL, false},
    [HA_HUMIDITY] = {"humidity", "Humidity", "humidity", "%", true, false, NULL, false},
    [HA_BATTERY] = {"battery", "Battery", "voltage", "V", true, true, NULL, false},
    [HA_BATTERY_LEVEL] = {"battery_level", "Battery level", "battery", "%", true, true, NULL, false},
    [HA_BATTERY_LOW] = {"battery_low", "Battery low", "battery", NULL, false, true, NULL, true},
    [HA_SIGNAL] = {"rssi", "Signal", "signal_strength", "dBm", true, true, NULL, false},
    [HA_LAST_SEEN] = {"last_seen", "Last seen", "timestamp", NULL, false, true, NULL, false},
    [HA_STATUS] = {"status", "Status", NULL, NULL, false, true, "mdi:alert-circle-outline", false},
    [HA_PROBLEM] = {"problem", "Problem", "problem", NULL, false, true, NULL, true},
    [HA_CALIBRATION] = {"calibration", "Calibration", NULL, NULL, false, true, "mdi:tune-vertical", false},
    [HA_BURNER] = {"burner", "Burner", "heat", NULL, false, false, "mdi:fire", true},
    [HA_HEATING] = {"heating", "Heating", "heat", NULL, false, false, "mdi:radiator", true},
    [HA_MODULATION] = {"modulation", "Modulation", NULL, "%", true, false, "mdi:fire", false},
    [HA_FLOW] = {"flow", "Flow temperature", "temperature", DEGREES_C, true, false, NULL, false},
    [HA_RETURN] = {"return", "Return temperature", "temperature", DEGREES_C, true, false, NULL, false},
    [HA_OUTSIDE] = {"outside", "Outside temperature", "temperature", DEGREES_C, true, false, NULL, false},
    [HA_FLOW_SETPOINT] = {"flow_setpoint", "Flow setpoint", "temperature", DEGREES_C, true, false, NULL, false},
    [HA_DHW_TEMPERATURE] = {"dhw_temperature", "Hot water temperature", "temperature", DEGREES_C, true, false, NULL, false},
    [HA_DHW_SETPOINT] = {"dhw_setpoint", "Hot water setpoint", "temperature", DEGREES_C, true, false, NULL, false},
    [HA_FLAME_CURRENT] = {"flame_current", "Flame signal (raw)", NULL, NULL, true, true, NULL, false},
    [HA_BOILER_DEMAND] = {"boiler_demand", "Boiler demand", NULL, "%", true, false, "mdi:water-boiler", false},
    [HA_FLOW_LIMIT] = {"flow_limit", "Flow limit", "temperature", DEGREES_C, true, true, NULL, false},
    [HA_BOILER_CODE] = {"boiler_code", "Boiler status", NULL, NULL, false, true, "mdi:alert-circle-outline", false},
    [HA_BOILER_PROBLEM] = {"boiler_problem", "Boiler problem", "problem", NULL, false, true, NULL, true},
    [HA_MODULE] = {"module", "Boiler interface", NULL, NULL, false, true, "mdi:chip", false},
    /* Diagnostic, but enabled: Home Assistant keeps no history of a disabled one. */
    [HA_VALVE_0265] = {"valve_0265", "Motor counter 0265 (raw)", NULL, NULL, true, true, "mdi:counter", false},
    [HA_VALVE_0294] = {"valve_0294", "Motor counter 0294 (raw)", NULL, NULL, true, true, "mdi:counter", false},
    [HA_ZONE_TEMPERATURE] = {"temperature", "Temperature", "temperature", DEGREES_C, true, false, NULL, false},
    [HA_ZONE_HUMIDITY] = {"humidity", "Humidity", "humidity", "%", true, false, NULL, false},
    [HA_ZONE_SETPOINT] = {"setpoint", "Setpoint", "temperature", DEGREES_C, true, false, NULL, false},
    [HA_ZONE_DEMAND] = {"demand", "Heating demand", NULL, "%", true, false, "mdi:radiator", false},
    [HA_ZONE_NEXT_CHANGE] = {"next_change", "Next schedule change", "timestamp", NULL, false, false, "mdi:calendar-clock", false},
    [HA_ZONE_NEXT_TARGET] = {"next_target", "Next schedule temperature", NULL, NULL, false, false, "mdi:calendar-arrow-right", false},
    [HA_ZONE_WINDOW] = {"window", "Window", "window", NULL, false, false, NULL, true},
};

/* A thermostat for the room. Target and current temperature and the action
 * come from the room's state, which holds what the device reported, so Home
 * Assistant shows the setpoint the device took, not the one asked for. A key
 * the device has not reported yet reads as None (unknown). */
static void put_climate(struct out *o, unsigned zone, const char *uid, const char *device)
{
    /* ~ is the zone's base topic in each of the topics below. */
    put(o, "{\"~\":\"tado/zone/%u\",\"name\":null,\"unique_id\":\"%s_climate\",\"modes\":[\"off\",\"heat\",\"auto\"],", zone, uid);
    put(o, "\"mode_command_topic\":\"~/mode/set\",\"mode_state_topic\":\"~/state\","
           "\"mode_state_template\":\"{{ value_json.mode | default('heat') }}\",");
    /* One decimal, not a float as Python prints it (20.200000000000003). */
    put(o, "\"temperature_command_topic\":\"~/setpoint/set\",\"temperature_command_template\":\"{{ '%%.1f' | format(value) }}\",");
    /* The target is the gateway's word; whether the device took it, and what it
     * reported, are attributes. */
    put(o, "\"temperature_state_topic\":\"~/state\",\"temperature_state_template\":\"{{ value_json.target | default('None') }}\",");
    put(o, "\"json_attributes_topic\":\"~/state\",\"json_attributes_template\":"
           "\"{{ {'confirmed': value_json.confirmed | default(false), "
           "'reported_setpoint': value_json.setpoint | default(none)} | tojson }}\",");
    put(o, "\"current_temperature_topic\":\"~/state\",\"current_temperature_template\":"
           "\"{{ value_json.temperature | default('None') }}\",");
    put(o, "\"current_humidity_topic\":\"~/state\",\"current_humidity_template\":"
           "\"{{ value_json.humidity | default('None') }}\",");
    put(o, "\"action_topic\":\"~/state\",\"action_template\":\"{{ 'off' if value_json.mode | default('heat') == 'off' "
           "else 'heating' if value_json.demand | default(0) > 0 else 'idle' }}\",");
    /* Boost: 25 C for 30 minutes, as the device reported it (6240=3). */
    put(o, "\"preset_modes\":[\"boost\"],\"preset_mode_command_topic\":\"~/preset/set\","
           "\"preset_mode_state_topic\":\"~/state\",\"preset_mode_value_template\":"
           "\"{{ 'boost' if value_json.boost | default(false) else 'none' }}\",");
    put(o, "\"min_temp\":%u,\"max_temp\":%u,\"temp_step\":0.1,\"precision\":0.1,\"temperature_unit\":\"C\",",
        HA_SETPOINT_MIN / 100, HA_SETPOINT_MAX / 100);
    /* Unavailable while the gateway is offline, or while the device has not
     * confirmed its target for longer than the stale time. */
    put(o, "\"availability\":[{\"topic\":\"" HA_STATUS_TOPIC "\"},{\"topic\":\"tado/zone/%u/state\","
           "\"value_template\":\"{{ 'offline' if value_json.stale | default(false) else 'online' }}\"}],"
           "\"availability_mode\":\"all\",\"device\":%s}",
        zone, device);
}

bool ha_away_discovery(char *topic, size_t tcap, char *payload, size_t pcap)
{
    struct out t = {topic, tcap, 0, false}, p = {payload, pcap, 0, false};
    put(&t, "homeassistant/switch/tado_gateway/away/config");
    put(&p, "{\"name\":\"Away\",\"unique_id\":\"tado_gateway_away\",\"icon\":\"mdi:home-export-outline\","
            "\"state_topic\":\"" HA_HOME_STATE_TOPIC "\",\"command_topic\":\"" HA_HOME_SET_TOPIC "\","
            "\"payload_on\":\"" HA_AWAY "\",\"payload_off\":\"" HA_HOME "\",\"state_on\":\"" HA_AWAY "\","
            "\"state_off\":\"" HA_HOME "\",\"availability_topic\":\"" HA_STATUS_TOPIC "\","
            "\"device\":{\"identifiers\":[\"tado_gateway\"],\"name\":\"Lokado\","
            "\"manufacturer\":\"Lokado\"}}");
    return done(&t) && done(&p);
}

bool ha_gateway_sensor_discovery(char *topic, size_t tcap, char *payload, size_t pcap, enum ha_gateway_sensor which)
{
    static const char *const KEY[] = {"outdoor", "flow_limit"}, *const NAME[] = {"Outdoor temperature", "Flow limit"};
    struct out t = {topic, tcap, 0, false}, p = {payload, pcap, 0, false};
    put(&t, "homeassistant/sensor/tado_gateway/%s/config", KEY[which]);
    put(&p, "{\"name\":\"%s\",\"unique_id\":\"tado_gateway_%s\",\"state_topic\":\"" HA_GATEWAY_STATE_TOPIC "\","
            "\"value_template\":\"{{ value_json.%s | default('None') }}\",\"device_class\":\"temperature\","
            "\"unit_of_measurement\":\"" DEGREES_C "\",\"state_class\":\"measurement\",%s"
            "\"availability_topic\":\"" HA_STATUS_TOPIC "\","
            "\"device\":{\"identifiers\":[\"tado_gateway\"],\"name\":\"Lokado\",\"manufacturer\":\"Lokado\"}}",
        NAME[which], KEY[which], KEY[which], which == HA_GATEWAY_FLOW_LIMIT ? "\"entity_category\":\"diagnostic\"," : "");
    return done(&t) && done(&p);
}

size_t ha_gateway_state(char *out, size_t cap, bool has_outdoor, int16_t outdoor_centi, uint8_t flow_limit_c)
{
    struct out o = {out, cap, 0, false};
    put(&o, "{");
    const char *sep = "";
    if (has_outdoor) {
        put(&o, "\"outdoor\":%s%d.%02d", outdoor_centi < 0 ? "-" : "", abs(outdoor_centi) / 100, abs(outdoor_centi) % 100);
        sep = ",";
    }
    if (flow_limit_c)
        put(&o, "%s\"flow_limit\":%u", sep, flow_limit_c);
    put(&o, "}");
    return done(&o);
}

/* The parts every sensor config shares; device is the "device" object. */
static void put_sensor(struct out *o, const struct entity *e, const char *uid, const char *state_topic,
                       const char *device)
{
    put(o, "{\"name\":\"%s\",\"unique_id\":\"%s_%s\",\"state_topic\":\"%s\",", e->name, uid, e->key, state_topic);
    /* A key not in the state (not known yet; no next change while a room
     * is off) is None, which Home Assistant shows as unknown: an empty
     * string is no timestamp or number, and it logs each one. */
    put(o, "\"value_template\":\"{{ value_json.%s | default('None') }}\"", e->key);
    if (e->device_class)
        put(o, ",\"device_class\":\"%s\"", e->device_class);
    if (e->unit)
        put(o, ",\"unit_of_measurement\":\"%s\"", e->unit);
    if (e->measurement)
        put(o, ",\"state_class\":\"measurement\"");
    if (e->diagnostic)
        put(o, ",\"entity_category\":\"diagnostic\"");
    if (e->icon)
        put(o, ",\"icon\":\"%s\"", e->icon);
    put(o, ",\"availability_topic\":\"" HA_STATUS_TOPIC "\",\"device\":%s}", device);
}

/* A binary_sensor on a JSON bool of the state topic. */
static void put_binary(struct out *t, struct out *p, const struct entity *b, const char *uid, const char *state,
                       const char *device)
{
    put(t, "homeassistant/binary_sensor/%s/%s/config", uid, b->key);
    put(p, "{\"name\":\"%s\",\"unique_id\":\"%s_%s\",\"device_class\":\"%s\",%s\"state_topic\":\"%s\","
           "\"value_template\":\"{{ 'ON' if value_json.%s | default(false) else 'OFF' }}\","
           "\"availability_topic\":\"" HA_STATUS_TOPIC "\",\"device\":%s}",
        b->name, uid, b->key, b->device_class, b->diagnostic ? "\"entity_category\":\"diagnostic\"," : "", state,
        b->key, device);
}

enum ha_kind ha_kind_of(const char *serial)
{
    if (strncmp(serial, "VA", 2) == 0)
        return HA_KIND_VALVE;
    if (strncmp(serial, "RU", 2) == 0)
        return HA_KIND_THERMOSTAT;
    if (strncmp(serial, "SU", 2) == 0)
        return HA_KIND_SENSOR;
    return HA_KIND_UNKNOWN;
}

static const char *model_of(const char *serial)
{
    static const char *const MODELS[] = {[HA_KIND_UNKNOWN] = "unknown",
                                         [HA_KIND_SENSOR] = "Wireless Temperature Sensor",
                                         [HA_KIND_VALVE] = "Smart Radiator Thermostat",
                                         [HA_KIND_THERMOSTAT] = "Smart Thermostat"};
    return MODELS[ha_kind_of(serial)];
}

bool ha_device_discovery(char *topic, size_t tcap, char *payload, size_t pcap, const char *serial,
                         enum ha_entity e)
{
    if (e > HA_DEVICE_LAST || !ha_serial_ok(serial, strlen(serial)))
        return false;
    char uid[32], state[48], device[256];
    snprintf(uid, sizeof uid, "tado_%s", serial);
    ha_device_state_topic(state, sizeof state, serial);
    int n = snprintf(device, sizeof device,
             "{\"identifiers\":[\"%s\"],\"name\":\"tado %s\",\"manufacturer\":\"tado\",\"model\":\"%s\","
             "\"serial_number\":\"%s\"}",
             uid, serial, model_of(serial), serial);
    if (n < 0 || (size_t)n >= sizeof device)
        return false;
    struct out t = {topic, tcap, 0, false}, p = {payload, pcap, 0, false};
    if (e == HA_CHILD_LOCK) {
        put(&t, "homeassistant/switch/%s/child_lock/config", uid);
        put(&p, "{\"name\":\"Child lock\",\"unique_id\":\"%s_child_lock\",\"icon\":\"mdi:lock\","
                "\"entity_category\":\"config\",\"state_topic\":\"%s\","
                "\"value_template\":\"{{ 'ON' if value_json.child_lock | default(false) else 'OFF' }}\","
                "\"command_topic\":\"tado/device/%s/lock/set\",\"availability_topic\":\"" HA_STATUS_TOPIC "\","
                "\"device\":%s}",
            uid, state, serial, device);
    } else if (ENTITIES[e].binary) {
        put_binary(&t, &p, &ENTITIES[e], uid, state, device);
    } else {
        put(&t, "homeassistant/sensor/%s/%s/config", uid, ENTITIES[e].key);
        put_sensor(&p, &ENTITIES[e], uid, state, device);
    }
    return done(&t) && done(&p);
}

bool ha_zone_discovery(char *topic, size_t tcap, char *payload, size_t pcap, unsigned zone, const char *name,
                       enum ha_entity e)
{
    if (e < HA_ZONE_FIRST || e > HA_ZONE_LAST)
        return false;
    char uid[24], state[32], device[160];
    snprintf(uid, sizeof uid, "tado_zone_%u", zone);
    ha_zone_state_topic(state, sizeof state, zone);
    int n = snprintf(device, sizeof device, "{\"identifiers\":[\"%s\"],\"name\":\"%s\",\"manufacturer\":\"Lokado\"}", /* a room: ours, not a tado product */
                     uid, name);
    if (n < 0 || (size_t)n >= sizeof device)
        return false;
    struct out t = {topic, tcap, 0, false}, p = {payload, pcap, 0, false};
    if (e == HA_ZONE_CLIMATE) {
        put(&t, "homeassistant/climate/%s/config", uid);
        put_climate(&p, zone, uid, device);
    } else if (e == HA_ZONE_WINDOW_RESET) {
        put(&t, "homeassistant/button/%s/window_reset/config", uid);
        put(&p, "{\"name\":\"Close window\",\"unique_id\":\"%s_window_reset\",\"icon\":\"mdi:window-closed-variant\","
                "\"command_topic\":\"tado/zone/%u/window/set\",\"payload_press\":\"reset\","
                "\"availability_topic\":\"" HA_STATUS_TOPIC "\",\"device\":%s}",
            uid, zone, device);
    } else if (ENTITIES[e].binary) {
        put_binary(&t, &p, &ENTITIES[e], uid, state, device);
    } else {
        put(&t, "homeassistant/sensor/%s/%s/config", uid, ENTITIES[e].key);
        put_sensor(&p, &ENTITIES[e], uid, state, device);
    }
    return done(&t) && done(&p);
}
