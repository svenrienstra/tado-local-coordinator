#include "gateway.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "bytes.h"
#include "hexstr.h"
#include "out.h"

/* How long to wait before configuring a CC1312 again that did not take it. */
#define CONFIG_RETRY_MS 1000u

static const uint8_t EUI_SUFFIX[3] = {0xc5, 0x1b, 0x00};

static void run_schedules(struct gateway *g, bool force);
static void apply_timezone(const struct gateway *g);
static bool on_schedule(const struct gateway *g, const struct gateway_room *r);

/* --- small helpers ---------------------------------------------------------- */

static uint32_t now(struct gateway *g) { return g->link.ops.now_ms(g->link.ops.ctx); }
uint32_t gateway_now_ms(struct gateway *g) { return now(g); }

static void vsay(struct gateway *g, bool publish, const char *fmt, va_list ap)
{
    char line[192];
    vsnprintf(line, sizeof line, fmt, ap);
    g->ops.log(g->ops.ctx, line);
    if (publish)
        g->ops.publish(g->ops.ctx, HA_LOG_TOPIC, line, false);
}

/* A line for the console. */
static void say(struct gateway *g, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void say(struct gateway *g, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsay(g, false, fmt, ap);
    va_end(ap);
}

/* A line for the console and tado/gateway/log. */
static void notice(struct gateway *g, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void notice(struct gateway *g, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsay(g, true, fmt, ap);
    va_end(ap);
}

static uint32_t kept_channel(uint32_t khz)
{
    if (khz < GATEWAY_CHANNEL_KHZ - GATEWAY_TUNE_MAX_KHZ)
        return GATEWAY_CHANNEL_KHZ - GATEWAY_TUNE_MAX_KHZ;
    if (khz > GATEWAY_CHANNEL_KHZ + GATEWAY_TUNE_MAX_KHZ)
        return GATEWAY_CHANNEL_KHZ + GATEWAY_TUNE_MAX_KHZ;
    return khz;
}

/* --- frame counters --------------------------------------------------------- */

/* Reserves the next block: the floor in flash moves past it before any of it
 * is used. Returns its first counter, or 0 when none is left or the floor
 * could not be saved. */
static uint32_t reserve_counters(struct gateway *g)
{
    uint32_t start = g->id.counter_floor;
    if (start == 0) {
        notice(g, "no frame counter floor saved: not configuring the cc1312");
        return 0;
    }
    if (start > UINT32_MAX - GATEWAY_COUNTER_BLOCK) {
        notice(g, "frame counters used up (floor %lu): pair the devices to a new network key",
               (unsigned long)start);
        return 0;
    }
    if (!g->ops.save_counter_floor(g->ops.ctx, start + GATEWAY_COUNTER_BLOCK)) {
        notice(g, "could not save the frame counter floor");
        return 0;
    }
    g->id.counter_floor = start + GATEWAY_COUNTER_BLOCK;
    return start;
}

/* --- the CC1312 ------------------------------------------------------------- */

/* Another request the CC1312 did not answer: after GATEWAY_RADIO_SILENT_MS of
 * them, a pulse on its reset line, then waits that double. */
static void unanswered(struct gateway *g)
{
    if (!g->radio_reset_wait_ms) {
        g->radio_silent_since_ms = g->radio_reset_ms = now(g);
        g->radio_reset_wait_ms = GATEWAY_RADIO_SILENT_MS;
        return;
    }
    if (now(g) - g->radio_reset_ms < g->radio_reset_wait_ms || !g->ops.reset_radio)
        return;
    notice(g, "cc1312 has not answered for %lu s: resetting it",
           (unsigned long)((now(g) - g->radio_silent_since_ms) / 1000));
    g->ops.reset_radio(g->ops.ctx);
    g->config_floor = 0; /* whatever CONFIG it may have taken is gone */
    g->radio_reset_ms = now(g);
    g->radio_reset_wait_ms *= 2;
    if (g->radio_reset_wait_ms > GATEWAY_RADIO_RESET_MAX_MS)
        g->radio_reset_wait_ms = GATEWAY_RADIO_RESET_MAX_MS;
}

static void answered(struct gateway *g)
{
    if (g->radio_reset_wait_ms)
        notice(g, "cc1312 answers again after %lu s", (unsigned long)((now(g) - g->radio_silent_since_ms) / 1000));
    g->radio_reset_wait_ms = 0;
}

static void configure(struct gateway *g)
{
    uint16_t fw;
    int status = gwlink_ping(&g->link, &fw);
    if (status != HL_OK) {
        say(g, "cc1312 does not answer (status %d)", status);
        unanswered(g);
        g->next_config_ms = now(g) + CONFIG_RETRY_MS;
        return;
    }
    /* A block per CONFIG the CC1312 may have taken, not per attempt: a refused
     * one goes again from the same floor. */
    if (g->config_floor == 0)
        g->config_floor = reserve_counters(g);
    uint32_t floor = g->config_floor;
    if (floor == 0) {
        g->next_config_ms = now(g) + CONFIG_RETRY_MS;
        return;
    }
    status = gwlink_config(&g->link, g->id.coordinator, g->id.network_key, floor, g->id.channel_khz);
    if (status != HL_OK) {
        notice(g, "cc1312 refused CONFIG (status %d)", status);
        if (status < 0) {
            g->config_floor = 0; /* unanswered: it may run on that floor already */
            unanswered(g);       /* PINGs alone are not a working CC1312 */
        }
        g->next_config_ms = now(g) + CONFIG_RETRY_MS;
        return;
    }
    answered(g);
    g->configured = true;
    g->config_order = g->link.last_reply_order;
    g->config_floor = 0;
    g->counter_next = floor;
    notice(g, "cc1312 firmware v%u configured: carrier %lu kHz, counter floor %lu", fw,
           (unsigned long)g->id.channel_khz, (unsigned long)floor);
    /* After our own restart nothing says a device still has its room's state:
     * the reports we had are gone, so each room would read unconfirmed until
     * its device happens to report. Restate each room once, as at an away
     * switch: the device ACKs and echoes it, a real confirmation, and one that
     * stays silent goes stale as it should. An overlay set on the device ends
     * here, as it would at its next read of the state the gateway serves. */
    if (!g->restated) {
        g->restated = true;
        run_schedules(g, true); /* what is in force, when the clock is known */
        for (size_t i = 0; i < SESSION_MAX_ZONES; i++) {
            if (!g->session.zones[i].used)
                continue;
            /* A room in Auto waits for the clock: its schedule writes it then. */
            /* A room on its schedule: run_schedules wrote it, or the clock is
             * not known yet and its schedule writes it then. */
            const struct gateway_room *r = gateway_room(g, g->session.zones[i].zone);
            if (r && on_schedule(g, r))
                continue;
            session_restate_zone(&g->session, g->session.zones[i].zone, false, now(g));
        }
    }
    /* It rebooted with the window open: open it again for the time left. */
    uint32_t left = gateway_pair_left(g);
    if (left && gwlink_pair_window(&g->link, (uint16_t)left) != HL_OK)
        notice(g, "could not open the pair window again");
}

/* The CC1312's LOG lines: a boot after our CONFIG means it lost it; a retune
 * is kept for the next CONFIG (it stores nothing). */
static void on_cc1312_log(struct gateway *g, const struct gwlink_event *e)
{
    const char *text = e->ev.log.text; /* NUL-terminated by gwlink */
    g->ops.publish(g->ops.ctx, HA_LOG_TOPIC, text, false);
    if (strncmp(text, "boot ", 5) == 0 && e->order > g->config_order && g->configured) {
        g->configured = false;
        notice(g, "cc1312 rebooted (%s): configuring it again", text);
    }
    const char *r = strstr(text, "retuned to ");
    if (r) {
        unsigned long khz = strtoul(r + 11, NULL, 10);
        if (khz && kept_channel((uint32_t)khz) != g->id.channel_khz) {
            g->id.channel_khz = kept_channel((uint32_t)khz);
            g->ops.save_channel(g->ops.ctx, g->id.channel_khz);
        }
    }
}

/* --- devices and rooms ------------------------------------------------------ */

static int device_slot(struct gateway *g, const uint8_t eui[8], bool create)
{
    int free_slot = -1;
    for (int i = 0; i < INSTALL_MAX_DEVICES; i++) {
        if (g->devices[i].used && memcmp(g->devices[i].eui, eui, 8) == 0)
            return i;
        if (!g->devices[i].used && free_slot < 0)
            free_slot = i;
    }
    if (!create || free_slot < 0)
        return -1;
    memset(&g->devices[free_slot], 0, sizeof g->devices[free_slot]);
    g->devices[free_slot].used = true;
    memcpy(g->devices[free_slot].eui, eui, 8);
    return free_slot;
}

/* A device can join: a window opens only then, so a joiner is always kept. */
static bool free_device_slot(const struct gateway *g)
{
    for (size_t i = 0; i < INSTALL_MAX_DEVICES; i++)
        if (!g->devices[i].used)
            return true;
    return false;
}

struct gateway_device *gateway_device(struct gateway *g, const uint8_t eui[8])
{
    int i = device_slot(g, eui, false);
    return i < 0 ? NULL : &g->devices[i];
}

static struct gateway_device *device_by_serial(struct gateway *g, const char *serial)
{
    for (size_t i = 0; i < INSTALL_MAX_DEVICES; i++)
        if (g->devices[i].used && strcmp(g->devices[i].d.serial, serial) == 0)
            return &g->devices[i];
    return NULL;
}

/* Valves (VA...) have a child lock; the wall thermostat answers d/lock 4.04,
 * the sensor has none (freedo PROTOCOL.md). */
static void learn_kind(struct gateway_device *d, uint32_t now_ms)
{
    d->d.kind = ha_kind_of(d->d.serial);
    d->known_ms = now_ms;
}

static bool is_thermostat(const struct gateway_device *d) { return d->d.kind == HA_KIND_THERMOSTAT; }
static bool is_valve(const struct gateway_device *d) { return d->d.kind == HA_KIND_VALVE; }

static enum tado_doc_shape shape_of(const struct gateway_device *d)
{
    return is_valve(d) ? TADO_DOC_VALVE : is_thermostat(d) ? TADO_DOC_THERMOSTAT : TADO_DOC_SENSOR;
}

/* The heat source: the first wall thermostat in the device table, NULL for none. */
static struct gateway_device *heat_source(struct gateway *g)
{
    for (size_t i = 0; i < INSTALL_MAX_DEVICES; i++)
        if (g->devices[i].used && is_thermostat(&g->devices[i]))
            return &g->devices[i];
    return NULL;
}

struct gateway_room *gateway_room(struct gateway *g, uint8_t zone)
{
    for (size_t i = 0; i < INSTALL_MAX_ROOMS; i++)
        if (g->rooms[i].used && g->rooms[i].zone == zone && zone != 0)
            return &g->rooms[i];
    return NULL;
}

/* How well a device measures its room (PLAN.md 3.8): the wall thermostat,
 * then a wireless sensor, then a valve; lower is better. */
static int measure_rank(const struct gateway_device *d)
{
    static const int RANK[] = {[HA_KIND_THERMOSTAT] = 0, [HA_KIND_SENSOR] = 1, [HA_KIND_VALVE] = 2,
                               [HA_KIND_UNKNOWN] = 3};
    return RANK[d->d.kind];
}

/* The room's devices, its owner first (the one that measures it best, the
 * first of them in the device table on a tie), at most SESSION_MAX_MEMBERS. */
static size_t members_of(struct gateway *g, uint8_t zone, struct gateway_device **out)
{
    size_t n = 0;
    for (size_t i = 0; i < INSTALL_MAX_DEVICES && n < SESSION_MAX_MEMBERS; i++) {
        struct gateway_device *d = &g->devices[i];
        if (!d->used || d->zone != zone)
            continue;
        out[n] = d;
        if (n && measure_rank(d) < measure_rank(out[0])) {
            out[n] = out[0];
            out[0] = d;
        }
        n++;
    }
    return n;
}

/* The room's owner, or NULL when it has no device. */
static struct gateway_device *owner_of(struct gateway *g, uint8_t zone)
{
    struct gateway_device *m[SESSION_MAX_MEMBERS];
    return members_of(g, zone, m) ? m[0] : NULL;
}

struct gateway_device *gateway_owner(struct gateway *g, uint8_t zone) { return owner_of(g, zone); }

static void save_install(struct gateway *g)
{
    static struct install in; /* one task; both off the stack */
    static uint8_t blob[INSTALL_MAX_BLOB];
    memset(&in, 0, sizeof in);
    in.next_zone = g->next_zone;
    in.away = g->away;
    in.stale_minutes = g->stale_minutes;
    in.flow_limit_c = g->flow_limit_c;
    in.flow_curve = g->flow_curve;
    memcpy(in.outdoor_topic, g->outdoor_topic, sizeof in.outdoor_topic);
    memcpy(in.timezone, g->timezone, sizeof in.timezone);
    memcpy(in.timezone_name, g->timezone_name, sizeof in.timezone_name);
    for (size_t i = 0; i < INSTALL_MAX_ROOMS; i++) {
        const struct gateway_room *r = &g->rooms[i];
        if (!r->used)
            continue;
        struct install_room *o = &in.rooms[in.n_rooms++];
        o->zone = r->zone;
        o->setpoint = r->setpoint;
        o->away_setpoint = r->away_setpoint;
        o->off = r->off;
        o->auto_mode = r->auto_mode;
        o->gateway_measures = r->gateway_measures;
        o->gateway_drives = r->gateway_drives;
        memcpy(o->measure_topic, r->measure_topic, sizeof o->measure_topic);
        o->options = r->options;
        memcpy(o->name, r->name, sizeof o->name);
        memcpy(o->source, r->source, sizeof o->source);
    }
    for (size_t i = 0; i < INSTALL_MAX_DEVICES; i++) {
        const struct gateway_device *d = &g->devices[i];
        if (!d->used)
            continue;
        struct install_device *o = &in.devices[in.n_devices++];
        memcpy(o->eui, d->eui, 8);
        o->zone = d->zone;
        memcpy(o->serial, d->d.serial, sizeof o->serial);
        o->locked = d->d.locked;
        o->module = d->d.module;
    }
    g->save_pending = false;
    size_t n = install_encode(&in, blob, sizeof blob);
    if (n)
        g->ops.save_install(g->ops.ctx, blob, n);
}

/* The rooms' schedules, in a blob of their own: written only when one
 * changes (or a room comes or goes), not with every setpoint. */
static void save_schedules(struct gateway *g)
{
    static struct install in;
    static uint8_t blob[INSTALL_MAX_SCHEDULES_BLOB];
    memset(&in, 0, sizeof in);
    for (size_t i = 0; i < INSTALL_MAX_ROOMS; i++)
        if (g->rooms[i].used)
            in.rooms[in.n_rooms++] = (struct install_room){.zone = g->rooms[i].zone, .schedule = g->rooms[i].schedule};
    size_t n = install_encode_schedules(&in, blob, sizeof blob);
    if (n && g->ops.save_schedules)
        g->ops.save_schedules(g->ops.ctx, blob, n);
}

/* Serves each room that has a device as a zone with that device as owner, and
 * no other zone, with the heat source. A room whose device changed starts its
 * measure afresh. True when the heat source changed. */
static bool sync_session(struct gateway *g)
{
    struct gateway_device *source = heat_source(g);
    bool source_changed = source ? !g->session.has_heat_source || memcmp(g->session.heat_source, source->eui, 8) != 0
                                 : g->session.has_heat_source;
    if (source_changed)
        session_set_heat_source(&g->session, source ? source->eui : NULL);
    for (size_t i = 0; i < SESSION_MAX_ZONES; i++) {
        const struct session_zone *z = &g->session.zones[i];
        if (z->used && !gateway_room(g, z->zone))
            session_drop_zone(&g->session, z->zone);
    }
    for (size_t i = 0; i < INSTALL_MAX_ROOMS; i++) {
        struct gateway_room *r = &g->rooms[i];
        if (!r->used)
            continue;
        struct gateway_device *m[SESSION_MAX_MEMBERS];
        struct tado_zone_member members[SESSION_MAX_MEMBERS];
        size_t n = members_of(g, r->zone, m);
        for (size_t k = 0; k < n; k++) {
            memcpy(members[k].eui, m[k]->eui, 8);
            members[k].valve = is_valve(m[k]);
        }
        const struct session_zone *z = session_zone(&g->session, r->zone);
        bool same = z ? z->n_members == n && memcmp(z->members, members, n * sizeof *members) == 0 : n == 0;
        if (same) {
            if (z)
                session_set_zone_owned(&g->session, r->zone, r->gateway_drives);
            continue;
        }
        bool new_owner = !z || !n || memcmp(session_zone_owner(z), members[0].eui, 8) != 0;
        if (n) {
            session_set_zone_members(&g->session, r->zone, members, n);
            session_set_zone_owned(&g->session, r->zone, r->gateway_drives);
        } else {
            session_drop_zone(&g->session, r->zone);
        }
        /* Another device measures the room, or none: start its values afresh,
         * in Home Assistant too. */
        if (new_owner) {
            memset(&r->r, 0, sizeof r->r);
            r->dirty = true;
        }
    }
    return source_changed;
}

/* Writes each device whose config changed its config, as slots come free (the
 * session has SESSION_MAX_DEVICE_WRITES). A valve and a sensor get it written,
 * the thermostat is asked to read it; others have no write. */
static void pump_configs(struct gateway *g)
{
    if (g->configs_after_ms && (int32_t)(now(g) - g->configs_after_ms) < 0)
        return;
    g->configs_after_ms = 0;
    for (size_t i = 0; i < INSTALL_MAX_DEVICES; i++) {
        struct gateway_device *d = &g->devices[i];
        if (!d->used || !d->config_due)
            continue;
        bool thermostat = is_thermostat(d);
        if (d->d.kind == HA_KIND_UNKNOWN) {
            d->config_due = false; /* not known what it is: it reads its config when it asks */
            continue;
        }
        enum session_config_write w = session_write_config(&g->session, d->eui, shape_of(d), now(g));
        if (w == SESSION_CONFIG_BUSY) {
            g->configs_after_ms = now(g) + 1000; /* every slot busy: again in a second, not every run */
            return;
        }
        d->config_due = false;
        if (w == SESSION_CONFIG_NONE)
            continue; /* no document for it: it reads one when it has a role */
        notice(g, thermostat ? "%s: asked to read its config again" : "%s: its config written to it", d->d.serial);
    }
}

/* Every device whose document names a room's zone: all of them when the heat
 * source changed, else those of the rooms given, and the heat source. */
static void configs_due(struct gateway *g, bool all, uint8_t a, uint8_t b)
{
    for (size_t i = 0; i < INSTALL_MAX_DEVICES; i++) {
        struct gateway_device *d = &g->devices[i];
        if (d->used && d->zone && (all || d->zone == a || d->zone == b))
            d->config_due = true;
    }
    struct gateway_device *source = heat_source(g);
    if (source)
        source->config_due = true;
    pump_configs(g);
}

static void publish(struct gateway *g) { g->ops.publish(g->ops.ctx, g->topic, g->payload, true); }

/* Discovery for the entities that got a value since the last time, then the
 * retained state. Nothing before the device's serial is known. */
static void publish_device(struct gateway *g, struct gateway_device *dev)
{
    const struct ha_device *d = &dev->d;
    if (!d->serial[0])
        return;
    uint64_t fresh = ha_device_entities(d) & ~dev->discovered;
    for (int e = 0; e <= HA_DEVICE_LAST; e++)
        if ((fresh & 1ull << e) &&
            ha_device_discovery(g->topic, sizeof g->topic, g->payload, sizeof g->payload, d->serial, e))
            publish(g);
    dev->discovered |= fresh;
    if (ha_device_state_topic(g->topic, sizeof g->topic, d->serial) &&
        ha_device_state(g->payload, sizeof g->payload, d))
        publish(g);
}

/* What the room follows: the session serves and writes what this says. */
/* The room follows its schedule now: Auto, on, and the home not away. */
static bool on_schedule(const struct gateway *g, const struct gateway_room *r)
{
    return r->auto_mode && !r->off && !g->away;
}

static struct session_program program_of(const struct gateway_room *r, bool away)
{
    if (r->off)
        return (struct session_program){.away = away};
    if (!away && r->auto_mode && r->sched_known)
        return (struct session_program){.on = r->sched_setpoint != SCHEDULE_OFF, .setpoint = r->sched_setpoint};
    if (!away)
        return (struct session_program){.on = true, .setpoint = r->setpoint};
    return (struct session_program){.away = true, .on = r->away_setpoint != 0, .setpoint = r->away_setpoint};
}

/* Whether the room heats to something else under b than under a: its power
 * (61e0) or its temperature (6200), what 6440 marks (freedo PROTOCOL.md). */
static bool target_moved(struct session_program a, struct session_program b)
{
    return a.on != b.on || (a.on && a.setpoint != b.setpoint);
}

/* What Home Assistant shows of the room's schedule: Auto, and in it the next
 * change. */
static void schedule_target(const struct gateway_room *r, struct ha_target *t)
{
    t->auto_mode = r->auto_mode;
    t->has_next = r->auto_mode && r->sched_known && r->sched_has_next;
    if (t->has_next) {
        t->next_unix = r->sched_next_unix;
        t->next_setpoint = r->sched_next_setpoint;
    }
}

/* What the room heats to now, by the gateway's word, and whether its device
 * confirmed it: no write is waiting for its ACK and it reported that setpoint
 * (an overlay's, else its own). */
/* What a served zone heats to now: its overlay's, else its program's. */
static bool block_on(const struct tado_zone_block *b, uint16_t *setpoint)
{
    *setpoint = b->overlay ? b->overlay_setpoint : b->setpoint;
    return b->overlay ? b->overlay_on : b->on;
}

static struct ha_target target_of(struct gateway *g, struct gateway_room *r)
{
    struct tado_zone_block b;
    if (!session_zone_block(&g->session, r->zone, now(g), &b)) {
        struct session_program p = program_of(r, g->away); /* no device: nothing to confirm */
        r->unconfirmed = false;
        struct ha_target t = {.known = true, .on = p.on, .off = r->off,
                              .setpoint = r->off ? r->setpoint : p.setpoint};
        schedule_target(r, &t);
        return t;
    }
    struct ha_target t = {.known = true, .served = true};
    t.on = block_on(&b, &t.setpoint);
    uint16_t reported;
    const struct session_zone *z = session_zone(&g->session, r->zone);
    /* Off is confirmed by a report that says off: an overlay turned off on
     * the device (6260=0), or no overlay and the program off (61e0=0). */
    bool overlaid = (r->r.fields & TADO_OVERLAY) && r->r.overlay;
    bool reported_off = overlaid ? (r->r.fields & TADO_OVERLAY_ON) && !r->r.overlay_on
                                 : (r->r.fields & TADO_ON) && !r->r.on;
    t.confirmed = !z->write.writing && (t.on ? ha_reported_setpoint(&r->r, &reported) && reported == t.setpoint : reported_off);
    if (t.confirmed) {
        r->unconfirmed = false;
    } else if (!r->unconfirmed) {
        r->unconfirmed = true;
        r->unconfirmed_ms = now(g);
    }
    t.stale = r->unconfirmed && g->stale_minutes && now(g) - r->unconfirmed_ms >= g->stale_minutes * 60000u;
    t.boost = session_boost_left_ms(&g->session, r->zone, now(g)) > 0;
    t.window = b.window_open;
    /* Off, the target shown is the setpoint it heats to once on again. */
    t.off = r->off;
    if (r->off && !t.on)
        t.setpoint = r->setpoint;
    schedule_target(r, &t);
    return t;
}

/* The temperature the room's controller works on: the one sent for it while
 * fresh, in a room the gateway measures; else its device's, while it reports
 * (an hour at most: a valve reports about every 10 minutes). */
static enum gateway_measure room_measure(struct gateway *g, const struct gateway_room *r, int16_t *centi)
{
    if (r->gateway_measures && r->has_sent_temp) { /* forgotten once stale (step_controllers) */
        *centi = r->sent_temp;
        return GATEWAY_MEASURE_SENT;
    }
    /* The zone's (4060) first, as the room shows it, then its own; each by its own age.
     * Not the zone's in a room the gateway drives: that is the measure it
     * pushed itself, read back. */
    if (!r->gateway_drives && (r->r.fields & TADO_ZONE_TEMPERATURE) &&
        now(g) - r->zone_temp_ms <= GATEWAY_DEVICE_TEMP_MAX_MS) {
        *centi = r->r.zone_temperature;
        return GATEWAY_MEASURE_DEVICE;
    }
    if ((r->r.fields & TADO_TEMPERATURE) && now(g) - r->temp_ms <= GATEWAY_DEVICE_TEMP_MAX_MS) {
        *centi = r->r.temperature;
        return GATEWAY_MEASURE_DEVICE;
    }
    return GATEWAY_MEASURE_NONE;
}

/* A room the gateway owns on air: its measure to the session, which serves,
 * notifies and pushes it; its demand to Home Assistant. With no temperature
 * the measure goes on with the last one and no demand, so the thermostat
 * holds no stale demand (it keeps the last notified one). */
static void drive_room(struct gateway *g, struct gateway_room *r, enum gateway_measure source, int16_t temp)
{
    if (source != GATEWAY_MEASURE_NONE) {
        r->has_last_temp = true;
        r->last_temp = temp;
    }
    uint8_t demand = source != GATEWAY_MEASURE_NONE ? r->ctl_demand : 0;
    uint16_t humidity = (r->r.fields & TADO_HUMIDITY) ? r->r.humidity : 0;
    session_set_zone_measure(&g->session, r->zone, r->has_last_temp, r->last_temp, demand, humidity, now(g));
    if (!(r->r.fields & TADO_DEMAND) || r->r.demand != demand) {
        r->r.fields |= TADO_DEMAND;
        r->r.demand = demand;
        r->dirty = true;
    }
}

/* Steps every room's controller once a minute (zonectl.h) on what the zone
 * follows now: its overlay, else its program, nothing with an open window.
 * With no target or no temperature the demand is 0 and it starts over, as it
 * does when its gains or its temperature's source change. */
static void step_controllers(struct gateway *g)
{
    if ((int32_t)(now(g) - g->ctl_due_ms) < 0)
        return;
    g->ctl_due_ms = now(g) + ZONECTL_STEP_MS;
    for (size_t i = 0; i < INSTALL_MAX_ROOMS; i++) {
        struct gateway_room *r = &g->rooms[i];
        if (!r->used)
            continue;
        if (r->has_sent_temp && now(g) - r->sent_temp_ms > r->sent_max_ms)
            r->has_sent_temp = false; /* forgotten once stale: the clock wraps in 49 days */
        if ((r->r.fields & TADO_HUMIDITY) && now(g) - r->humidity_ms > GATEWAY_DEVICE_TEMP_MAX_MS) {
            r->r.fields &= ~(uint32_t)TADO_HUMIDITY; /* a silent device's last humidity is not the room's now */
            r->dirty = true;
        }
        struct tado_zone_block b;
        bool on;
        uint16_t setpoint;
        if (session_zone_block(&g->session, r->zone, now(g), &b)) {
            on = block_on(&b, &setpoint) && !b.window_open;
        } else {
            struct session_program p = program_of(r, g->away);
            on = p.on, setpoint = p.setpoint;
        }
        int16_t temp = 0;
        enum gateway_measure source = room_measure(g, r, &temp);
        struct tado_zone_options gains = tado_zone_options_served(&r->options);
        if (!on || source == GATEWAY_MEASURE_NONE || source != r->ctl_source)
            zonectl_reset(&r->ctl); /* new gains reset it where they are set */
        r->ctl_source = source;
        r->ctl_demand = on && source != GATEWAY_MEASURE_NONE
                            ? zonectl_step(&r->ctl, gains.kp, gains.ki, gains.kd, (int16_t)setpoint, temp)
                            : 0;
        if (r->gateway_drives)
            drive_room(g, r, source, temp);
    }
}

static void publish_room(struct gateway *g, struct gateway_room *room)
{
    uint64_t fresh = ha_zone_entities(&room->r, &room->target) & ~room->discovered;
    for (int e = HA_ZONE_FIRST; e <= HA_ZONE_LAST; e++)
        if ((fresh & 1ull << e) && ha_zone_discovery(g->topic, sizeof g->topic, g->payload, sizeof g->payload,
                                                   room->zone, room->name, e))
            publish(g);
    room->discovered |= fresh;
    if (ha_zone_state_topic(g->topic, sizeof g->topic, room->zone) &&
        ha_zone_state(g->payload, sizeof g->payload, &room->r, &room->target))
        publish(g);
}

/* Takes the room's entities and state out of Home Assistant: empty retained
 * messages, for every entity, as after a restart nothing says which went out. */
static void unpublish_room(struct gateway *g, struct gateway_room *room)
{
    for (int e = HA_ZONE_FIRST; e <= HA_ZONE_LAST; e++)
        if (ha_zone_discovery(g->topic, sizeof g->topic, g->payload, sizeof g->payload, room->zone, room->name, e)) {
            g->payload[0] = '\0';
            publish(g);
        }
    if (ha_zone_state_topic(g->topic, sizeof g->topic, room->zone)) {
        g->payload[0] = '\0';
        publish(g);
    }
    room->discovered = 0;
}

static void publish_dirty(struct gateway *g)
{
    for (size_t i = 0; i < INSTALL_MAX_DEVICES; i++)
        if (g->devices[i].used && g->devices[i].dirty) {
            g->devices[i].dirty = false;
            publish_device(g, &g->devices[i]);
        }
    for (size_t i = 0; i < INSTALL_MAX_ROOMS; i++) {
        struct gateway_room *r = &g->rooms[i];
        if (!r->used)
            continue;
        /* A new target, a write ACKed or a boost run out show here, not as a report. */
        struct ha_target t = target_of(g, r);
        if (r->dirty || memcmp(&t, &r->target, sizeof t) != 0) {
            r->dirty = false;
            r->target = t;
            publish_room(g, r);
        }
    }
}

static void seen(struct gateway *g, struct gateway_device *d)
{
    /* Called while the session handles g->ev, the frame that carried it. */
    d->d.has_rssi = true;
    d->d.rssi = g->ev.ev.rx.rssi;
    d->d.last_seen = g->ops.unix_time(g->ops.ctx);
}

/* Signal and time of a frame under our key, for the devices we know. */
static void on_rx(struct gateway *g, const struct link_event *ev)
{
    struct gateway_device *d = ev->rx.pairing_key ? NULL : gateway_device(g, ev->rx.src);
    if (d)
        seen(g, d);
}

/* d/<serial>/<leaf>: the serial; false for other paths. */
static bool serial_of(const char *path, char *out, size_t cap)
{
    if (!path || strncmp(path, "d/", 2) != 0)
        return false;
    const char *end = strchr(path + 2, '/');
    size_t n = end ? (size_t)(end - (path + 2)) : 0;
    if (n >= cap || !ha_serial_ok(path + 2, n))
        return false;
    memcpy(out, path + 2, n);
    out[n] = '\0';
    return true;
}

/* A device that talks to us under our key holds it: it is ours, whether it
 * joined in this run or before. Its serial comes from a d/<serial>/ path.
 * Saved once when either is new; NULL when the table is full. */
static struct gateway_device *known(struct gateway *g, const uint8_t eui[8], const char *path)
{
    int i = device_slot(g, eui, false);
    bool fresh = i < 0;
    if (fresh) {
        i = device_slot(g, eui, true);
        if (i < 0) {
            char e[17];
            if (memcmp(g->refused, eui, 8) != 0)
                notice(g, "device table full: %s not kept", eui_str(eui, e));
            memcpy(g->refused, eui, 8);
            return NULL;
        }
        seen(g, &g->devices[i]);
    }
    struct gateway_device *d = &g->devices[i];
    if (!d->d.serial[0] && serial_of(path, d->d.serial, sizeof d->d.serial)) {
        learn_kind(d, now(g));
        d->dirty = true;
        fresh = true;
        /* Its kind decides a room's owner and a valve's peers, and a wall
         * thermostat may be the heat source: sync, not from inside the
         * session's callback. */
        g->sync_due = true;
    }
    if (fresh)
        save_install(g);
    return d;
}

/* --- the session's callbacks ------------------------------------------------ */

static int session_tx(void *ctx, const struct link_tx *tx)
{
    struct gateway *g = ctx;
    if (!g->configured)
        return -1;
    /* Keep the floor in flash at least half a block ahead of the CC1312, and
     * send nothing that could pass it: after a restart those counters would
     * come again. */
    while (g->counter_next + GATEWAY_COUNTER_BLOCK / 2 >= g->id.counter_floor)
        if (reserve_counters(g) == 0)
            break;
    if (g->counter_next + GATEWAY_COUNTER_MARGIN >= g->id.counter_floor) {
        notice(g, "frame counter at the floor saved in flash: not sending");
        return -1;
    }
    uint32_t counter;
    int status;
    int handle = gwlink_tx(&g->link, tx, &counter, &status);
    if (handle < 0) {
        if (status == HL_NOT_CONFIGURED) {
            g->configured = false;
            notice(g, "cc1312 lost its CONFIG: configuring it again");
        }
        return -1;
    }
    g->counter_next = counter + 1;
    return handle;
}

static void session_log(void *ctx, const char *line)
{
    struct gateway *g = ctx;
    g->ops.log(g->ops.ctx, line);
}

static void session_rng(void *ctx, uint8_t *out, size_t n)
{
    struct gateway *g = ctx;
    g->ops.rng(g->ops.ctx, out, n);
}

static uint32_t session_unix(void *ctx)
{
    struct gateway *g = ctx;
    return g->ops.unix_time(g->ops.ctx);
}

/* --- the devices' own week ------------------------------------------------ */

/* The week a room's devices run on their own after 25 minutes without the
 * gateway: what the room does now, kept. In Auto its schedule, else all week
 * its setpoint, its away temperature while away, or off. */
static void device_week(const struct gateway *g, const struct gateway_room *r, struct schedule *w)
{
    if (!r->off && !g->away && r->auto_mode) {
        *w = r->schedule;
        return;
    }
    struct session_program p = program_of(r, g->away);
    schedule_all_day(w, p.on ? p.setpoint : SCHEDULE_OFF);
}

_Static_assert(SCHEDULE_DEVICE_MAX <= SESSION_MAX_DOCUMENT, "the largest week is served from the session's document");

static size_t session_schedule(void *ctx, uint8_t zone, uint8_t *out, size_t cap)
{
    struct gateway *g = ctx;
    const struct gateway_room *r = gateway_room(g, zone);
    if (!r)
        return 0;
    struct schedule w;
    device_week(g, r, &w);
    return schedule_device_document(&w, out, cap);
}

static void week_due(struct gateway *g, struct gateway_device *d)
{
    d->week_due = true;
    d->week_due_ms = now(g) + GATEWAY_WEEK_SETTLE_MS;
}

/* A room whose week moved has its devices read it again, once its changes
 * settle; a device the gateway has not asked since it started is asked once
 * after its first config read (it may have just turned the program on). */
static void watch_weeks(struct gateway *g)
{
    if (now(g) - g->weeks_checked_ms < GATEWAY_WEEK_CHECK_MS)
        return;
    g->weeks_checked_ms = now(g);
    for (size_t i = 0; i < INSTALL_MAX_ROOMS; i++) {
        struct gateway_room *r = &g->rooms[i];
        if (!r->used)
            continue;
        uint8_t doc[SCHEDULE_DEVICE_MAX], tag[TADO_ETAG_LEN];
        tado_etag(doc, session_schedule(g, r->zone, doc, sizeof doc), tag);
        bool moved = r->week_known && memcmp(tag, r->week_etag, sizeof tag) != 0;
        r->week_known = true;
        memcpy(r->week_etag, tag, sizeof tag);
        for (size_t k = 0; moved && k < INSTALL_MAX_DEVICES; k++)
            if (g->devices[k].used && g->devices[k].zone == r->zone)
                week_due(g, &g->devices[k]);
    }
    for (size_t i = 0; i < INSTALL_MAX_DEVICES; i++) {
        struct gateway_device *d = &g->devices[i];
        if (!d->used || !d->week_due || (int32_t)(now(g) - d->week_due_ms) < 0 || !d->zone)
            continue;
        if (!session_fetch_schedule(&g->session, d->eui, now(g)))
            return; /* every slot busy: at the next check */
        d->week_due = false;
    }
}

static void session_program(void *ctx, uint8_t zone, struct session_program *out)
{
    struct gateway *g = ctx;
    const struct gateway_room *r = gateway_room(g, zone);
    *out = r ? program_of(r, g->away) : (struct session_program){.on = true, .setpoint = SESSION_DEFAULT_SETPOINT};
}

static void session_zone_options(void *ctx, uint8_t zone, struct tado_zone_options *out)
{
    const struct gateway_room *r = gateway_room(ctx, zone);
    *out = r ? r->options : (struct tado_zone_options){0};
}

/* Learns the device's serial from its requests, and whether it waits for a
 * room: its config request goes unanswered until it has one. */
static void session_request(void *ctx, const uint8_t device[8], uint8_t code, const char *path, bool answered)
{
    struct gateway *g = ctx;
    struct gateway_device *d = known(g, device, path);
    if (!d)
        return;
    const char *leaf = strrchr(path, '/');
    if (code == COAP_GET && strncmp(path, "d/", 2) == 0 && leaf && strcmp(leaf, "/config") == 0) {
        if (!answered && !d->waiting)
            notice(g, "%s %s waits for a room: put it in one on the setup page", d->d.serial,
                   eui_str(device, (char[17]){0}));
        d->waiting = !answered;
        if (answered && d->zone && !d->week_asked) {
            d->week_asked = true;
            week_due(g, d);
        }
    } else if (code == COAP_GET && leaf && strcmp(leaf, "/sched") == 0 &&
               (!d->week_read_ms || now(g) - d->week_read_ms > 60000u)) { /* once per read, not per block */
        d->week_read_ms = now(g);
        notice(g, "%s reads its room's week, which it runs when the gateway is gone", d->d.serial);
    }
}

/* The interface module id a thermostat reports (hvac/codes) echoes its memory
 * and may be stale, so it is learned only while none is held (freedo
 * PROTOCOL.md "interface module"). One unlike the held id means it has not
 * read the held one yet, or another coordinator wrote it: it is asked to read
 * its config again, at most every GATEWAY_MODULE_REREAD_MS. */
static void heard_module(struct gateway *g, struct gateway_device *d, uint16_t module)
{
    char e[17];
    bool news = !d->module_reported || module != d->module_heard;
    d->module_reported = true;
    d->module_heard = module;
    if (d->d.module && module == d->d.module)
        return;
    const char *family = tado_module_family(module);
    if (!d->d.module && tado_thermostat_module_ok(module)) {
        notice(g, "%s %s: boiler interface module %u (%s), kept and served", d->d.serial, eui_str(d->eui, e), module,
               family);
        d->d.module = module;
        d->dirty = true;
        d->config_due = true; /* its document carries it now: read it again */
        save_install(g);
        return;
    }
    if (!d->d.module) {
        /* 0 (a factory reset), 200, 202, 112 or 7fff: it drives no boiler. */
        if (news)
            notice(g, "%s %s reports boiler interface module %u, which drives no boiler: set its id on the setup "
                      "page", d->d.serial, eui_str(d->eui, e), module);
        return;
    }
    if (news)
        notice(g, "%s %s reports boiler interface module %u (%s), not the %u held: kept %u, and it is asked to "
                  "read it again", d->d.serial, eui_str(d->eui, e), module, family ? family : "unknown", d->d.module,
               d->d.module);
    if (!d->module_reread || now(g) - d->module_reread_ms >= GATEWAY_MODULE_REREAD_MS) {
        d->module_reread = true;
        d->module_reread_ms = now(g);
        d->config_due = true;
    }
}

/* What Home Assistant shows of a wall thermostat's interface module id: the
 * one held, and a problem once it has gone GATEWAY_MODULE_MISSING_MS without
 * one (a factory reset, or no hvac/codes yet), since it then drives no boiler. */
static void watch_modules(struct gateway *g)
{
    for (size_t i = 0; i < INSTALL_MAX_DEVICES; i++) {
        struct gateway_device *d = &g->devices[i];
        if (!d->used || !is_thermostat(d))
            continue;
        bool missing = !d->d.module && now(g) - d->known_ms >= GATEWAY_MODULE_MISSING_MS;
        if (d->d.module_missing == missing)
            continue;
        if (missing && !d->d.module_missing)
            notice(g, "%s: no boiler interface module id after %u min, so it drives no boiler: set it on the setup "
                      "page", d->d.serial, GATEWAY_MODULE_MISSING_MS / 60000u);
        d->d.module_missing = missing;
        d->dirty = true;
    }
}

static void session_report(void *ctx, const uint8_t device[8], const char *path, const struct tado_report *r)
{
    struct gateway *g = ctx;
    struct gateway_device *d = known(g, device, path);
    if (!d)
        return;
    ha_merge(&d->d.r, r);
    if ((r->fields & TADO_OUTSIDE) && r->outside != 0)
        d->d.outside_seen = true;
    if (r->fields & TADO_BATTERY)
        ha_battery_update(&d->d.battery, ha_battery_cells(d->d.kind), r->battery_mv, now(g));
    d->dirty = true;
    if ((r->fields & TADO_MODULE) && is_thermostat(d))
        heard_module(g, d, r->module);
    /* The owner's reports are its room's: measure, demand, setpoint echo. A
     * member's are its own only. */
    struct gateway_room *room = gateway_room(g, d->zone);
    if (room && owner_of(g, d->zone) == d) {
        struct tado_report before = room->r, mine = *r;
        if (room->gateway_drives) /* its demand is the controller's here (step_controllers) */
            mine.fields &= ~(uint32_t)TADO_DEMAND;
        ha_merge(&room->r, &mine);
        room->dirty |= memcmp(&before, &room->r, sizeof before) != 0;
        if (r->fields & TADO_TEMPERATURE)
            room->temp_ms = now(g);
        if (r->fields & TADO_ZONE_TEMPERATURE)
            room->zone_temp_ms = now(g);
        if (r->fields & TADO_HUMIDITY)
            room->humidity_ms = now(g);
    }
}

static uint16_t session_module(void *ctx, const uint8_t device[8])
{
    const struct gateway_device *d = gateway_device(ctx, device);
    return d ? d->d.module : 0;
}

static bool session_locked(void *ctx, const uint8_t device[8])
{
    const struct gateway_device *d = gateway_device(ctx, device);
    return d && d->d.locked;
}

static void session_joined(void *ctx, const uint8_t device[8])
{
    struct gateway *g = ctx;
    char e[17];
    memcpy(g->pair_joined, device, 8);
    if (known(g, device, NULL))
        notice(g, "%s joined: put it in a room on the setup page", eui_str(device, e));
}

/* --- setup ------------------------------------------------------------------ */

void gateway_new_identity(struct gateway_identity *id, void (*rng)(void *ctx, uint8_t *out, size_t n), void *ctx)
{
    memset(id, 0, sizeof *id);
    rng(ctx, id->coordinator, 5);
    memcpy(&id->coordinator[5], EUI_SUFFIX, 3);
    rng(ctx, id->network_key, sizeof id->network_key);
    uint8_t b[4];
    rng(ctx, b, sizeof b);
    /* The home in every h/<home>/... path; never 0. As the Java host draws it. */
    id->home_id = 1 + get32(b) % (0x7fffffffu - 1);
    id->counter_floor = 1;
    id->channel_khz = GATEWAY_CHANNEL_KHZ;
}

static void session_observers_moved(void *ctx);

void gateway_init(struct gateway *g, const struct gateway_identity *id, const struct install *in,
                  const struct gateway_ops *ops, const struct gwlink_ops *link_ops)
{
    memset(g, 0, sizeof *g);
    g->ops = *ops;
    g->id = *id;
    g->id.channel_khz = kept_channel(id->channel_khz);
    uint8_t seq;
    ops->rng(ops->ctx, &seq, 1);
    gwlink_init(&g->link, link_ops, seq);
    struct session_ops s = {.ctx = g,
                            .tx = session_tx,
                            .log = session_log,
                            .rng = session_rng,
                            .unix_time = session_unix,
                            .program = session_program,
                            .on_report = session_report,
                            .on_request = session_request,
                            .on_joined = session_joined,
                            .observers_moved = session_observers_moved,
                            .locked = session_locked,
                            .schedule = session_schedule,
                            .module = session_module,
                            .zone_options = session_zone_options};
    session_init(&g->session, id->coordinator, id->network_key, &s, now(g));
    session_set_home(&g->session, id->home_id, SESSION_DEFAULT_OVERLAY_MS);
    for (size_t i = 0; i < in->n_rooms && i < INSTALL_MAX_ROOMS; i++) {
        struct gateway_room *r = &g->rooms[i];
        r->used = true;
        r->zone = in->rooms[i].zone;
        r->setpoint = in->rooms[i].setpoint;
        r->away_setpoint = in->rooms[i].away_setpoint;
        r->off = in->rooms[i].off;
        r->auto_mode = in->rooms[i].auto_mode;
        r->gateway_measures = in->rooms[i].gateway_measures;
        r->gateway_drives = in->rooms[i].gateway_measures && in->rooms[i].gateway_drives;
        memcpy(r->measure_topic, in->rooms[i].measure_topic, sizeof r->measure_topic);
        r->options = in->rooms[i].options;
        r->schedule = in->rooms[i].schedule;
        memcpy(r->name, in->rooms[i].name, sizeof r->name);
        memcpy(r->source, in->rooms[i].source, sizeof r->source);
    }
    for (size_t i = 0; i < in->n_devices && i < INSTALL_MAX_DEVICES; i++) {
        struct gateway_device *d = &g->devices[i];
        d->used = true;
        memcpy(d->eui, in->devices[i].eui, 8);
        d->zone = gateway_room(g, in->devices[i].zone) ? in->devices[i].zone : 0;
        memcpy(d->d.serial, in->devices[i].serial, sizeof d->d.serial);
        learn_kind(d, now(g));
        d->d.locked = is_valve(d) && in->devices[i].locked;
        d->d.module = is_thermostat(d) ? in->devices[i].module : 0;
    }
    g->next_zone = in->next_zone;
    g->away = in->away;
    g->stale_minutes = in->stale_minutes;
    g->flow_limit_c = in->flow_limit_c;
    g->served_flow_c = in->flow_limit_c;
    g->gateway_discovered = 0xff; /* what Home Assistant holds from before: not known */
    g->gateway_state_dirty = true;
    g->flow_curve = in->flow_curve;
    memcpy(g->outdoor_topic, in->outdoor_topic, sizeof g->outdoor_topic);
    session_set_flow_limit(&g->session, g->flow_limit_c);
    memcpy(g->timezone, in->timezone, sizeof g->timezone);
    memcpy(g->timezone_name, in->timezone_name, sizeof g->timezone_name);
    apply_timezone(g);
    sync_session(g);
}

/* --- rooms ------------------------------------------------------------------ */

uint8_t gateway_add_room(struct gateway *g, const char *name)
{
    if (!install_name_ok(name, strlen(name)))
        return 0;
    struct gateway_room *slot = NULL;
    for (size_t i = 0; i < INSTALL_MAX_ROOMS && !slot; i++)
        if (!g->rooms[i].used)
            slot = &g->rooms[i];
    if (!slot)
        return 0;
    /* A deleted room's device may still hold its zone until its next config
     * read, and Home Assistant its history: numbers go on, and come round
     * again only after 255. */
    unsigned zone = g->next_zone ? g->next_zone : 1;
    while (gateway_room(g, (uint8_t)zone))
        zone = zone % 255 + 1;
    g->next_zone = (uint8_t)(zone % 255 + 1);
    memset(slot, 0, sizeof *slot);
    slot->used = true;
    slot->zone = (uint8_t)zone;
    slot->setpoint = SESSION_DEFAULT_SETPOINT;
    schedule_all_day(&slot->schedule, SESSION_DEFAULT_SETPOINT);
    slot->dirty = true; /* its climate entity, for a setpoint before it has a device */
    strcpy(slot->name, name);
    save_install(g);
    save_schedules(g);
    notice(g, "room %s added as zone %u", name, zone);
    return (uint8_t)zone;
}

bool gateway_rename_room(struct gateway *g, uint8_t zone, const char *name)
{
    struct gateway_room *r = gateway_room(g, zone);
    if (!r || !install_name_ok(name, strlen(name)))
        return false;
    strcpy(r->name, name);
    r->discovered = 0; /* discovery again, under the new name */
    r->dirty = true;
    save_install(g);
    return true;
}

bool gateway_delete_room(struct gateway *g, uint8_t zone)
{
    struct gateway_room *r = gateway_room(g, zone);
    if (!r)
        return false;
    for (size_t i = 0; i < INSTALL_MAX_DEVICES; i++)
        if (g->devices[i].used && g->devices[i].zone == zone)
            g->devices[i].zone = 0;
    unpublish_room(g, r);
    notice(g, "room %s (zone %u) deleted", r->name, zone);
    if (r->measure_topic[0])
        g->measure_topics_gen++; /* its topic is not to be heard any more */
    r->used = false;
    configs_due(g, sync_session(g), 0, 0); /* the thermostat: a zone less */
    save_install(g);
    save_schedules(g);
    return true;
}

/* Saved once the changes stop: a slider or an automation sends many. */
static void save_soon(struct gateway *g)
{
    g->save_pending = true;
    g->save_due_ms = now(g) + GATEWAY_SAVE_DELAY_MS;
}

bool gateway_set_setpoint(struct gateway *g, uint8_t zone, uint16_t centi)
{
    struct gateway_room *r = gateway_room(g, zone);
    if (!r || !ha_setpoint_ok(centi))
        return false;
    const struct session_zone *z = session_zone(&g->session, zone);
    if (r->off) {
        /* Kept for when it is on: an off room has nothing to write. */
        if (r->setpoint != centi) {
            r->setpoint = centi;
            r->dirty = true;
            save_soon(g);
        }
        notice(g, "room %s: setpoint %u.%02u C, for when it is on again", r->name, centi / 100u, centi % 100u);
        return true;
    }
    if (on_schedule(g, r)) {
        /* In Auto a setpoint holds until the schedule's next change, as the
         * tado app's; the room's own (Heat) setpoint stays. */
        if (!z) {
            notice(g, "room %s is in Auto with no device: no setpoint to hold", r->name);
            return false;
        }
        session_hold(&g->session, zone, centi, now(g));
        notice(g, "room %s: %u.%02u C until the schedule's next change", r->name, centi / 100u, centi % 100u);
        return true;
    }
    if (g->away && z) {
        /* Away, the room follows its away temperature: a setpoint is held over
         * it until changed, as the tado app does; the home setpoint stays. */
        session_hold(&g->session, zone, centi, now(g));
        notice(g, "room %s: %u.%02u C until changed, while away", r->name, centi / 100u, centi % 100u);
        return true;
    }
    if (r->setpoint == centi && (!z || (!z->overlay && !z->write.writing)))
        return true; /* the device has it already: no wake-up for nothing */
    if (r->setpoint != centi) {
        r->setpoint = centi;
        save_soon(g);
    }
    /* Also when unchanged, to end an overlay set on the device. The device
     * confirms it: its next report echoes the zone state. */
    bool written = session_write_zone(&g->session, zone, now(g));
    notice(g, "room %s: setpoint %u.%02u C%s", r->name, centi / 100u, centi % 100u,
           written ? "" : " (no device yet: it gets it when it joins the room)");
    return true;
}

static void publish_home(struct gateway *g)
{
    g->ops.publish(g->ops.ctx, HA_HOME_STATE_TOPIC, g->away ? HA_AWAY : HA_HOME, true);
}

/* The program a room heats to changed from `before` (home and away, its away
 * temperature, a schedule block under a boost): its state goes to the device
 * with what overlays it kept, marked when the target moved. */
static void restate_room(struct gateway *g, const struct gateway_room *r, struct session_program before)
{
    session_restate_zone(&g->session, r->zone, target_moved(before, program_of(r, g->away)), now(g));
}

void gateway_set_away(struct gateway *g, bool away)
{
    if (g->away == away)
        return;
    g->away = away;
    save_soon(g);
    notice(g, "the home is %s", away ? "away" : "home");
    publish_home(g);
    /* Every room, as the bridge writes them all at the switch. */
    for (size_t i = 0; i < INSTALL_MAX_ROOMS; i++)
        if (g->rooms[i].used)
            restate_room(g, &g->rooms[i], program_of(&g->rooms[i], !away));
}

bool gateway_set_away_setpoint(struct gateway *g, uint8_t zone, uint16_t centi)
{
    struct gateway_room *r = gateway_room(g, zone);
    if (!r || (centi != 0 && !ha_setpoint_ok(centi)))
        return false;
    if (r->away_setpoint == centi)
        return true;
    struct session_program before = program_of(r, g->away);
    r->away_setpoint = centi;
    save_soon(g);
    if (target_moved(before, program_of(r, g->away)))
        restate_room(g, r, before);
    return true;
}

static bool payload_is(const char *payload, size_t len, const char *text)
{
    return len == strlen(text) && memcmp(payload, text, len) == 0;
}

/* "none" in any case, spaces around it dropped: the word that clears. */
static bool payload_is_none(const char *payload, size_t len)
{
    while (len && payload[0] == ' ')
        payload++, len--;
    while (len && payload[len - 1] == ' ')
        len--;
    return len == 4 && strncasecmp(payload, "none", 4) == 0;
}

static const char *const WINDOW_WORDS[] = {[SESSION_WINDOW_OPEN] = "open", [SESSION_WINDOW_CLOSED] = "closed",
                                            [SESSION_WINDOW_RESET] = "reset"};

bool gateway_window_word(const char *word, size_t len, enum session_window *w)
{
    for (size_t i = 0; i < sizeof WINDOW_WORDS / sizeof WINDOW_WORDS[0]; i++)
        if (payload_is(word, len, WINDOW_WORDS[i])) {
            *w = (enum session_window)i;
            return true;
        }
    return false;
}

bool gateway_window(struct gateway *g, uint8_t zone, enum session_window w)
{
    struct gateway_room *r = gateway_room(g, zone);
    if (!r || !session_window(&g->session, zone, w, now(g)))
        return false;
    notice(g, "room %s: window %s", r->name, WINDOW_WORDS[w]);
    return true;
}

bool gateway_set_room_options(struct gateway *g, uint8_t zone, const struct tado_zone_options *o)
{
    struct gateway_room *r = gateway_room(g, zone);
    if (!r || !install_options_ok(o))
        return false;
    if (tado_zone_options_same(&r->options, o))
        return true;
    r->options = *o;
    zonectl_reset(&r->ctl); /* as the valves do with the new zone document */
    save_soon(g);
    struct tado_zone_options t = tado_zone_options_served(o);
    notice(g, "room %s: controller %u/%u/%u, window detection %s for %u min; its valves take it within the hour",
           r->name, t.kp, t.ki, t.kd, t.window_off ? "off" : "on", t.window_s / 60u);
    return true;
}

bool gateway_set_room_source(struct gateway *g, uint8_t zone, const char *source, size_t len)
{
    struct gateway_room *r = gateway_room(g, zone);
    while (len && source[0] == ' ')
        source++, len--;
    while (len && source[len - 1] == ' ')
        len--;
    bool none = payload_is_none(source, len);
    if (!r || (!none && !install_source_ok(source, len)))
        return false;
    if (none)
        len = 0;
    if (strlen(r->source) == len && memcmp(r->source, source, len) == 0)
        return true;
    memcpy(r->source, source, len);
    r->source[len] = '\0';
    save_soon(g);
    if (len)
        notice(g, "room %s: its week comes from %s", r->name, r->source);
    else
        notice(g, "room %s: its week is edited here again", r->name);
    return true;
}

bool gateway_set_room_measured(struct gateway *g, uint8_t zone, bool by_gateway)
{
    struct gateway_room *r = gateway_room(g, zone);
    if (!r || (by_gateway && zone > INSTALL_MEASURED_ZONE_MAX))
        return false;
    if (r->gateway_measures == by_gateway)
        return true;
    r->gateway_measures = by_gateway;
    save_soon(g);
    notice(g, "room %s: measured by %s", r->name, by_gateway ? "the gateway, with the temperature sent for it" : "its device");
    if (!by_gateway)
        gateway_set_room_driven(g, zone, false);
    return true;
}

bool gateway_set_room_driven(struct gateway *g, uint8_t zone, bool driven)
{
    struct gateway_room *r = gateway_room(g, zone);
    if (!r || (driven && !r->gateway_measures))
        return false;
    if (r->gateway_drives == driven)
        return true;
    r->gateway_drives = driven;
    r->has_last_temp = false;
    session_set_zone_owned(&g->session, zone, driven);
    if (driven) {
        /* A measure before the thermostat reads its new config and registers:
         * a registration left unanswered may not come again. The controller
         * already ran on this room (it runs for every room). */
        int16_t temp = 0;
        drive_room(g, r, room_measure(g, r, &temp), temp);
    } else if (r->r.fields & TADO_DEMAND) {
        r->r.fields &= ~(uint32_t)TADO_DEMAND; /* the controller's: its device reports its own again */
        r->dirty = true;
    }
    /* The zone's document moved: its devices take it (written, the
     * thermostat asked to read its own, whose ETag moved with it). */
    configs_due(g, false, zone, zone);
    save_soon(g);
    notice(g, "room %s: %s", r->name,
           driven ? "the gateway owns it now; its devices follow its demand"
                  : "its device owns it again; the gateway no longer drives it");
    return true;
}

static void session_observers_moved(void *ctx)
{
    struct gateway *g = ctx;
    g->observers_due = true;
}

void gateway_restore_observers(struct gateway *g, const struct session_observer_saved *list, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (session_restore_observer(&g->session, &list[i]))
            notice(g, "zone %u: an observer of its measure, kept from before the restart", list[i].zone);
    g->observers_due = false;
}

bool gateway_room_temperature(struct gateway *g, uint8_t zone, const char *payload, size_t len)
{
    struct gateway_room *r = gateway_room(g, zone);
    if (!r)
        return false;
    if (payload_is_none(payload, len)) {
        r->has_sent_temp = false;
        return true;
    }
    int32_t centi = ha_parse_centi(payload, len);
    if (centi < 0 || centi > 5000)
        return false;
    r->has_sent_temp = true;
    r->sent_temp = (int16_t)centi;
    r->sent_temp_ms = now(g);
    r->sent_max_ms = GATEWAY_SENT_TEMP_MAX_MS;
    return true;
}

bool gateway_set_room_measure_topic(struct gateway *g, uint8_t zone, const char *topic)
{
    struct gateway_room *r = gateway_room(g, zone);
    size_t len = strlen(topic);
    if (!r || (len && !install_topic_ok(topic, len)))
        return false;
    if (strcmp(r->measure_topic, topic) == 0)
        return true;
    memcpy(r->measure_topic, topic, len + 1);
    r->has_sent_temp = false; /* the old topic's reading is not this one's */
    g->measure_topics_gen++;
    save_soon(g);
    if (len)
        notice(g, "room %s: its temperature from %s", r->name, topic);
    else
        notice(g, "room %s: no temperature topic", r->name);
    return true;
}

void gateway_set_sensors(struct gateway *g, const struct z2m_scan *s)
{
    _Static_assert(sizeof Z2M_BASE "/" - 1 + Z2M_NAME_MAX == INSTALL_TOPIC_MAX, "a sensor's name fills a room's topic");
    g->n_sensor_topics = 0;
    g->more_sensors = s->more;
    for (size_t i = 0; i < s->n_sensors; i++)
        snprintf(g->sensor_topics[g->n_sensor_topics++], sizeof g->sensor_topics[0], Z2M_BASE "/%s", s->sensors[i]);
}

/* A message on a room's temperature topic, or its Zigbee2MQTT availability:
 * true when it was one. A retained reading is left out, its age unknown; a
 * retained "offline" is still true. */
static bool measure_message(struct gateway *g, const char *topic, const char *payload, size_t len, bool retained)
{
    static const char avail[] = "/availability";
    size_t tl = strlen(topic), al = sizeof avail - 1;
    bool availability = tl > al && strcmp(topic + tl - al, avail) == 0;
    bool any = false;
    size_t ol = strlen(g->outdoor_topic);
    if (ol && (availability ? tl - al == ol && memcmp(topic, g->outdoor_topic, ol) == 0
                            : strcmp(topic, g->outdoor_topic) == 0)) {
        any = true;
        int32_t centi;
        bool offline = false;
        for (size_t k = 0; availability && k + 7 <= len; k++)
            offline |= memcmp(payload + k, "offline", 7) == 0;
        if (offline && g->has_outdoor) {
            g->has_outdoor = false;
            g->gateway_state_dirty = true;
        } else if (!availability && !retained && ha_sensor_signed_centi(payload, len, &centi) && centi >= -5000 &&
                   centi <= 6000) {
            bool first = !g->has_outdoor;
            g->gateway_state_dirty |= first || g->outdoor != centi;
            g->has_outdoor = true;
            g->outdoor = (int16_t)centi;
            g->outdoor_ms = now(g);
            if (first)
                g->flow_due_ms = now(g); /* the curve at the next run, not a minute on */
        }
    }
    for (size_t i = 0; i < INSTALL_MAX_ROOMS; i++) {
        struct gateway_room *r = &g->rooms[i];
        if (!r->used || !r->measure_topic[0])
            continue;
        size_t rl = strlen(r->measure_topic);
        if (availability ? tl - al != rl || memcmp(topic, r->measure_topic, rl) != 0 : strcmp(topic, r->measure_topic) != 0)
            continue;
        any = true;
        if (availability) {
            /* "offline", or {"state":"offline"} as Zigbee2MQTT sends it */
            for (size_t k = 0; k + 7 <= len; k++)
                if (memcmp(payload + k, "offline", 7) == 0 && r->sent_max_ms == GATEWAY_TOPIC_TEMP_MAX_MS)
                    r->has_sent_temp = false; /* the topic's reading, not one sent to temperature/set */
            continue;
        }
        int32_t centi = ha_sensor_centi(payload, len);
        if (retained || centi < 0 || centi > 5000)
            continue;
        r->has_sent_temp = true;
        r->sent_temp = (int16_t)centi;
        r->sent_temp_ms = now(g);
        r->sent_max_ms = GATEWAY_TOPIC_TEMP_MAX_MS;
    }
    return any;
}

bool gateway_set_off(struct gateway *g, uint8_t zone, bool off)
{
    struct gateway_room *r = gateway_room(g, zone);
    if (!r)
        return false;
    if (r->off == off)
        return true;
    r->off = off;
    r->dirty = true;
    save_soon(g);
    /* Its own state, which also ends an overlay (a boost); the device's next
     * report confirms it. */
    bool written = session_write_zone(&g->session, zone, now(g));
    notice(g, "room %s: %s%s", r->name, off ? "off" : "on",
           written ? "" : " (no device yet: it gets it when it joins the room)");
    return true;
}

/* --- schedules -------------------------------------------------------------- */

static void apply_timezone(const struct gateway *g)
{
    setenv("TZ", g->timezone[0] ? g->timezone : "UTC0", 1);
    tzset();
}

/* The Unix time of the next start of block `at`, from local time `tm` at
 * point `p`: within the coming week, by the calendar, so a summer-time
 * change in between counts. */
static uint32_t unix_of(const struct tm *tm, struct schedule_point p, struct schedule_point at)
{
    int days = (at.day + SCHEDULE_DAYS - p.day) % SCHEDULE_DAYS;
    if (days == 0 && at.minute <= p.minute)
        days = SCHEDULE_DAYS;
    struct tm t = *tm;
    t.tm_mday += days;
    t.tm_hour = at.minute / 60;
    t.tm_min = at.minute % 60;
    t.tm_sec = 0;
    t.tm_isdst = -1;
    time_t u = mktime(&t);
    return u < 0 ? 0 : (uint32_t)u;
}

/* A room in Auto whose block changed: the new block's temperature. A change
 * made in Auto (on the device or from Home Assistant) ends at the next block
 * of another temperature, as tado's "until the next change" and as Home
 * Assistant's next change shows; a boost runs on. Away and Off rooms only
 * note it. */
static void block_changed(struct gateway *g, struct gateway_room *r, bool first, uint16_t before)
{
    if (!on_schedule(g, r))
        return;
    char t[8];
    schedule_degrees(t, r->sched_setpoint);
    bool boost = session_boost_left_ms(&g->session, r->zone, now(g)) > 0;
    if (first || boost) {
        /* The first block with the clock known, or a boost on: keep what
         * overlays the room, write the block under it. */
        session_restate_zone(&g->session, r->zone, true, now(g));
        notice(g, "room %s: schedule, %s%s%s", r->name, t, r->sched_setpoint ? " C" : "", boost ? " under the boost" : "");
        return;
    }
    if (before == r->sched_setpoint)
        return; /* the same temperature: no change, a hold runs on to the next one */
    session_write_zone(&g->session, r->zone, now(g));
    notice(g, "room %s: schedule, %s%s", r->name, t, r->sched_setpoint ? " C" : "");
}

/* The home's offset from UTC, served to the devices for their own week (they
 * hold no DST rules): set when the clock is known, again at each DST change.
 * The thermostat is asked to read it; the others take it at their hourly
 * config read. */
static void watch_utc_offset(struct gateway *g, time_t now_t, const struct tm *local)
{
    struct tm utc;
    gmtime_r(&now_t, &utc);
    int days = local->tm_year != utc.tm_year ? local->tm_year - utc.tm_year : local->tm_yday - utc.tm_yday;
    int16_t offset = (int16_t)(days * 1440 + (local->tm_hour - utc.tm_hour) * 60 + local->tm_min - utc.tm_min);
    if (g->session.has_utc_offset && offset == g->session.utc_offset_min)
        return;
    session_set_utc_offset(&g->session, offset);
    notice(g, "the devices' clock: UTC%+d min, for their own week", offset);
    struct gateway_device *source = heat_source(g);
    if (source)
        source->config_due = true;
}

/* Once a minute, and when forced: what each room's schedule has in force in
 * the home's local time, and when it next changes. Nothing without a clock. */
static void run_schedules(struct gateway *g, bool force)
{
    uint32_t unix = g->ops.unix_time(g->ops.ctx);
    if (!unix || (!force && unix / 60 == g->sched_minute))
        return;
    g->sched_minute = unix / 60;
    time_t now_t = (time_t)unix;
    struct tm tm;
    localtime_r(&now_t, &tm);
    watch_utc_offset(g, now_t, &tm);
    struct schedule_point p = {(uint8_t)((tm.tm_wday + 6) % 7), (uint16_t)(tm.tm_hour * 60 + tm.tm_min)};
    for (size_t i = 0; i < INSTALL_MAX_ROOMS; i++) {
        struct gateway_room *r = &g->rooms[i];
        if (!r->used)
            continue;
        struct schedule_point start, at;
        uint16_t setpoint = schedule_at(&r->schedule, p, &start), next = 0;
        bool has_next = schedule_next(&r->schedule, p, &at, &next);
        uint32_t next_unix = has_next ? unix_of(&tm, p, at) : 0;
        bool first = !r->sched_known;
        bool moved = first || start.day != r->sched_start.day || start.minute != r->sched_start.minute ||
                     setpoint != r->sched_setpoint;
        if (has_next != r->sched_has_next || next_unix != r->sched_next_unix || next != r->sched_next_setpoint)
            r->dirty = true; /* Home Assistant's next change */
        uint16_t before = r->sched_setpoint;
        r->sched_known = true;
        r->sched_setpoint = setpoint;
        r->sched_start = start;
        r->sched_has_next = has_next;
        r->sched_next_unix = next_unix;
        r->sched_next_setpoint = next;
        if (moved)
            block_changed(g, r, first, before);
    }
}

static void publish_schedule(struct gateway *g, const struct gateway_room *r)
{
    snprintf(g->topic, sizeof g->topic, "tado/zone/%u/schedule", r->zone);
    if (schedule_format(&r->schedule, g->payload, sizeof g->payload))
        publish(g);
}

bool gateway_set_auto(struct gateway *g, uint8_t zone, bool auto_mode)
{
    struct gateway_room *r = gateway_room(g, zone);
    if (!r)
        return false;
    if (r->auto_mode == auto_mode && !r->off)
        return true;
    r->auto_mode = auto_mode;
    r->off = false;
    r->dirty = true;
    save_soon(g);
    bool written = session_write_zone(&g->session, zone, now(g));
    notice(g, "room %s: %s%s", r->name, auto_mode ? "auto, on its schedule" : "heat, at its own setpoint",
           written ? "" : " (no device yet: it gets it when it joins the room)");
    if (auto_mode && !r->sched_known)
        notice(g, "room %s: no clock yet, the schedule starts once the time is known", r->name);
    return true;
}

bool gateway_set_schedule(struct gateway *g, uint8_t zone, const struct schedule *sched)
{
    struct gateway_room *r = gateway_room(g, zone);
    if (!r || !schedule_valid(sched))
        return false;
    if (!schedule_equal(&r->schedule, sched)) {
        r->schedule = *sched;
        r->dirty = true;
        save_schedules(g);
        notice(g, "room %s: new schedule", r->name);
        run_schedules(g, true);
    }
    publish_schedule(g, r); /* the echo a sender waits for, also for an unchanged week */
    return true;
}

bool gateway_set_timezone(struct gateway *g, const char *tz, const char *name)
{
    size_t len = strlen(tz);
    if (!name || !tz[0])
        name = ""; /* UTC is named by its empty rule */
    size_t name_len = strlen(name);
    if (!install_timezone_ok(tz, len) || !install_timezone_ok(name, name_len))
        return false;
    bool moved = strcmp(g->timezone, tz) != 0;
    if (!moved && strcmp(g->timezone_name, name) == 0)
        return true;
    memcpy(g->timezone, tz, len + 1);
    memcpy(g->timezone_name, name, name_len + 1);
    save_soon(g);
    if (name[0])
        notice(g, "time zone %s (%s)", name, tz);
    else
        notice(g, "time zone %s", tz[0] ? tz : "UTC");
    if (moved) {
        apply_timezone(g);
        run_schedules(g, true);
    }
    return true;
}

enum gateway_boost gateway_boost(struct gateway *g, uint8_t zone, bool on)
{
    struct gateway_room *r = gateway_room(g, zone);
    if (!r)
        return GATEWAY_BOOST_NO_ROOM;
    if (on) {
        if (r->off) {
            notice(g, "room %s is off: no boost", r->name);
            return GATEWAY_BOOST_OFF;
        }
        if (!session_boost(&g->session, zone, GATEWAY_BOOST_SETPOINT, GATEWAY_BOOST_MS, now(g)))
            return GATEWAY_BOOST_NO_DEVICE;
        notice(g, "room %s: boost to %u C for %u min", r->name, GATEWAY_BOOST_SETPOINT / 100u, GATEWAY_BOOST_MS / 60000u);
    } else {
        /* Ending it is writing the room's own state, which ends an overlay. */
        if (!gateway_boost_left(g, zone) || !session_write_zone(&g->session, zone, now(g)))
            return GATEWAY_BOOST_NONE;
        notice(g, "room %s: boost ended", r->name);
    }
    return GATEWAY_BOOST_OK;
}

bool gateway_set_stale_minutes(struct gateway *g, uint16_t minutes)
{
    if (minutes > INSTALL_STALE_MINUTES_MAX)
        return false;
    if (g->stale_minutes != minutes) {
        g->stale_minutes = minutes;
        save_soon(g);
    }
    return true;
}

/* The curve's cut below the maximum at outdoor (centi-C): 3.2 + 0.33 x
 * outdoor, rounded to the centi-degree, clamped to 0-8 C. */
static int32_t flow_cut_centi(int32_t outdoor_centi)
{
    int32_t x = 33 * outdoor_centi;
    int32_t cut = 320 + (x >= 0 ? x + 50 : x - 50) / 100;
    return cut < 0 ? 0 : cut > 800 ? 800 : cut;
}

int32_t gateway_flow_curve_centi(uint8_t max_c, int32_t outdoor_centi)
{
    int32_t v = max_c * 100 - flow_cut_centi(outdoor_centi);
    return v < TADO_FLOW_LIMIT_MIN_C * 100 ? TADO_FLOW_LIMIT_MIN_C * 100 : v;
}

uint8_t gateway_flow_curve(uint8_t max_c, int32_t outdoor_centi)
{
    int v = max_c - (flow_cut_centi(outdoor_centi) + 50) / 100; /* the cut rounded, as freedo DefaultFlowAt */
    return (uint8_t)(v < TADO_FLOW_LIMIT_MIN_C ? TADO_FLOW_LIMIT_MIN_C : v);
}

/* Serves circuit 1 the weather curve's limit, once a minute: moved only when
 * the exact value is a whole degree away from what it serves, and at most
 * every GATEWAY_FLOW_MIN_INTERVAL_MS, as each move has the thermostat read
 * its config again; back to the maximum at once without a fresh reading. */
static void run_flow_curve(struct gateway *g, bool at_once)
{
    if (g->has_outdoor && now(g) - g->outdoor_ms > GATEWAY_OUTDOOR_MAX_MS) {
        g->has_outdoor = false;
        g->gateway_state_dirty = true;
        notice(g, "outdoor temperature: none for an hour");
    }
    uint8_t want = g->flow_limit_c;
    bool curve = g->flow_curve && g->flow_limit_c && g->has_outdoor;
    if (curve) {
        /* Every move counts for the pace, the one back to the maximum too:
         * a sensor that comes and goes moves it at most every half hour. */
        int32_t exact = gateway_flow_curve_centi(g->flow_limit_c, g->outdoor);
        int32_t off = exact - g->served_flow_c * 100;
        bool far = off >= GATEWAY_FLOW_HYSTERESIS_C * 100 || off <= -GATEWAY_FLOW_HYSTERESIS_C * 100;
        bool soon = !at_once && g->flow_moved && now(g) - g->flow_moved_ms < GATEWAY_FLOW_MIN_INTERVAL_MS;
        /* The first reading after one set by hand counts at once; after a
         * fallback (the sensor gone) it waits its turn. */
        soon &= g->flow_fell_back || g->served_flow_c != g->flow_limit_c;
        want = (far || at_once) && !soon ? gateway_flow_curve(g->flow_limit_c, g->outdoor) : g->served_flow_c;
    }
    if (want == g->served_flow_c)
        return;
    g->served_flow_c = want;
    g->flow_moved = true;
    g->flow_moved_ms = now(g);
    g->flow_fell_back = !curve && g->flow_curve && g->flow_limit_c;
    g->gateway_state_dirty = true;
    session_set_flow_limit(&g->session, want);
    struct gateway_device *source = heat_source(g);
    if (source)
        source->config_due = true; /* its d/config ETag moved: read it, then c/1/config */
    if (curve)
        notice(g, "flow limit %u C from the weather curve at %s%d.%02d C outside", want, g->outdoor < 0 ? "-" : "",
               abs(g->outdoor) / 100, abs(g->outdoor) % 100);
    else if (g->flow_curve && want)
        notice(g, "flow limit %u C: no outdoor reading for the weather curve", want);
}

/* The gateway's two sensors in Home Assistant while they mean something: the
 * outdoor temperature with a topic set, the flow limit with one set; taken
 * out (an empty config) otherwise. */
static void discover_gateway_sensors(struct gateway *g)
{
    uint8_t want = (g->outdoor_topic[0] ? 1u << HA_GATEWAY_OUTDOOR : 0) |
                   (g->flow_limit_c ? 1u << HA_GATEWAY_FLOW_LIMIT : 0);
    for (int k = HA_GATEWAY_OUTDOOR; k <= HA_GATEWAY_FLOW_LIMIT; k++) {
        uint8_t bit = (uint8_t)(1u << k);
        if (g->gateway_discovered != 0xff && (g->gateway_discovered & bit) == (want & bit))
            continue;
        if (!ha_gateway_sensor_discovery(g->topic, sizeof g->topic, g->payload, sizeof g->payload,
                                         (enum ha_gateway_sensor)k))
            continue;
        if (!(want & bit))
            g->payload[0] = '\0';
        publish(g);
    }
    g->gateway_discovered = want;
}

static void publish_gateway_state(struct gateway *g)
{
    if (!g->gateway_state_dirty)
        return;
    discover_gateway_sensors(g);
    g->gateway_state_dirty = false;
    snprintf(g->topic, sizeof g->topic, "%s", HA_GATEWAY_STATE_TOPIC);
    if (ha_gateway_state(g->payload, sizeof g->payload, g->has_outdoor, g->outdoor,
                         g->flow_curve || g->flow_limit_c ? g->served_flow_c : 0))
        g->ops.publish(g->ops.ctx, g->topic, g->payload, true);
}

bool gateway_set_flow_limit(struct gateway *g, uint8_t flow_limit_c)
{
    if (!install_flow_limit_ok(flow_limit_c))
        return false;
    if (g->flow_limit_c == flow_limit_c)
        return true;
    g->flow_limit_c = flow_limit_c;
    g->gateway_state_dirty = true;
    save_soon(g);
    char what[40];
    snprintf(what, sizeof what, flow_limit_c ? "%u C" : "off: the boiler's own maximum", flow_limit_c);
    notice(g, "flow limit %s%s", what, heat_source(g) ? "" : " (no wall thermostat yet)");
    run_flow_curve(g, true); /* one move, to what the curve gives now: the thermostat reads it once */
    return true;
}

const char *gateway_apply_settings(struct gateway *g, const struct gateway_settings *s)
{
    if (!s->has_stale_minutes && !s->has_flow_limit && !s->has_timezone && !s->has_flow_curve && !s->has_outdoor_topic)
        return "stale_minutes, flow_limit, flow_curve, outdoor_topic or timezone required";
    if (s->has_outdoor_topic &&
        (!s->outdoor_topic || (s->outdoor_topic[0] && !install_topic_ok(s->outdoor_topic, strlen(s->outdoor_topic)))))
        return "outdoor_topic: up to " STR(INSTALL_TOPIC_MAX) " bytes, no + or #, quotes or backslashes";
    if (s->has_stale_minutes && (s->stale_minutes < 0 || s->stale_minutes > INSTALL_STALE_MINUTES_MAX))
        return "stale_minutes: 0-" STR(INSTALL_STALE_MINUTES_MAX);
    if (s->has_flow_limit && (s->flow_limit_c < 0 || s->flow_limit_c > 255 || !install_flow_limit_ok((uint8_t)s->flow_limit_c)))
        return "flow_limit: 0 (none) or " STR(TADO_FLOW_LIMIT_MIN_C) "-" STR(TADO_FLOW_LIMIT_MAX_C) " degrees C";
    if (s->has_timezone && (!s->timezone || !install_timezone_ok(s->timezone, strlen(s->timezone))))
        return "timezone: a POSIX TZ such as CET-1CEST,M3.5.0,M10.5.0/3, empty for UTC";
    if (s->has_timezone_name &&
        (!s->has_timezone || !s->timezone_name || !install_timezone_ok(s->timezone_name, strlen(s->timezone_name))))
        return "timezone_name: a zone such as Europe/Amsterdam, with its timezone";
    if (s->has_stale_minutes)
        gateway_set_stale_minutes(g, (uint16_t)s->stale_minutes);
    if (s->has_flow_limit)
        gateway_set_flow_limit(g, (uint8_t)s->flow_limit_c);
    if (s->has_timezone)
        gateway_set_timezone(g, s->timezone, s->timezone_name);
    if (s->has_outdoor_topic && strcmp(g->outdoor_topic, s->outdoor_topic) != 0) {
        snprintf(g->outdoor_topic, sizeof g->outdoor_topic, "%s", s->outdoor_topic);
        g->has_outdoor = false; /* the old sensor's reading is no word on the new one's */
        g->gateway_state_dirty = true;
        g->measure_topics_gen++;
        save_soon(g);
        notice(g, g->outdoor_topic[0] ? "outdoor temperature: from %s" : "outdoor temperature: none%s",
               g->outdoor_topic[0] ? g->outdoor_topic : "");
    }
    if (s->has_flow_curve && g->flow_curve != s->flow_curve) {
        g->flow_curve = s->flow_curve;
        g->gateway_state_dirty = true;
        save_soon(g);
        notice(g, "weather curve %s", g->flow_curve ? "on" : "off");
        run_flow_curve(g, true); /* seen at once on the page */
    }
    return NULL;
}

uint32_t gateway_boost_left(struct gateway *g, uint8_t zone)
{
    return (session_boost_left_ms(&g->session, zone, now(g)) + 999) / 1000;
}

bool gateway_set_lock(struct gateway *g, const uint8_t eui[8], bool on)
{
    struct gateway_device *d = gateway_device(g, eui);
    if (!d || !is_valve(d))
        return false;
    if (d->d.locked == on)
        return true;
    d->d.locked = on;
    d->dirty = true;
    save_soon(g);
    /* Served from now on too: a valve that misses the write reads it after
     * its next config read. */
    bool written = session_write_lock(&g->session, eui, now(g));
    notice(g, "%s: child lock %s%s", d->d.serial, on ? "on" : "off",
           written ? "" : ", written when it next reads it (too many lock writes at once)");
    return true;
}

bool gateway_reboot(struct gateway *g, const uint8_t eui[8])
{
    struct gateway_device *d = gateway_device(g, eui);
    if (!d || !session_reboot(&g->session, eui, d->zone, now(g)))
        return false;
    char e[17];
    notice(g, "%s: asked to restart", d->d.serial[0] ? d->d.serial : eui_str(eui, e));
    return true;
}

bool gateway_write_config(struct gateway *g, const uint8_t eui[8])
{
    struct gateway_device *d = gateway_device(g, eui);
    if (!d || d->d.kind == HA_KIND_UNKNOWN ||
        session_write_config(&g->session, eui, shape_of(d), now(g)) != SESSION_CONFIG_SENT)
        return false;
    notice(g, "%s: config %s%s", d->d.serial, is_thermostat(d) ? "to be read again" : "written to it",
           is_valve(d) ? " (it homes its motor)" : "");
    return true;
}

enum gateway_module_set gateway_set_module(struct gateway *g, const uint8_t eui[8], uint16_t module,
                                           uint16_t current)
{
    struct gateway_device *d = gateway_device(g, eui);
    if (!d || !is_thermostat(d))
        return GATEWAY_MODULE_NO_THERMOSTAT;
    if (!tado_thermostat_module_ok(module))
        return GATEWAY_MODULE_REFUSED;
    if (current != d->d.module)
        return GATEWAY_MODULE_CONFLICT;
    char e[17];
    notice(g, "%s %s: boiler interface module set to %u (%s), was %u; it is asked to read its config again",
           d->d.serial, eui_str(eui, e), module, tado_module_family(module), d->d.module);
    d->d.module = module;
    d->dirty = true;
    d->module_reread = false;
    d->config_due = true;
    save_install(g);
    return GATEWAY_MODULE_SET;
}

bool gateway_assign(struct gateway *g, const uint8_t eui[8], uint8_t zone)
{
    struct gateway_device *d = gateway_device(g, eui);
    if (!d || (zone != 0 && !gateway_room(g, zone)))
        return false;
    if (d->zone == zone)
        return true;
    struct gateway_device *m[SESSION_MAX_MEMBERS];
    if (zone && members_of(g, zone, m) == SESSION_MAX_MEMBERS)
        return false;
    uint8_t old = d->zone;
    d->zone = zone;
    bool source_changed = sync_session(g);
    save_install(g);
    char e[17];
    if (zone) {
        week_due(g, d); /* its new room's week, whatever it held before */
        notice(g, "%s %s put in room %s, %s", d->d.serial, eui_str(eui, e), gateway_room(g, zone)->name,
               owner_of(g, zone) == d ? "which it measures" : "following its owner");
    }
    else
        notice(g, "%s %s taken out of its room", d->d.serial, eui_str(eui, e));
    /* Each valve and sensor in the rooms that changed gets its config written
     * at once, as the bridge writes a valve that joined. A device reloads its
     * zone peers only on that (or a changed d/config): a sensor whose own
     * config stayed the same went on sending to a valve that had left
     * (2026-12-01). A valve also homes its motor and calibrates on it, so once
     * per change. The wall thermostat ignores a written config: it is asked to
     * read its own, which names every zone. A new heat source changes every
     * room's zone. */
    configs_due(g, source_changed, old, zone);
    return true;
}

/* --- pairing ---------------------------------------------------------------- */

static bool pair_running(const struct gateway *g)
{
    return g->pair == GATEWAY_PAIR_OPEN || g->pair == GATEWAY_PAIR_JOINING;
}

/* STATS counter numbers (docs/HOSTLINK.md). */
enum { ST_RX_OK, ST_RX_CRC_FAIL, ST_RX_UNVERIFIED, ST_BEACONS, ST_ACKS, ST_REFUSED, ST_JOBS_OK, ST_JOBS_FAILED,
       ST_JOBS_TIMED_OUT, ST_RADIO_ERRORS, ST_LINK_CRC, ST_LINK_RESYNCS, ST_ACKS_LATE, ST_ANCHORED, ST_DUPLICATES };

/* What the CC1312 counted while the window was open: where a joiner's frame
 * may have gone when the session never saw it (a d/pair 2.04, 2026-12-01). */
static void log_pair_stats(struct gateway *g)
{
    uint32_t now_c[GATEWAY_STATS];
    bool whole = g->pair_stats_taken && gwlink_stats(&g->link, now_c, GATEWAY_STATS) == GATEWAY_STATS;
    g->pair_stats_taken = false;
    if (!whole)
        return; /* no answer, or a firmware without all of them */
    uint32_t d[GATEWAY_STATS];
    for (size_t i = 0; i < GATEWAY_STATS; i++)
        d[i] = now_c[i] - g->pair_stats[i]; /* wrapping counters */
    notice(g, "cc1312 while pairing: rx %lu (crc fail %lu, unverified %lu, duplicates %lu), acks %lu (late %lu), "
              "refused %lu, beacons %lu, jobs ok %lu failed %lu timed out %lu, radio errors %lu, link errors %lu",
           (unsigned long)d[ST_RX_OK], (unsigned long)d[ST_RX_CRC_FAIL], (unsigned long)d[ST_RX_UNVERIFIED],
           (unsigned long)d[ST_DUPLICATES], (unsigned long)d[ST_ACKS], (unsigned long)d[ST_ACKS_LATE],
           (unsigned long)d[ST_REFUSED], (unsigned long)d[ST_BEACONS], (unsigned long)d[ST_JOBS_OK],
           (unsigned long)d[ST_JOBS_FAILED], (unsigned long)d[ST_JOBS_TIMED_OUT], (unsigned long)d[ST_RADIO_ERRORS],
           (unsigned long)(d[ST_LINK_CRC] + d[ST_LINK_RESYNCS]));
}

static void close_pair_window(struct gateway *g, enum gateway_pair_state end)
{
    g->pair = end;
    if (g->configured)
        log_pair_stats(g);
    if (g->configured && gwlink_pair_window(&g->link, 0) != HL_OK)
        notice(g, "could not close the pair window; the CC1312 closes it at its deadline");
    if (end != GATEWAY_PAIR_JOINED)
        session_close_pair_window(&g->session);
}

bool gateway_pair(struct gateway *g, uint16_t seconds)
{
    if (!g->configured || seconds == 0) {
        notice(g, "pair window not opened: the cc1312 is not configured");
        return false;
    }
    if (session_pair_state(&g->session) == SESSION_PAIR_PAIRING) {
        notice(g, "pair window not opened: a device is joining");
        return false;
    }
    if (!free_device_slot(g)) {
        notice(g, "pair window not opened: the device table is full");
        return false;
    }
    int status = gwlink_pair_window(&g->link, seconds);
    if (status != HL_OK) {
        notice(g, "cc1312 refused the pair window (status %d)", status);
        return false;
    }
    session_open_pair_window(&g->session);
    g->pair_stats_taken = gwlink_stats(&g->link, g->pair_stats, GATEWAY_STATS) == GATEWAY_STATS;
    g->pair = GATEWAY_PAIR_OPEN;
    g->pair_until_ms = now(g) + seconds * 1000u;
    notice(g, "pair window open for %u s: long-press the device's button", seconds);
    return true;
}

void gateway_close_pair(struct gateway *g)
{
    if (pair_running(g) && session_pair_state(&g->session) != SESSION_PAIR_PAIRING)
        close_pair_window(g, GATEWAY_PAIR_CLOSED);
}

uint32_t gateway_pair_left(struct gateway *g)
{
    int32_t left = (int32_t)(g->pair_until_ms - now(g));
    return pair_running(g) && left > 0 ? ((uint32_t)left + 999) / 1000 : 0;
}

static void watch_pairing(struct gateway *g)
{
    if (!pair_running(g))
        return;
    switch (session_pair_state(&g->session)) {
    case SESSION_PAIR_JOINED:
        /* The joiner talks our key now: stop answering under the shared one. */
        close_pair_window(g, GATEWAY_PAIR_JOINED);
        break;
    case SESSION_PAIR_FAILED:
        notice(g, "pairing failed");
        close_pair_window(g, GATEWAY_PAIR_FAILED);
        break;
    case SESSION_PAIR_PAIRING:
        g->pair = GATEWAY_PAIR_JOINING; /* it ends in JOINED or FAILED, past the window too */
        break;
    default:
        if ((int32_t)(now(g) - g->pair_until_ms) >= 0) {
            notice(g, "pair window closed: no device joined");
            close_pair_window(g, GATEWAY_PAIR_CLOSED);
        }
    }
}

/* --- the loop --------------------------------------------------------------- */

/* A configured CC1312 that went quiet, or left a request unanswered (any:
 * a TX, the pair window, STATS), gets a PING; one that does not answer it is
 * configured again from scratch, which resets it when it stays silent. */
static void check_radio(struct gateway *g)
{
    if (!g->configured || (!g->link.unanswered && now(g) - g->link.heard_ms < GATEWAY_RADIO_QUIET_MS))
        return;
    uint16_t fw;
    if (gwlink_ping(&g->link, &fw) == HL_OK)
        return;
    g->configured = false;
    notice(g, "cc1312 stopped answering: configuring it again");
    unanswered(g);
    g->next_config_ms = now(g);
}

void gateway_run(struct gateway *g, uint32_t timeout_ms)
{
    check_radio(g);
    if (!g->configured && (int32_t)(now(g) - g->next_config_ms) >= 0)
        configure(g);
    gwlink_poll(&g->link, timeout_ms);
    /* Handling an event can send, and sending reads: drain what that queues too. */
    while (gwlink_next_event(&g->link, &g->ev)) {
        if (g->ev.ev.type == LINK_EV_LOG)
            on_cc1312_log(g, &g->ev);
        else if (g->ev.ev.type == LINK_EV_RX)
            on_rx(g, &g->ev.ev);
        session_on_event(&g->session, &g->ev.ev, now(g));
    }
    if (g->link.events_dropped != g->events_dropped) {
        notice(g, "cc1312: %lu events lost while waiting on a reply (queue full)",
               (unsigned long)(g->link.events_dropped - g->events_dropped));
        g->events_dropped = g->link.events_dropped;
    }
    if (g->sync_due) {
        g->sync_due = false;
        if (sync_session(g))
            configs_due(g, true, 0, 0);
    }
    pump_configs(g);
    watch_modules(g);
    run_schedules(g, false);
    step_controllers(g);
    if ((int32_t)(now(g) - g->flow_due_ms) >= 0) {
        g->flow_due_ms = now(g) + 60000;
        run_flow_curve(g, false);
    }
    publish_gateway_state(g);
    if (g->observers_due && g->ops.save_observers && (int32_t)(now(g) - g->observers_retry_ms) >= 0) {
        struct session_observer_saved list[INSTALL_MAX_ROOMS * SESSION_MAX_OBSERVERS];
        g->observers_due =
            !g->ops.save_observers(g->ops.ctx, list, session_observers(&g->session, list, sizeof list / sizeof list[0]));
        g->observers_retry_ms = now(g) + 10000; /* a failed write: again in 10 s, not every run */
    }
    watch_weeks(g);
    session_tick(&g->session, now(g));
    watch_pairing(g);
    publish_dirty(g);
    if (g->save_pending && (int32_t)(now(g) - g->save_due_ms) >= 0)
        save_install(g);
}

void gateway_flush(struct gateway *g)
{
    if (g->save_pending)
        save_install(g);
}

void gateway_command(struct gateway *g, const char *topic, const char *payload, size_t len, bool retained)
{
    if (measure_message(g, topic, payload, len, retained))
        return;
    /* A retained message is an old command again on every reconnect, and an
     * empty one is how a retained one is cleared: neither is a command. */
    if (len == 0 || retained)
        return;
    if (strcmp(topic, HA_PAIR_TOPIC) == 0) {
        gateway_pair(g, GATEWAY_PAIR_WINDOW_S);
        return;
    }
    bool ok = true;
    unsigned zone = 0;
    char serial[INSTALL_SERIAL_MAX + 1];
    if (ha_lock_command(topic, serial, sizeof serial)) {
        bool on = payload_is(payload, len, "ON");
        struct gateway_device *d = device_by_serial(g, serial);
        ok = (on || payload_is(payload, len, "OFF")) && d && gateway_set_lock(g, d->eui, on);
    } else if (strcmp(topic, HA_HOME_SET_TOPIC) == 0) {
        bool away = payload_is(payload, len, HA_AWAY);
        ok = away || payload_is(payload, len, HA_HOME);
        if (ok)
            gateway_set_away(g, away);
    } else {
        switch (ha_zone_command(topic, &zone)) {
        case HA_ZONE_SETPOINT_SET: {
            int32_t c = ha_parse_centi(payload, len);
            ok = c >= 0 && gateway_set_setpoint(g, (uint8_t)zone, (uint16_t)c);
            break;
        }
        case HA_ZONE_MODE_SET: {
            ok = false;
            if (payload_is(payload, len, "off"))
                ok = gateway_set_off(g, (uint8_t)zone, true);
            else if (payload_is(payload, len, "heat") || payload_is(payload, len, "auto"))
                ok = gateway_set_auto(g, (uint8_t)zone, payload_is(payload, len, "auto"));
            break;
        }
        case HA_ZONE_SCHEDULE_SET: {
            struct schedule sched;
            ok = schedule_parse(payload, len, &sched) && gateway_set_schedule(g, (uint8_t)zone, &sched);
            break;
        }
        case HA_ZONE_PRESET_SET: {
            bool boost = payload_is(payload, len, "boost");
            ok = (boost || payload_is_none(payload, len)) && gateway_boost(g, (uint8_t)zone, boost) == GATEWAY_BOOST_OK;
            break;
        }
        case HA_ZONE_SOURCE_SET:
            ok = gateway_set_room_source(g, (uint8_t)zone, payload, len);
            break;
        case HA_ZONE_TEMPERATURE_SET:
            ok = gateway_room_temperature(g, (uint8_t)zone, payload, len);
            break;
        case HA_ZONE_WINDOW_SET: {
            enum session_window w;
            ok = gateway_window_word(payload, len, &w) && gateway_window(g, (uint8_t)zone, w);
            break;
        }
        case HA_ZONE_NO_COMMAND:
            break;
        }
    }
    if (!ok)
        notice(g, "%s refused: %.*s", topic, (int)(len < 16 ? len : 16), payload);
}

void gateway_announce(struct gateway *g)
{
    g->ops.publish(g->ops.ctx, HA_STATUS_TOPIC, HA_ONLINE, true);
    if (ha_away_discovery(g->topic, sizeof g->topic, g->payload, sizeof g->payload))
        publish(g);
    g->gateway_discovered = 0xff; /* unknown after a reconnect: each sent, or taken out */
    g->gateway_state_dirty = true;
    publish_home(g);
    for (size_t i = 0; i < INSTALL_MAX_DEVICES; i++) {
        g->devices[i].discovered = 0;
        g->devices[i].dirty = true;
    }
    for (size_t i = 0; i < INSTALL_MAX_ROOMS; i++) {
        g->rooms[i].discovered = 0;
        g->rooms[i].dirty = true;
        if (g->rooms[i].used)
            publish_schedule(g, &g->rooms[i]);
    }
    publish_dirty(g);
}
