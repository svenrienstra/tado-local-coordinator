#ifndef GATEWAY_H
#define GATEWAY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gwlink.h"
#include "ha.h"
#include "install.h"
#include "schedule.h"
#include "z2m.h"
#include "zonectl.h"
#include "session.h"

/* The gateway application around the session (docs/PLAN.md 4.2), still
 * without any ESP-IDF: the ESP32 build gives it a UART, NVS, the clock and
 * MQTT through gateway_ops, and the Mac tests give it the CC1312 firmware.
 *
 * It configures the CC1312 and configures it again whenever it rebooted (it
 * keeps nothing across a reset), keeps the frame counter ahead in reserved
 * blocks, and keeps the carrier the CC1312 tunes to. It keeps the rooms and
 * the joined devices: a device is paired first and then put in a room, as in
 * the tado app (docs/PLAN.md 3.9), and the room's zone is served from then on.
 * It publishes what the devices report for Home Assistant.
 *
 * Not thread-safe: one task calls everything. */

/* Frame counters reserved at a time. The floor in flash stays a block ahead
 * of the CC1312, so a restart never reuses a counter. */
/* The STATS counters the gateway reads (docs/HOSTLINK.md), up to rx_duplicates. */
#define GATEWAY_STATS 15
#define GATEWAY_COUNTER_BLOCK   65536u
/* How far a kept carrier may sit from GATEWAY_CHANNEL_KHZ (the firmware's
 * TUNE_MAX_HZ), as the Java host keeps it. */
#define GATEWAY_CHANNEL_KHZ     868335u
#define GATEWAY_TUNE_MAX_KHZ    40u
#define GATEWAY_PAIR_WINDOW_S   120u
/* How long after the last setpoint change it is saved to flash. */
#define GATEWAY_SAVE_DELAY_MS   30000u
/* A boost, as the tado app's: 25 C for 30 minutes (freedo BoostDuration). */
#define GATEWAY_BOOST_SETPOINT  2500u
#define GATEWAY_BOOST_MS        (30u * 60000u)
/* A thermostat that reports another interface module id than the one held is
 * asked to read its config again at most this often (freedo). */
#define GATEWAY_MODULE_REREAD_MS (10u * 60000u)
/* A room's devices read its changed week again once its changes stop for
 * this long, so a burst of setpoint clicks costs them one read. */
#define GATEWAY_WEEK_SETTLE_MS 30000u
#define GATEWAY_WEEK_CHECK_MS  5000u
/* A wall thermostat with no interface module id this long after it became
 * known is a problem in Home Assistant (in freedo #37 the report came 6 to 8
 * minutes after the join). */
#define GATEWAY_MODULE_MISSING_MS (10u * 60000u)
/* The CC1312 says something every few seconds (its carrier offset, devices'
 * frames); one not heard this long gets a PING. One that answers nothing this
 * long has its reset line pulsed, and again after twice as long while it
 * stays silent, up to the most (a probe on its JTAG header can hold it in
 * reset: docs/WIRING.md). */
#define GATEWAY_RADIO_QUIET_MS       30000u
#define GATEWAY_RADIO_SILENT_MS      5000u
#define GATEWAY_RADIO_RESET_MAX_MS   (5u * 60000u)
/* Counters the CC1312 may use on its own (beacon answers) between two TXs. */
#define GATEWAY_COUNTER_MARGIN  256u

/* What the gateway keeps in flash, loaded at boot. */
struct gateway_identity {
    uint8_t coordinator[8];
    uint8_t network_key[16];
    uint32_t counter_floor;  /* the next unreserved frame counter */
    uint32_t channel_khz;
    uint32_t home_id;
};

struct gateway_ops {
    void *ctx;
    void (*log)(void *ctx, const char *line);
    void (*rng)(void *ctx, uint8_t *out, size_t n);
    /* Unix seconds, 0 while the clock is not set. */
    uint32_t (*unix_time)(void *ctx);
    /* Dropped while MQTT is down: state is retained and sent again on the
     * next report or gateway_announce. */
    void (*publish)(void *ctx, const char *topic, const char *payload, bool retain);
    /* Persist; false when the write failed. */
    bool (*save_counter_floor)(void *ctx, uint32_t floor);
    void (*save_channel)(void *ctx, uint32_t khz);
    /* The installation, encoded (install.h), whenever it changed. */
    void (*save_install)(void *ctx, const uint8_t *blob, size_t len);
    /* The rooms' schedules (install_encode_schedules), whenever one changed. */
    void (*save_schedules)(void *ctx, const uint8_t *blob, size_t len);
    /* Pulses the CC1312's reset line; NULL where there is none. */
    void (*reset_radio)(void *ctx);
    /* Optional. The observers of the measures of the rooms the gateway
     * drives (session_observers), whenever they moved: given back with
     * gateway_restore_observers at the next start. */
    bool (*save_observers)(void *ctx, const struct session_observer_saved *list, size_t n); /* false: try again */
};

enum gateway_pair_state {
    GATEWAY_PAIR_IDLE,
    GATEWAY_PAIR_OPEN,     /* the window runs: long-press the device */
    GATEWAY_PAIR_JOINING,  /* d/pair is out */
    GATEWAY_PAIR_JOINED,   /* the last window ended with pair_joined joining */
    GATEWAY_PAIR_FAILED,
    GATEWAY_PAIR_CLOSED,   /* the last window ended with no device */
};

struct gateway {
    struct gateway_ops ops;
    struct gateway_identity id;
    struct gwlink link;
    struct session session;

    bool configured;          /* the CC1312 has our CONFIG since its last boot */
    uint32_t config_order;    /* gwlink order of that CONFIG's reply */
    uint32_t config_floor;    /* reserved for a CONFIG not yet taken, or 0 */
    uint32_t counter_next;    /* the next frame counter the CC1312 gives out */
    uint32_t next_config_ms;  /* when to try again after a failed CONFIG */
    /* While the CC1312 does not answer: since when, the last reset pulse (or
     * the silence's start), and the silence before the next one, doubling
     * while it stays silent; radio_reset_wait_ms is 0 while it answers. */
    uint32_t radio_silent_since_ms;
    uint32_t radio_reset_ms;
    uint32_t radio_reset_wait_ms;
    bool restated;            /* each room was written once since our boot */
    bool sync_due;            /* a device's kind became known in a session callback */
    uint32_t configs_after_ms; /* config writes wait for a free slot until then; 0: none waits */
    struct gwlink_event ev;   /* the event being handled */
    uint32_t events_dropped;  /* gwlink's count, as last logged */

    enum gateway_pair_state pair;
    uint32_t pair_until_ms;
    uint8_t pair_joined[8];
    uint32_t pair_stats[GATEWAY_STATS]; /* the CC1312's counters as the window opened */
    bool pair_stats_taken;    /* pair_stats holds the counters at the window's start */
    uint8_t refused[8];       /* the last device the full table turned away */
    uint8_t next_zone;        /* where a new room's number is looked for */
    bool away;                /* the whole home */
    uint16_t stale_minutes;   /* a room unconfirmed this long shows as unavailable; 0: never */
    uint8_t flow_limit_c;     /* circuit 1's flow limit, 0: none; the weather curve's maximum */
    /* The weather curve (freedo tado/flow_limit.go DefaultFlowAt): served
     * below flow_limit_c by 3.2 + 0.33 x outdoor C, the cut 0-8 C, in whole
     * degrees, moved only by GATEWAY_FLOW_HYSTERESIS_C and at most every
     * GATEWAY_FLOW_MIN_INTERVAL_MS; flow_limit_c itself without a fresh
     * outdoor reading. */
    bool flow_curve;
    uint8_t served_flow_c;    /* what circuit 1 is served now */
    bool flow_moved;          /* it moved: flow_moved_ms holds when */
    bool flow_fell_back;      /* that move was back to the maximum, the outdoor reading gone */
    uint32_t flow_moved_ms;
    char outdoor_topic[INSTALL_TOPIC_MAX + 1]; /* the outdoor sensor's topic, "" none */
    bool has_outdoor;         /* a reading GATEWAY_OUTDOOR_MAX_MS fresh */
    int16_t outdoor;          /* centi-C */
    uint32_t outdoor_ms;
    bool gateway_state_dirty; /* the outdoor reading or the served limit moved: published */
    uint32_t flow_due_ms;
    uint8_t gateway_discovered;  /* which of the gateway's sensors Home Assistant has (0xff: not known) */
    /* What the platform reports of its resources, shown in /api/state; 0 where
     * it reports none (the Mac build). */
    struct gateway_resources {
        uint32_t heap_free, heap_min_free, heap_largest; /* bytes */
        uint32_t stack_min_free;                         /* the gateway task's, bytes */
        uint32_t psram_free;
        uint32_t uptime_s;
        const char *reset_reason; /* why the platform last started, NULL: not known */
        const char *firmware;     /* the running build, NULL: not known */
    } resources;
    bool save_pending;        /* setpoints changed and not yet saved */
    uint32_t save_due_ms;

    /* The joined devices and the rooms, with what goes to Home Assistant:
     * published at the end of gateway_run when dirty, so a device's answer
     * never waits for MQTT. */
    struct gateway_device {
        bool used, dirty;
        uint8_t eui[8];
        uint8_t zone;         /* its room, 0 for none */
        bool waiting;         /* asked for its config, which needs a room */
        bool config_due;      /* its config changed: to be written (or reread) when a slot is free */
        bool module_reported; /* module_heard holds the id it last reported, for one notice per change */
        uint16_t module_heard;
        bool module_reread;   /* asked to read its config again for a report unlike d.module */
        uint32_t module_reread_ms;
        uint32_t known_ms;    /* when its serial became known (or the gateway started) */
        /* Its room's week to be read again (POST d/sched) at week_due_ms;
         * week_asked: once since the start, after its first config read. */
        bool week_due, week_asked;
        uint32_t week_due_ms;
        uint32_t week_read_ms; /* when it last read the week, 0 never */
        struct ha_device d;   /* with its serial, "" until a request named it */
        uint64_t discovered;  /* entities whose discovery config went out */
    } devices[INSTALL_MAX_DEVICES];
    struct gateway_room {
        bool used, dirty;
        uint8_t zone;
        uint16_t setpoint;    /* centi-degrees C, at home */
        uint16_t away_setpoint; /* in away; 0: off */
        bool off;             /* switched off: no heating, home or away */
        struct tado_zone_options options; /* controller and open window; zeroed: the defaults */
        char name[INSTALL_NAME_MAX + 1];
        char source[INSTALL_SOURCE_MAX + 1]; /* "": its week is edited here; else the name of what sends it over MQTT */
        struct tado_report r; /* its owner's reports */
        uint32_t temp_ms, zone_temp_ms, humidity_ms; /* when its owner last reported them */
        struct ha_target target; /* as last published */
        bool unconfirmed;     /* since unconfirmed_ms its device has not confirmed its target */
        uint32_t unconfirmed_ms;
        uint64_t discovered;
        /* Auto: the room follows its schedule. What is in force is known once
         * the clock is: until then a room in Auto gets no write. */
        bool auto_mode;
        struct schedule schedule;
        bool sched_known;
        uint16_t sched_setpoint;       /* in force now, 0: off */
        struct schedule_point sched_start; /* where that block started */
        bool sched_has_next;
        uint32_t sched_next_unix;
        uint16_t sched_next_setpoint;
        /* The ETag of the week its devices hold for their offline program. */
        bool week_known;
        uint8_t week_etag[TADO_ETAG_LEN];
        /* Measured by the gateway (docs/PLAN.md "Virtual devices"): the
         * temperature sent for it, while GATEWAY_SENT_TEMP_MAX_MS fresh. */
        bool gateway_measures;
        /* And owns it on air: its devices follow the controller's demand
         * (session_set_zone_owned); off by default, only while measured. */
        bool gateway_drives;
        bool has_last_temp;    /* the temperature its measure last carried */
        int16_t last_temp;
        char measure_topic[INSTALL_TOPIC_MAX + 1]; /* read from this topic too, "" none */
        bool has_sent_temp;
        int16_t sent_temp;     /* centi-degrees C */
        uint32_t sent_temp_ms;
        uint32_t sent_max_ms;  /* how long it serves: by where it came from */
        /* The valve's controller run here (zonectl.h): for a room the gateway
         * measures its demand; for the others beside its device's, to compare. */
        struct zonectl ctl;
        enum gateway_measure { GATEWAY_MEASURE_NONE, GATEWAY_MEASURE_SENT, GATEWAY_MEASURE_DEVICE } ctl_source;
        uint8_t ctl_demand;    /* percent, at its last step */
    } rooms[INSTALL_MAX_ROOMS];
    uint32_t ctl_due_ms;
    bool observers_due;          /* the session's observers moved: saved at the next run */
    uint32_t observers_retry_ms;
    uint32_t measure_topics_gen; /* moves when a room's measure topic does: the MQTT side subscribes again */
    /* Zigbee2MQTT's temperature sensors, as topics to offer for a room (the
     * MQTT side scans its device list, z2m.h). */
    char sensor_topics[Z2M_SENSORS][INSTALL_TOPIC_MAX + 1];
    size_t n_sensor_topics;
    bool more_sensors;
    uint32_t weeks_checked_ms;
    uint32_t sched_minute;    /* the Unix minute the schedules were last looked at */
    char timezone[INSTALL_TIMEZONE_MAX + 1]; /* POSIX TZ of the home, which schedules run in; "" for UTC */
    char timezone_name[INSTALL_TIMEZONE_MAX + 1]; /* the zone the page picked it as, "" for none */
    char topic[96], payload[HA_PAYLOAD_MAX]; /* publishing scratch; a climate config is up to about 1.6 KB */
};

/* A free-running millisecond clock comes in through link_ops.now_ms. */
/* in: the rooms and devices saved last (save_install, with the schedules of
 * save_schedules decoded into it), read here only. */
void gateway_init(struct gateway *g, const struct gateway_identity *id, const struct install *in,
                  const struct gateway_ops *ops, const struct gwlink_ops *link_ops);

/* Fills a new identity: a random coordinator EUI ending in c5 1b 00, a random
 * network key and home id, counter floor 1, the default carrier. */
void gateway_new_identity(struct gateway_identity *id, void (*rng)(void *ctx, uint8_t *out, size_t n), void *ctx);

/* Reads the link for up to timeout_ms, handles what came, and drives the
 * timers; configures the CC1312 first when it needs it. Call in a loop. */
void gateway_run(struct gateway *g, uint32_t timeout_ms);
/* Saves what waits for GATEWAY_SAVE_DELAY_MS now: before a restart. */
void gateway_flush(struct gateway *g);

/* Opens a pair window of `seconds`; the device that joins goes in no room.
 * False while a device joins or the device table is full. The setup page
 * and tado/gateway/pair/set call it. */
bool gateway_pair(struct gateway *g, uint16_t seconds);
void gateway_close_pair(struct gateway *g);

/* Seconds the pair window has left, 0 when none runs. */
uint32_t gateway_pair_left(struct gateway *g);

/* Rooms (setup page). A new room takes the next free zone number (numbers
 * of deleted rooms come again only after 255) and the default setpoint; it returns that number, 0 when the table is full or the
 * name is not one install_name_ok takes. Deleting a room puts its devices in
 * no room. False when there is no such room or the name is bad. */
uint8_t gateway_add_room(struct gateway *g, const char *name);
bool gateway_rename_room(struct gateway *g, uint8_t zone, const char *name);
bool gateway_delete_room(struct gateway *g, uint8_t zone);

/* Sets the room's setpoint (centi-degrees C, HA_SETPOINT_MIN..MAX), saves it
 * GATEWAY_SAVE_DELAY_MS after the last change, and writes it to the room's
 * device in its next window, which ends an overlay set on the device; the
 * device's next report confirms it. Nothing is written when the device has
 * it already. While away it is held over the away temperature until changed
 * (a manual overlay), and the home setpoint stays. False for no such room or
 * a setpoint out of range. */
bool gateway_set_setpoint(struct gateway *g, uint8_t zone, uint16_t centi);

/* Switches the room off (61e0=0, no 6200, home or away) or back on, saved
 * like a setpoint and written to its device; off ends a boost. While off a
 * setpoint is kept for when it is on, and a boost is refused. False for no
 * such room. */
bool gateway_set_off(struct gateway *g, uint8_t zone, bool off);

/* Home or away, for the whole home: each room follows its away temperature
 * in away (or is off), and an overlay running in a room is kept. */
void gateway_set_away(struct gateway *g, bool away);

/* The room's away temperature (centi-degrees C, HA_SETPOINT_MIN..MAX), or 0
 * for off in away. False for no such room or a value out of range. */
bool gateway_set_away_setpoint(struct gateway *g, uint8_t zone, uint16_t centi);

/* An open window told from outside (Home Assistant, the setup page): the
 * room holds off while it is open (session_window). False for no such room
 * or one with no device. */
bool gateway_window(struct gateway *g, uint8_t zone, enum session_window w);
/* The words for it: "open", "closed" (a window sensor) or "reset" (a person). */
bool gateway_window_word(const char *word, size_t len, enum session_window *w);

/* The room's controller gains and open-window options (install_options_ok;
 * zeroed: the defaults). They go in its zone document under a new ETag: its
 * valves take them at their next config read, within the hour, with no
 * write (a written config would home a valve's motor), and reset their
 * controller then. False for no such room or values out of bounds. */
bool gateway_set_room_options(struct gateway *g, uint8_t zone, const struct tado_zone_options *o);

/* Who edits a room's week: "none" (the setup page) or the name of what sends
 * it over MQTT (install_source_ok), like "Home Assistant"; spaces around
 * it are dropped, and "none" in any case is none. Kept in
 * flash; the page then shows the week read-only. False for no such room or
 * a bad source. */
bool gateway_set_room_source(struct gateway *g, uint8_t zone, const char *source, size_t len);

/* Whether the gateway measures the room, with a temperature sent for it
 * (gateway_room_temperature); kept in flash. False for no such room, or a
 * zone above INSTALL_MEASURED_ZONE_MAX. */
bool gateway_set_room_measured(struct gateway *g, uint8_t zone, bool by_gateway);

/* Whether the gateway owns the room on air, its devices following its
 * controller's demand (docs/PLAN.md "Virtual devices" phase B). Only for a
 * room it measures (measured off turns this off too). Every device of the
 * room gets its config written and the heat source reads its own again.
 * False for no such room, or on without measured. */
bool gateway_set_room_driven(struct gateway *g, uint8_t zone, bool driven);

/* The observers saved_observers kept, at start, after gateway_init. */
void gateway_restore_observers(struct gateway *g, const struct session_observer_saved *list, size_t n);

/* The gateway's millisecond clock (link_ops.now_ms). */
uint32_t gateway_now_ms(struct gateway *g);

/* How long a temperature sent for a room, and its device's last one, serve
 * its controller. */
#define GATEWAY_SENT_TEMP_MAX_MS   (30u * 60000u)
/* A sensor on its own topic reports when its value changes, so it may be
 * silent for an hour; its "/availability" saying offline ends it sooner. */
#define GATEWAY_TOPIC_TEMP_MAX_MS  (120u * 60000u)
#define GATEWAY_DEVICE_TEMP_MAX_MS (60u * 60000u)
/* A temperature for the room in degrees C, 0-50 ("21.5"), as Home Assistant
 * sends it; "none" forgets it. It is used while GATEWAY_SENT_TEMP_MAX_MS old,
 * so the sender sends it again every few minutes. False for no such room or
 * a value that does not parse. */
bool gateway_room_temperature(struct gateway *g, uint8_t zone, const char *payload, size_t len);

/* The topic the room's temperature is read from (install_topic_ok), such as
 * Zigbee2MQTT's "zigbee2mqtt/Living room sensor", "" for none; kept in flash.
 * The MQTT side subscribes to it and its "/availability" (measure_topics_gen
 * moves). False for no such room or a bad topic. */
bool gateway_set_room_measure_topic(struct gateway *g, uint8_t zone, const char *topic);

/* The temperature sensors a scan of Zigbee2MQTT's device list found, kept
 * as their topics ("zigbee2mqtt/<name>") for the page to offer. */
void gateway_set_sensors(struct gateway *g, const struct z2m_scan *s);

/* Starts the room's boost (GATEWAY_BOOST_SETPOINT for GATEWAY_BOOST_MS), or
 * ends it. */
enum gateway_boost {
    GATEWAY_BOOST_OK,
    GATEWAY_BOOST_NO_ROOM,
    GATEWAY_BOOST_OFF,       /* the room is off: no boost */
    GATEWAY_BOOST_NO_DEVICE, /* the room has no device to write */
    GATEWAY_BOOST_NONE,      /* no boost runs to end */
};
enum gateway_boost gateway_boost(struct gateway *g, uint8_t zone, bool on);

/* After how many minutes a room whose device has not confirmed its target
 * shows as unavailable in Home Assistant (0: never, at most
 * INSTALL_STALE_MINUTES_MAX). False when out of range. */
bool gateway_set_stale_minutes(struct gateway *g, uint16_t minutes);

/* Circuit 1's flow limit: the maximum flow temperature the wall thermostat
 * passes to the boiler, whole degrees C (TADO_FLOW_LIMIT_MIN_C to _MAX_C), 0
 * for none (the boiler's own maximum). Kept in flash; the thermostat is asked
 * to read its config again, and takes it with its circuit's. False when out
 * of range. */
bool gateway_set_flow_limit(struct gateway *g, uint8_t flow_limit_c);

/* Settings from the page, any of them: all are checked, then all applied,
 * so a bad one changes nothing. A number field that did not parse is -1.
 * Returns NULL, or what was wrong. */
struct gateway_settings {
    bool has_stale_minutes, has_flow_limit, has_timezone, has_timezone_name, has_flow_curve, has_outdoor_topic;
    bool flow_curve;
    const char *outdoor_topic; /* "" none */
    long stale_minutes; /* 0-INSTALL_STALE_MINUTES_MAX */
    long flow_limit_c;  /* 0, or TADO_FLOW_LIMIT_MIN_C to _MAX_C */
    const char *timezone;
    const char *timezone_name; /* only with timezone; NULL: none */
};
const char *gateway_apply_settings(struct gateway *g, const struct gateway_settings *s);

/* The weather curve's flow limit at an outdoor temperature (centi-C) below
 * the maximum, in whole degrees, and before its rounding (centi-C). */
#define GATEWAY_OUTDOOR_MAX_MS (60u * 60u * 1000u)
#define GATEWAY_FLOW_HYSTERESIS_C 1
#define GATEWAY_FLOW_MIN_INTERVAL_MS (30u * 60u * 1000u)
int32_t gateway_flow_curve_centi(uint8_t max_c, int32_t outdoor_centi);
uint8_t gateway_flow_curve(uint8_t max_c, int32_t outdoor_centi);

/* Seconds the room's boost has left, 0 when none runs. */
uint32_t gateway_boost_left(struct gateway *g, uint8_t zone);

/* A valve's child lock: kept in flash, served when it reads it and written
 * to it on its next sample. False for no such device or one that is not a
 * valve (its serial unknown yet, or not VA). */
bool gateway_set_lock(struct gateway *g, const uint8_t eui[8], bool on);

/* Writes a valve its configuration (PUT d/config), as the bridge does to a
 * valve that joined; the valve homes its motor and calibrates on it. The
 * gateway does so when a valve is put in a room (gateway_assign); this is the
 * same by hand (the page's API): false for no such valve, one in no room, or
 * no free slot. */
bool gateway_write_config(struct gateway *g, const uint8_t eui[8]);

enum gateway_module_set {
    GATEWAY_MODULE_SET,
    GATEWAY_MODULE_NO_THERMOSTAT, /* no such device, or not a wall thermostat (RU...) */
    GATEWAY_MODULE_REFUSED,       /* an id that drives no boiler (tado_thermostat_module_ok) */
    GATEWAY_MODULE_CONFLICT,      /* current is not the id held (0: none held) */
};

/* Sets a wall thermostat's interface module id by hand (the page's API), for
 * one that lost it (a factory reset writes 0) or never reported it: kept in
 * flash, served in its d/config, and the thermostat is asked to read that
 * again; it reflashes its boiler interface with no reboot. current must name
 * the id held, 0 when none is, so that a held id is never replaced by
 * mistake. A report never replaces a held id: this is the only way to change
 * it. */
enum gateway_module_set gateway_set_module(struct gateway *g, const uint8_t eui[8], uint16_t module,
                                           uint16_t current);

/* A room's mode: Auto follows its schedule, Heat its own setpoint, Off
 * nothing; Auto and Heat switch an off room on. A change ends what overlays
 * the room (a boost, a change on the device), as switching off does. False
 * for no such room. */
bool gateway_set_auto(struct gateway *g, uint8_t zone, bool auto_mode);

/* A room's schedule (schedule.h): kept in flash and run at once if the room
 * is in Auto. False for no such room or an invalid schedule. */
bool gateway_set_schedule(struct gateway *g, uint8_t zone, const struct schedule *s);

/* The home's time zone as a POSIX TZ string ("CET-1CEST,M3.5.0,M10.5.0/3"),
 * "" for UTC, and the name of the zone it was picked as ("Europe/Amsterdam",
 * NULL or "" for none: the page then shows the rule); kept in flash. False
 * for either too long or holding a character that would need escaping. */
bool gateway_set_timezone(struct gateway *g, const char *tz, const char *name);

/* Restarts a device (d/reboot): it joins again with its key, reads its
 * config and documents afresh (by hand, the page's API). False for no such
 * device or no free slot. */
bool gateway_reboot(struct gateway *g, const uint8_t eui[8]);

/* Puts a joined device in a room (zone 0: none), with up to
 * SESSION_MAX_MEMBERS per room: the one that measures it best owns it (the
 * wall thermostat, a sensor, a valve), the others follow it. False when the
 * room is full, or there is no such room or device. Valves and sensors in the
 * rooms that changed get their config written, the wall thermostat is asked
 * to read its own again; others take it at their next config read (one
 * waiting for a room asks about once a minute).
 *
 * The first wall thermostat (RU...) that joined is the heat source of the one
 * heating circuit: every room's zone names it and is bound to circuit 1, and
 * it drives the boiler on the rooms' demand (docs/PLAN.md 3.8). When that
 * changes, every valve and sensor in a room gets its config written. */
bool gateway_assign(struct gateway *g, const uint8_t eui[8], uint8_t zone);

struct gateway_device *gateway_device(struct gateway *g, const uint8_t eui[8]);
/* The device that owns the room (measures and reports it), NULL for none. */
struct gateway_device *gateway_owner(struct gateway *g, uint8_t zone);
struct gateway_room *gateway_room(struct gateway *g, uint8_t zone);

/* An MQTT message for the gateway: tado/gateway/pair/set opens a pair window,
 * tado/home/set takes home or away, tado/zone/<n>/setpoint/set a room's
 * setpoint (degrees C), tado/zone/<n>/mode/set heat, auto or off,
 * tado/zone/<n>/preset/set boost or none, tado/zone/<n>/schedule/set its week
 * (schedule.h) and tado/device/<serial>/lock/set ON or OFF. Empty and
 * retained messages are ignored: an old command, or its clearing. */
void gateway_command(struct gateway *g, const char *topic, const char *payload, size_t len, bool retained);

/* After MQTT (re)connects: discovery and state of everything known again. */
void gateway_announce(struct gateway *g);

#endif
