#ifndef SESSION_H
#define SESSION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "link.h"
#include "mac.h"
#include "reasm.h"
#include "tado.h"

/* The coordinator logic of the gateway, ported from the Java host's
 * JoinSession (host/.../join/JoinSession.java), which is its spec.
 *
 * It always serves the installation: Router Advertisements, each device's
 * configuration and zone documents, the zone state with any overlay set on a
 * device, and the write that ends that overlay. A pair window opens on top of
 * that on command: Router Advertisements then go under both keys, and the
 * joiner gets d/pair with the network key (docs/JOIN.md).
 *
 * Time comes in as now_ms, a free-running millisecond clock; everything else
 * goes through session_ops. Not thread-safe: feed events and ticks from one
 * task. */

/* RFC 4861 MIN_DELAY_BETWEEN_RAS, which the commercial bridge follows. */
#define SESSION_RA_MIN_GAP_MS        3000u
/* Unsolicited Router Advertisements every 200-600 s, as the bridge's. A device
 * that hears none for about 20 minutes stops reporting and only solicits. */
#define SESSION_RA_INTERVAL_MIN_MS   200000u
#define SESSION_RA_INTERVAL_MAX_MS   600000u
/* How long to wait for the 2.04 after d/pair left the radio before trying again. */
#define SESSION_PAIR_ANSWER_TIMEOUT_MS 6000u
#define SESSION_PAIR_ATTEMPTS        4
/* The host link may lose a TX_DONE. A frame still unreported after this long
 * (two 1 s trains plus queueing) is taken as having left the radio. */
#define SESSION_TX_DONE_TIMEOUT_MS   5000u
/* How long an answer is kept for a repeated request (same device and MID). */
#define SESSION_ANSWER_LIFETIME_MS   60000u
/* How long a write to a device waits for its ACK before going again. */
#define SESSION_WRITE_TIMEOUT_MS     10000u
/* RFC 7252 MAX_RETRANSMIT: the first write and up to four repeats. */
#define SESSION_WRITE_ATTEMPTS       5
/* An hour, as the tado app offers for a manual change. */
#define SESSION_DEFAULT_OVERLAY_MS   3600000u
#define SESSION_DEFAULT_SETPOINT     1800 /* centi-degrees C */
/* An open window a member detected holds the zone for its window time
 * (62c0) and 5 s more, as the bridge wrote 62e0=0 905 s after 62e0=1 (freedo
 * PROTOCOL.md "z/ow"); one told from outside (Home Assistant) until it is
 * closed, or at most this long, so a lost close cannot leave a room cold. */
#define SESSION_WINDOW_GRACE_MS      5000u
#define SESSION_WINDOW_OUTSIDE_MAX_MS (2u * 3600000u)

#define SESSION_MAX_ZONES   8
#define SESSION_MAX_MEMBERS 4 /* devices in one zone, its owner first */
#define SESSION_MAX_ANSWERS 16
/* Zone-plane datagrams waiting to be forwarded to a peer, and how many may be
 * on the CC1312 at once: its queue holds 4, shared with every other frame. */
#define SESSION_MAX_HOPS 8
#define SESSION_HOPS_IN_FLIGHT 2
/* A hop not sent by then is dropped: zone state is a running value. */
#define SESSION_HOP_LIFETIME_MS 30000u
/* Of one owned zone's measure: each member observes it (seen on air), and
 * the heat source. */
#define SESSION_MAX_OBSERVERS (SESSION_MAX_MEMBERS + 1)
#define SESSION_NOTIFY_EVERY_MS (10u * 60u * 1000u) /* an unchanged measure, notified again */
#define SESSION_MAX_DEVICE_WRITES 4 /* lock, config and reboot requests to devices at once */
#define SESSION_MAX_PACKET  MAC_UNICAST_MAX_PACKET /* what one unicast frame carries */
/* The zone document is the largest: about 230 bytes with one member and
 * about 150 more per valve member (its z/cpe, z/p and z/s URIs). */
#define SESSION_MAX_DOCUMENT 1024 /* a zone's config (about 740 bytes at most) or a week (the app checks it fits) */

enum session_pair_state {
    SESSION_PAIR_IDLE,        /* no pair window */
    SESSION_PAIR_WAITING,     /* window open, no joiner yet or d/pair not sent */
    SESSION_PAIR_PAIRING,     /* d/pair sent, waiting for its 2.04 */
    SESSION_PAIR_JOINED,      /* the joiner answered 2.04 under our network key */
    SESSION_PAIR_FAILED,
};

struct session_program {
    bool away; /* the whole home is away */
    bool on;
    uint16_t setpoint; /* centi-degrees C, when on */
};

struct session_ops {
    void *ctx;
    /* Queues a frame and returns the CC1312's handle for it (0-255), or a
     * negative value when it was refused. It must not return before the
     * CC1312 answered: over the UART that means sending the TX through hlc,
     * feeding received bytes until its reply, and queueing the events that
     * come meanwhile for after the call; an HL_BUSY answer (queue full) is
     * retried there, every 100 ms for up to 8 s. The session calls it twice in
     * a row for a pair-window Router Advertisement. */
    int (*tx)(void *ctx, const struct link_tx *tx);
    /* A progress line, without a newline. */
    void (*log)(void *ctx, const char *line);
    void (*rng)(void *ctx, uint8_t *out, size_t n);
    /* Wall-clock Unix seconds, for the devices' time requests; 0 while the
     * clock is not set, and the request goes unanswered (the device asks
     * again) rather than setting it to 1970. */
    uint32_t (*unix_time)(void *ctx);
    /* What the zone follows without an overlay, kept by the caller (the one
     * place it is set and saved): at home its setpoint, in away its away
     * temperature, or off. */
    void (*program)(void *ctx, uint8_t zone, struct session_program *out);
    /* Optional. The interface module id (015d) the wall thermostat reported,
     * 0 for none: served in its d/config when tado_thermostat_module_ok. */
    uint16_t (*module)(void *ctx, const uint8_t device[8]);
    /* Optional. The zone's week as the devices read it for their offline
     * program (h/<home>/z/<N>/sched), 0 for none: a device then keeps the
     * one it holds. Every device's d/config turns the program on (02b3 = 1):
     * after 25 minutes without answers it runs that week on its own. */
    size_t (*schedule)(void *ctx, uint8_t zone, uint8_t *out, size_t cap);
    /* Optional. The zone's controller and open-window options, served in its
     * document (a change moves its ETag: a valve takes it at its next config
     * read, within the hour, with no write); NULL: the defaults. */
    void (*zone_options)(void *ctx, uint8_t zone, struct tado_zone_options *out);
    /* Optional. Whether the device's child lock is on; NULL: never. */
    bool (*locked)(void *ctx, const uint8_t device[8]);
    /* Optional. A report a device PUT or POSTed (d/<serial>/sen,
     * h/<home>/z/<n>/act, ...) that decoded, with its Uri-Path. Called before
     * its 2.04 goes out; it must not call back into the session. */
    void (*on_report)(void *ctx, const uint8_t device[8], const char *path, const struct tado_report *r);
    /* Optional. Each new CON request a device makes under our key, with its
     * code and Uri-Path, and whether the session answers it: a
     * d/<serial>/config GET from a device in no zone goes unanswered. Called
     * before the answer goes out; it must not call back into the session. */
    void (*on_request)(void *ctx, const uint8_t device[8], uint8_t code, const char *path, bool answered);
    /* Optional. The joiner answered d/pair under our network key. */
    void (*on_joined)(void *ctx, const uint8_t device[8]);
    /* Optional. The observe registrations moved (a new one, one gone, or a
     * sequence past its mark): store session_observers' list, so a restart
     * notifies under the same tokens with higher values. */
    void (*observers_moved)(void *ctx);
};

struct session_answer {
    bool used;
    uint8_t device[8];
    uint16_t mid;
    int handle;          /* -1 once the radio is done with it */
    uint32_t at_ms;      /* when it was first sent */
    uint32_t sent_ms;    /* when it last went to the radio */
    uint8_t len;
    uint8_t packet[SESSION_MAX_PACKET];
};

/* A CON write to a sleeping device, on its channel sample, repeated until it
 * ACKs. While its frame still waits on the CC1312, a newer packet is not
 * queued as well: it goes when that frame left, so a burst of changes costs
 * the device one wake-up, with the newest. */
struct session_write {
    bool writing;                   /* waiting for the device's ACK */
    uint8_t dst[8];
    uint16_t mid;
    int handle;                     /* the frame still on the CC1312, or -1 */
    bool newer;                     /* packet changed while that frame waits: send on its TX_DONE */
    uint8_t attempts;
    uint32_t sent_ms;
    uint8_t len;
    uint8_t packet[SESSION_MAX_PACKET];
};

/* An observe registration of an owned zone's measure (GET z<N> with Observe
 * 0, freedo tado/zone_owner.go): notified under its token, its sequence
 * always rising, also across a restart (the caller keeps seq_mark). */
struct session_observer {
    bool used;
    uint8_t eui[8];
    uint8_t token[8], tkl;
    uint16_t port;                 /* where its GET came from */
    uint32_t seq;                  /* the Observe value last sent */
    uint32_t seq_mark;             /* seq stays below it; stored by the caller */
    bool sent_any;
    uint8_t sent[TADO_MEASURE_MAX], sent_len;
    uint32_t sent_ms;
    bool has_sent_mid;             /* a notification under the current token went out */
    uint16_t sent_mid;             /* its MID, which a reset names */
    int handle;                    /* its notification still on the CC1312, or -1 */
};

/* What the caller keeps of a registration over a restart. */
struct session_observer_saved {
    uint8_t zone;
    uint8_t eui[8];
    uint8_t token[8], tkl;
    uint16_t port;
    uint32_t seq;
};

struct session_zone {
    bool used;
    uint8_t zone;
    struct tado_zone_member members[SESSION_MAX_MEMBERS];
    uint8_t n_members;
    /* An overlay the zone follows until it ends: a setpoint set on the owner
     * (TADO_OVERLAY_MANUAL) or a boost (TADO_OVERLAY_TIMER). */
    bool overlay;
    uint8_t overlay_kind;
    bool overlay_ours;              /* started by the session (boost, hold), not by the device */
    bool overlay_on;                /* false: the device was turned to off (6260=0) */
    uint16_t overlay_setpoint;
    /* Compared as elapsed time: any length < 2^32 ms; 0 lasts until changed. */
    uint32_t overlay_start_ms, overlay_for_ms;
    /* An open window, from each source: a member's detector (PUT z/<n>/ow,
     * until window_for_ms or its DELETE) and outside (session_window). */
    bool window_device, window_outside;
    uint32_t window_device_ms, window_for_ms, window_outside_ms;
    bool window_written;            /* the last state written to the owner had 62e0=1 */
    bool marked;                    /* the write in z->write carries 6440 */
    struct session_write write;     /* the zone state, to its owner */
    uint8_t state[64];              /* the z/s block that write carries */
    uint8_t state_len;
    /* The gateway owns the zone (session_set_zone_owned): its members follow
     * the measure it serves and pushes, and take its state writes, each. */
    bool owned;
    bool has_measure;
    uint8_t measure[TADO_MEASURE_MAX], measure_len;
    struct session_observer observers[SESSION_MAX_OBSERVERS];
    struct session_write member_writes[SESSION_MAX_MEMBERS - 1]; /* members[1..], when owned */
    int push_handle[SESSION_MAX_MEMBERS];
    uint16_t push_mid[SESSION_MAX_MEMBERS];
    uint32_t push_ms[SESSION_MAX_MEMBERS];
};

/* The zone's owner, members[0]: it measures, reports and takes the writes. */
static inline const uint8_t *session_zone_owner(const struct session_zone *z) { return z->members[0].eui; }

struct session {
    uint8_t coordinator[8];
    uint8_t network_key[16];
    struct session_ops ops;
    struct reasm reasm;

    uint32_t home_id;
    uint32_t overlay_ms;            /* 0: an overlay lasts until changed */
    bool has_heat_source;           /* the wall thermostat, heat source of circuit 1 */
    uint8_t heat_source[8];
    uint8_t flow_limit_c;           /* circuit 1's, 0 for none */
    bool has_utc_offset;            /* 02b2 in the devices' d/config */
    int16_t utc_offset_min;
    struct session_zone zones[SESSION_MAX_ZONES];
    struct session_answer answers[SESSION_MAX_ANSWERS];
    /* Zone-plane datagrams a device addressed to a peer, forwarded unchanged
     * as the bridge does (freedo emu.go relayZone, queueZoneHop): once each,
     * on the peer's sample; its author retries, not we. */
    struct session_hop {
        bool used, in_flight;
        uint8_t dst[8], origin[8];
        uint8_t type, code;
        uint16_t mid;
        uint32_t route;   /* what a newer datagram replaces it on, 0: none */
        uint32_t order;   /* sending order; an ACK or RST goes first */
        int handle;
        uint32_t queued_ms, sent_ms;
        uint8_t len;
        uint8_t packet[SESSION_MAX_PACKET];
    } hops[SESSION_MAX_HOPS];
    uint32_t hop_order;
    /* PUT d/lock, d/config and POST d/reboot and d/sched, one slot per device and kind; a slot is free
     * when it is not writing and has no frame on the CC1312. */
    struct session_device_write {
        enum session_write_kind {
            SESSION_WRITE_LOCK,
            SESSION_WRITE_CONFIG,
            SESSION_WRITE_REBOOT,
            SESSION_WRITE_SCHEDULE
        } kind;
        struct session_write w;
    } device_writes[SESSION_MAX_DEVICE_WRITES];
    uint8_t doc[SESSION_MAX_DOCUMENT]; /* the document a GET is answered from */
    uint16_t next_mid;

    int ra_handle;                  /* the last RA copy in flight, or -1 */
    uint32_t ra_sent_ms;
    bool ra_ended_once;
    uint32_t ra_ended_ms;
    uint32_t next_ra_ms;

    enum session_pair_state pair;
    bool has_joiner;
    uint8_t joiner[8];
    int pair_handle;
    uint32_t pair_sent_ms;
    uint16_t pair_mids[SESSION_PAIR_ATTEMPTS];
    int pair_attempts;
    bool pair_separate_due;   /* d/pair got an empty ACK: its 2.04 comes separately */
    bool pair_deadline_set;
    uint32_t pair_deadline_ms;
};

void session_init(struct session *s, const uint8_t coordinator[8], const uint8_t network_key[16],
                  const struct session_ops *ops, uint32_t now_ms);

/* The home of every h/<home>/... path (1..2^32-1), and how long a setpoint set
 * on a device lasts (0: until changed). */
void session_set_home(struct session *s, uint32_t home_id, uint32_t overlay_ms);

/* The wall thermostat as the heat source of the one heating circuit, NULL for
 * none (freedo PROTOCOL.md "Heat demand chain"): every zone's document then
 * binds it to circuit 1 (6060) and names the thermostat among its z/s peers,
 * the thermostat gets a role in every zone (0x02, or 0x03 with the owner bit
 * in its own), and the zones' traffic with it is forwarded. Devices take a
 * changed zone document at their next config read, or at once on a config
 * write (session_write_config). */
void session_set_heat_source(struct session *s, const uint8_t eui[8]);

/* The flow limit of circuit 1 in whole degrees C (TADO_FLOW_LIMIT_MIN_C to
 * _MAX_C), 0 for none: served as tag 2040 in its c/1/config, which the
 * thermostat passes to the boiler as the maximum flow temperature; with none
 * it gets a bare 2.05 and caps at the boiler's own maximum. The thermostat
 * reads c/1/config only after a changed d/config, so the limit moves the
 * ETag of its d/config: it takes a new one when it next reads that, or at
 * once on session_write_config. */
void session_set_flow_limit(struct session *s, uint8_t flow_limit_c);

/* The home's offset from UTC in minutes, served as 02b2 in every device's
 * d/config (left out until set): the devices run their offline week on UTC
 * plus this, and hold no DST rules of their own (freedo PROTOCOL.md). A
 * device takes a new one at its next config read (a valve hourly), the
 * thermostat at once on session_write_config. */
void session_set_utc_offset(struct session *s, int16_t minutes);


/* The zone's members, its owner first (1..SESSION_MAX_MEMBERS). The owner
 * measures, reports the zone and takes its writes, with role 0x0d in its
 * d/config; the others follow it as 0x05 (freedo PROTOCOL.md, "Heat demand
 * chain"), and the zone-plane traffic between them is forwarded. The same
 * owner keeps the zone's state (overlay, pending write); a new one starts it
 * afresh. False when the zone table is full or n is out of range. */
bool session_set_zone_members(struct session *s, uint8_t zone, const struct tado_zone_member *members, size_t n);

/* Zone writes go to the zone's owner in its next window and are repeated
 * until the device ACKs. One write per zone waits on the CC1312 at a time: a
 * newer one replaces it and goes when that frame left. Each is false when the
 * zone is not served. */

/* The zone's setpoint changed (session_ops.program has it): writes the zone
 * state, which also ends an overlay. */
bool session_write_zone(struct session *s, uint8_t zone, uint32_t now_ms);

/* The program changed under a running overlay or not (home and away, the
 * away temperature): writes the zone state, keeping an overlay. changed: the
 * zone's target moved, so a write without an overlay carries 6440. */
bool session_restate_zone(struct session *s, uint8_t zone, bool changed, uint32_t now_ms);

/* A boost: for_ms at setpoint (centi-C), then back to the program. */
bool session_boost(struct session *s, uint8_t zone, uint16_t setpoint, uint32_t for_ms, uint32_t now_ms);

/* Writes the device's child lock (session_ops.locked has it) on its next
 * sample, repeated until it ACKs: a 2.xx takes it, anything else is a refusal
 * and ends the write. False when every slot is busy with another device. */
bool session_write_lock(struct session *s, const uint8_t device[8], uint32_t now_ms);

/* Writes the device's configuration as PUT d/config: the document it reads
 * at d/<serial>/config, closed by 015a (its ETag), as the bridge writes it to
 * a valve (freedo PROTOCOL.md "d/config write"). A valve homes its motor on
 * each. shape: the device's (a valve's carries 021a, 0149 and interface
 * module 112). The wall thermostat ignores a written document: it gets the
 * empty PUT that makes it read its config at once (tado_config_reread).
 * SESSION_CONFIG_NONE when the device has no role (no document) or it does
 * not fit one frame, SESSION_CONFIG_BUSY when every slot is busy. */
enum session_config_write { SESSION_CONFIG_SENT, SESSION_CONFIG_BUSY, SESSION_CONFIG_NONE };
enum session_config_write session_write_config(struct session *s, const uint8_t device[8], enum tado_doc_shape shape,
                                               uint32_t now_ms);

/* Asks the device to read its zone's week again (POST d/sched,
 * tado_sched_fetch) on its next sample, repeated until it ACKs. False when
 * no slot is free for it (the last is kept for a lock or reboot). */
bool session_fetch_schedule(struct session *s, const uint8_t device[8], uint32_t now_ms);

/* Restarts the device: POST d/reboot?id=<zone> (tado_reboot_request) on its
 * next sample, repeated until it ACKs. It joins again with its key. False
 * when every slot is busy. */
bool session_reboot(struct session *s, const uint8_t device[8], uint8_t zone, uint32_t now_ms);

/* A manual setpoint the zone holds over its program until changed (a new
 * setpoint ends it, session_write_zone). */
bool session_hold(struct session *s, uint8_t zone, uint16_t setpoint, uint32_t now_ms);

/* An open window told from outside: SESSION_WINDOW_OPEN holds the zone off
 * until SESSION_WINDOW_CLOSED or SESSION_WINDOW_OUTSIDE_MAX_MS (an open
 * again restarts that time); SESSION_WINDOW_RESET, a person's, also ends
 * what a member detected. A change of the zone's window writes its state
 * (62e0) to its owner, keeping an overlay, with no 6440; the members take it
 * from the owner's echo. False when the zone is not served. */
enum session_window { SESSION_WINDOW_OPEN, SESSION_WINDOW_CLOSED, SESSION_WINDOW_RESET };
bool session_window(struct session *s, uint8_t zone, enum session_window w, uint32_t now_ms);


/* The zone's state as it is served and written now: its program and the
 * overlay it runs. False when the zone is not served. */
bool session_zone_block(struct session *s, uint8_t zone, uint32_t now_ms, struct tado_zone_block *out);

/* How long the zone's boost (an overlay session_boost started) still runs, in
 * ms; 0 when none runs. */
uint32_t session_boost_left_ms(struct session *s, uint8_t zone, uint32_t now_ms);

/* The zone, or NULL when it is not served. */
const struct session_zone *session_zone(const struct session *s, uint8_t zone);

/* Forgets the zone: it is no longer served. */
void session_drop_zone(struct session *s, uint8_t zone);

/* The gateway owns the zone, or no longer: true when that changed. The
 * caller then has its devices' configs written (the documents move) and the
 * heat source read its own. Off drops the measure and its observers. */
bool session_set_zone_owned(struct session *s, uint8_t zone, bool owned);

/* An owned zone's measure, once a minute: served to a GET of z<N> or z/p,
 * notified to its observers when it changed or every
 * SESSION_NOTIFY_EVERY_MS, and pushed to every member (PUT z/p?lid=N).
 * has false: none (no GET is answered, nothing pushed). */
void session_set_zone_measure(struct session *s, uint8_t zone, bool has, int16_t temp_centi, uint8_t demand,
                              uint16_t humidity_deci, uint32_t now_ms);

/* The registrations to keep over a restart, each with its mark as seq; how
 * many (at most cap). */
size_t session_observers(const struct session *s, struct session_observer_saved *out, size_t cap);

/* One kept: false when the zone is not owned or the device is in it no more. */
bool session_restore_observer(struct session *s, const struct session_observer_saved *o);

/* Opens a pair window here only: the caller opens the CC1312's own with
 * PAIR_WINDOW over the host link. */
void session_open_pair_window(struct session *s);
void session_close_pair_window(struct session *s);
enum session_pair_state session_pair_state(const struct session *s);

void session_on_event(struct session *s, const struct link_event *ev, uint32_t now_ms);

/* Call periodically (every few hundred ms) to drive retries and timers. */
void session_tick(struct session *s, uint32_t now_ms);

/* Stable per device, so a restart serves the same id: FNV-1a 64 of its EUI. */
void session_id(const uint8_t device[8], uint8_t out[8]);

#endif
