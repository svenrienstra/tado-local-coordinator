#ifndef TADO_H
#define TADO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "coap.h"
#include "lowpan.h"

/* The tado resources the coordinator serves and the documents a device reads,
 * byte for byte as the Java host builds them (golden/host_vectors.txt) and,
 * where freedo builds them too, as freedo does (golden/vectors.txt).
 *
 * Builders write a whole 6LoWPAN datagram (or a document) to out and return
 * its length, or 0 when it does not fit cap. EUIs are in wire order. TLVs are
 * a 2-byte tag, a 1-byte length and a big-endian value. */

/* Role byte of a 015e record: an elected owner (bit 3) of its own zone. */
#define TADO_ROLE_OWNER  0x0d
#define TADO_ROLE_MEMBER 0x05
/* The wall thermostat as its circuit's heat source: 0x02 in a zone it is no
 * member of, 0x03 (with bit 3 as owner) in one it is (freedo
 * initialNodeTable). */
#define TADO_ROLE_HEAT_SOURCE 0x02
#define TADO_ROLE_ELECTED     0x08
/* The one heating circuit the gateway runs, as in freedo's and the bridge's
 * installations (6060=01). */
#define TADO_CIRCUIT 1
/* 6240: 0 no overlay, 1 until the next automatic change, 2 manual, 3 timer. */
#define TADO_OVERLAY_MANUAL 2
#define TADO_OVERLAY_TIMER  3
/* 64-byte blocks: a 128-byte one does not fit one frame (97 bytes of packet). */
#define TADO_MAX_SZX 2
/* The source port of the bridge's own requests to a device. */
#define TADO_BRIDGE_PORT 4005
#define TADO_ETAG_LEN 8

struct tado_zone_role {
    uint8_t role;
    uint8_t zone;
};

/* A valve's child lock (d/<serial>/lock): 0290, 1 locked, 0 not. */
size_t tado_device_lock(uint8_t *out, size_t cap, bool locked);

/* A device's d/config document in each shape, in the captured tag order
 * (freedo PROTOCOL.md "d/config write"):
 *   0143 [015d] 015c 02b3 [02b2] [021a 0149] 015e.. 0158
 * The valve shape carries 021a=0000 and 0149=00 and 0158=0200; the wall
 * thermostat's carries neither and 0158=0000 (freedo's app and watch
 * captures); ours for the sensor neither, with 0158=0200. Checked against
 * freedo's builders (golden/vectors.txt thermostat.*). */
enum tado_doc_shape { TADO_DOC_SENSOR, TADO_DOC_VALVE, TADO_DOC_THERMOSTAT };

struct tado_device_doc {
    enum tado_doc_shape shape;
    uint32_t home_id;           /* 015c, never 0 */
    uint16_t module;            /* 015d; 0 leaves it out, and a 2.05 of it erases the device's own */
    uint8_t offline_schedule;   /* 02b3 */
    bool has_utc_offset;        /* 02b2: no capture carries it; freedo sends it */
    int16_t utc_offset_min;
    const struct tado_zone_role *roles; /* 015e records, in this order */
    size_t n_roles;
};

size_t tado_device_document(uint8_t *out, size_t cap, const struct tado_device_doc *d);

/* The interface module id (015d) of a wall thermostat selects its boiler bus
 * image (freedo PROTOCOL.md "interface module", nRF52 table 0x59fb4): the
 * family it drives ("opentherm", "ebus_a", "relay", ...; "none" for 0 and 200,
 * "stub" for 202), NULL for an id no image answers. */
const char *tado_module_family(uint16_t module);

/* An id that drives a boiler, the only ids learned, served or set: a known
 * image, not 0 or 200 (no module), not 202 (the stub), not 112 (the valve's,
 * which stops the boiler interface) and not 0x7fff (which tears the
 * controller down). The id lives only in the thermostat's memory and every
 * d/config 2.05 rewrites it, so a wrong one stops the boiler. */
bool tado_thermostat_module_ok(uint16_t module);
#define TADO_VALVE_MODULE 112


/* A zone document (h/<home>/z/<n>/config), as freedo builds it and a capture
 * of the bridge's pins (freedo tado/build_zone_config.go, zone 10, 313 bytes):
 *   6020 kind, 63e0=1, 63a0 owner/z/s, [8200 valve/z/cpe for each valve
 *   member], 8400 member/z/p for each (hot water: the owner's once more),
 *   8000 /z/s for each, the circuit's heat source first when it is no member,
 *   then for heating: [6060 circuit] 6040 owner/z/p and the controller and
 *   open-window tags.
 * Members are in order, the owner first. */
struct tado_zone_member {
    uint8_t eui[8];
    bool valve;
};

/* A heating zone's controller and open-window options, as the zone document
 * carries them (freedo PROTOCOL.md "Zone document"): the valve's gains
 * (6080 Kp, 60a0 Ki, 60c0 Kd), which it takes unclamped and applies after a
 * 2.05 of the document, resetting its integrator; the open-window detection
 * (60e0) and how long a detected window holds the zone (62c0, s). Zeroed
 * means the defaults: kp and ki both 0 serve 1000, 500, 1500, window_s 0
 * serves 900. */
#define TADO_KP_DEFAULT 1000
#define TADO_KI_DEFAULT 500
#define TADO_KD_DEFAULT 1500
#define TADO_WINDOW_S_DEFAULT 900
struct tado_zone_options {
    uint16_t kp, ki, kd;
    bool window_off;   /* open-window detection off */
    uint16_t window_s;
};
static inline bool tado_zone_options_own_gains(const struct tado_zone_options *o) { return o->kp || o->ki; }
/* The options as served: the defaults filled in; and back, values equal to
 * the defaults zeroed. */
struct tado_zone_options tado_zone_options_served(const struct tado_zone_options *o);
struct tado_zone_options tado_zone_options_stored(const struct tado_zone_options *served);
static inline bool tado_zone_options_same(const struct tado_zone_options *a, const struct tado_zone_options *b)
{
    return a->kp == b->kp && a->ki == b->ki && a->kd == b->kd && a->window_off == b->window_off &&
           a->window_s == b->window_s;
}

struct tado_zone_doc {
    bool hot_water;
    /* The gateway owns the zone (a heating zone, 1-99): it is the owner
     * (63a0 <it>/z/s) and the measuring endpoint (6040 <it>/z<N>), and the
     * members follow its measure (freedo tado/build_zone_config.go). NULL:
     * members[0] owns it. */
    const uint8_t *gateway_owner;
    uint8_t zone;
    const struct tado_zone_member *members;
    size_t n_members;
    const uint8_t *heat_source; /* the circuit's heat source (the wall thermostat), NULL: no circuit */
    uint8_t circuit;
    struct tado_zone_options options;
};

size_t tado_zone_document(uint8_t *out, size_t cap, const struct tado_zone_doc *z);

/* The measure of a zone the gateway owns, as a valve owner sends it (freedo
 * ZoneMeasureBody): 4060 the zone temperature (centi-C), 40a0 the demand
 * (%, 0-100), 0135 the humidity (tenths of %; the thermostat took no measure
 * without it). */
#define TADO_MEASURE_MAX 15
size_t tado_measure_body(uint8_t *out, size_t cap, int16_t temp_centi, uint8_t demand, uint16_t humidity_deci);

/* Its Max-Age, as the captured pushes carry it: 1800 s. */
#define TADO_MEASURE_MAX_AGE_S 1800

/* The answer to a GET of the measure (z<N>, z/p): ACK 2.05 with
 * Content-Format octets and Max-Age, and Observe seq when observe (a
 * registration, freedo PROTOCOL.md "z<N>": never a plain 2.05 to it). */
size_t tado_measure_answer(uint8_t *out, size_t cap, const struct coap_msg *request,
                           const struct lowpan_datagram *from, const uint8_t *body, size_t body_len, bool observe,
                           uint32_t seq, const uint8_t coordinator[8], const uint8_t device[8]);

/* The answer to a member's GET of an owned zone's state (z/s?lid=N): ACK
 * 2.05 with the zone block and Content-Format octets, as freedo answers it
 * from its cache (servedZoneGet). */
size_t tado_octets_answer(uint8_t *out, size_t cap, const struct coap_msg *request,
                          const struct lowpan_datagram *from, const uint8_t *body, size_t body_len,
                          const uint8_t coordinator[8], const uint8_t device[8]);

/* A notification of an observed measure: NON 2.05 under the registration's
 * token, Observe seq, to the port the registration came from. */
size_t tado_measure_notify(uint8_t *out, size_t cap, const uint8_t *token, uint8_t tkl, uint32_t seq, uint16_t mid,
                           uint16_t dst_port, const uint8_t *body, size_t body_len, const uint8_t coordinator[8],
                           const uint8_t device[8]);

/* The owner's push of the measure to a member: CON PUT z/p?lid=<zone>, no
 * token, Content-Format octets and Max-Age (freedo BuildZoneMeasureCoAP). */
size_t tado_measure_push(uint8_t *out, size_t cap, uint8_t zone, const uint8_t *body, size_t body_len, uint16_t mid,
                         const uint8_t coordinator[8], const uint8_t device[8]);

/* A heating zone's state as a device reads it (GET h/<home>/z/<n>/s) and as
 * the coordinator writes it (PUT z/s?id=<n>), in the captured tag order
 * (freedo PROTOCOL.md "Setpoint write path"):
 *   6160 6180 6020 61e0 [6200] 6240 [6260] [6280] 62e0 [6440]
 * 62e0=1 while the zone holds off for an open window. */
struct tado_zone_block {
    bool away;                 /* 6160: 1 home, 2 away (the whole home) */
    bool on;                   /* 61e0; 6200 only when on */
    uint16_t setpoint;         /* 6200: what the zone follows without an overlay, centi-C */
    uint8_t overlay;           /* 6240: 0 none, TADO_OVERLAY_MANUAL, TADO_OVERLAY_TIMER */
    bool overlay_on;           /* 6260, with an overlay */
    uint16_t overlay_setpoint; /* 6280, with an overlay that is on */
    bool marker;               /* 6440=0001: the write starts or ends an overlay, or changes the target */
    bool window_open;          /* 62e0: the zone holds off for an open window */
};
size_t tado_zone_block(uint8_t *out, size_t cap, const struct tado_zone_block *b);


/* coap://[fe80:0:0:0:..]/z/ for the device; false when it does not fit cap. */
bool tado_zone_uri(char *out, size_t cap, const uint8_t device[8]);

/* What a device reports: d/<serial>/sen, z/p, h/<home>/z/<n>/act, the z/s
 * echo and h/<home>/z/<n>/overlay. Names as freedo's tag table (tado/tlv.go). */
enum tado_report_field {
    TADO_TEMPERATURE = 1u << 0,      /* 012d, calibrated, centi-C */
    TADO_TEMPERATURE_RAW = 1u << 1,  /* 012e, the sensor's own, centi-C */
    TADO_ZONE_TEMPERATURE = 1u << 2, /* 4060, the zone's measured temperature, centi-C */
    TADO_HUMIDITY = 1u << 3,         /* 0135, 0.1 % */
    TADO_BATTERY = 1u << 4,          /* 0162, mV */
    TADO_LIGHT = 1u << 5,            /* 0136, ambient light % */
    TADO_DEMAND = 1u << 6,           /* 40a0, heating demand % */
    TADO_SETPOINT = 1u << 7,         /* 6200, the zone's own (scheduled) setpoint, centi-C */
    TADO_OVERLAY = 1u << 8,          /* 6240: 0 none, 1 until auto change, 2 manual, 3 timer */
    TADO_OVERLAY_ON = 1u << 9,       /* 6260 */
    TADO_OVERLAY_SETPOINT = 1u << 10, /* 6280, centi-C */
    TADO_ON = 1u << 11,              /* 61e0: the zone's own program is on */
    TADO_FAULT = 1u << 12,           /* 01a3 of d/<serial>/err: the fault word, 0 none */
    TADO_CALIBRATION = 1u << 13,     /* 01fa (state) with 01fb (error) of d/<serial>/mnt */
    /* The wall thermostat's (freedo PROTOCOL.md "Boiler link tags", tlv.go). */
    TADO_MODULE = 1u << 14,          /* 015d (hvac/codes): its boiler interface module id */
    TADO_BOILER_CODE = 1u << 15,     /* 0460 (hvac/codes): a fault or diagnostic code */
    TADO_FLAME = 1u << 16,           /* 0457 (hvac/mon): the burner runs */
    TADO_MODULATION = 1u << 17,      /* 0452: relative modulation % */
    TADO_FLAME_CURRENT = 1u << 18,   /* 0458: 0.1 uA */
    TADO_FLOW = 1u << 19,            /* 044c: boiler flow, centi-C (its meaning on eBUS unconfirmed) */
    TADO_RETURN = 1u << 20,          /* 044d: return water, centi-C */
    TADO_OUTSIDE = 1u << 21,         /* 044f: outside, centi-C */
    TADO_CONTROL_SETPOINT = 1u << 22, /* 0450: the flow the thermostat asks for, centi-C */
    TADO_DHW_TEMPERATURE = 1u << 23, /* 045a (hvac/mon/dhw): hot water, centi-C */
    TADO_DHW_SETPOINT = 1u << 24,    /* 045b: its setpoint, centi-C */
    TADO_HEAT_ACTIVE = 1u << 25,     /* 2090 (c/<n>/act): the circuit heats */
    TADO_CIRCUIT_DEMAND = 1u << 26,  /* 4080 (c/<n>/act): its demand % */
    TADO_FLOW_LIMIT = 1u << 27,      /* 046f (hvac/config): the flow limit the boiler took, centi-C */
    /* A valve's motor counters (d/<serial>/act), meaning unconfirmed (freedo
     * PROTOCOL.md: a position or a stroke length). On our plant 0294 read
     * 1268 closed, 384 at 81 % demand, 180 at 100 %, on one valve; the
     * other read 0 closed. Published raw, to learn from their history. */
    TADO_VALVE_0265 = 1u << 28,
    TADO_VALVE_0294 = 1u << 29,
};

/* The fault word (freedo PROTOCOL.md, d/<serial>/err): flags, and in bits 11-15 the
 * state code of the valve's motor (8 not mounted, 5/7/13 low voltage, ...). */
#define TADO_FAULT_NO_NEIGHBOUR   0x02u
#define TADO_FAULT_STORE_WRITE    0x04u
#define TADO_FAULT_CONFIG_WRITE   0x08u
#define TADO_FAULT_NO_CONFIG      0x80u
#define TADO_FAULT_STACK_LOW      0x100000u
#define TADO_FAULT_IGNORED        0x200000u
#define TADO_FAULT_CODE(word)     (((word) >> 11) & 0x1fu)
/* 01fa: 0 idle (waiting to be mounted), 1 started, 2 done, 3 failed. */
enum tado_calibration { TADO_CALIB_IDLE, TADO_CALIB_STARTED, TADO_CALIB_DONE, TADO_CALIB_FAILED };

struct tado_report {
    uint32_t fields; /* enum tado_report_field bits present */
    int16_t temperature, temperature_raw, zone_temperature;
    uint16_t humidity, battery_mv;
    uint8_t light, demand;
    uint16_t setpoint, overlay_setpoint;
    uint8_t overlay;
    bool overlay_on, on;
    uint32_t fault;
    uint8_t calibration, calibration_error; /* 01fa, 01fb */
    uint16_t module;
    /* 0460 as freedo decodes it: high half ffff a diagnostic code in the low
     * half, ff00 a fault with no code, else a fault with its code in the high
     * half; a fault wins over a diagnostic in one report. */
    bool boiler_fault;
    uint16_t boiler_code;  /* 0: none known */
    bool flame, heat_active;
    uint8_t modulation, circuit_demand;
    uint16_t flame_current;
    int16_t flow, return_water, outside, control_setpoint, dhw_temperature, dhw_setpoint, flow_limit;
    uint16_t valve_0265, valve_0294;
};

/* Decodes the known tags of a report body; others are skipped. False for a
 * malformed body. */
bool tado_report_decode(const uint8_t *body, size_t len, struct tado_report *r);

/* The document's ETag: FNV-1a 64, big-endian. The device only compares it. */
void tado_etag(const uint8_t *doc, size_t len, uint8_t out[TADO_ETAG_LEN]);
/* The same hash carried on over more bytes: an ETag that also moves with
 * what a document depends on but does not carry. */
void tado_etag_extend(uint8_t tag[TADO_ETAG_LEN], const uint8_t *more, size_t len);

/* The answer to a GET of doc: 2.03 with the ETag when the request holds it for
 * block 0, else 2.05 with the ETag and the block asked for, at most 64 bytes.
 * NUM counts 64-byte blocks whatever size the device asks in, as the sensor
 * numbers them. etag: the document's, NULL for tado_etag of doc. */
size_t tado_block_answer(uint8_t *out, size_t cap, const struct coap_msg *request, const uint8_t *doc,
                         size_t doc_len, const uint8_t *etag, const struct lowpan_datagram *from,
                         const uint8_t coordinator[8], const uint8_t device[8]);

/* A heating circuit's config (h/<home>/c/<n>/config): its flow limit, tag
 * 2040, u16 centi-C of whole degrees (the thermostat drops the fraction); the
 * thermostat passes it to the boiler as the maximum flow temperature (freedo
 * PROTOCOL.md "Flow limit"). */
#define TADO_FLOW_LIMIT_MIN_C 30
#define TADO_FLOW_LIMIT_MAX_C 75
size_t tado_circuit_document(uint8_t *out, size_t cap, uint8_t flow_limit_c);

/* A week as a device reads it for its own program (h/<home>/z/<N>/sched,
 * freedo PROTOCOL.md "Weekly schedule"): nanopb, a Schedule of DayPrograms
 * (field 2), each its days (field 1, bit 0 Monday) and its entries (field
 * 2): the minute of the day (1), centi-degrees (2) and on (3, copied to 61e0).
 * An entry not on carries 5 C, the device's fallback. Each program's entries
 * from minute 0, increasing; the programs' days together the week, none
 * twice. 0 when it does not fit, or a program is over 255 bytes. */
#define TADO_WEEK_OFF_SETPOINT 500
struct tado_week_entry {
    uint16_t minute;
    uint16_t setpoint; /* centi-degrees C, when on */
    bool on;
};
struct tado_week_program {
    uint8_t days;
    uint8_t n;
    const struct tado_week_entry *entries;
};
size_t tado_week_document(uint8_t *out, size_t cap, const struct tado_week_program *programs, size_t n);

/* The d/pair CON POST that hands a joiner the network key, sent under the
 * pairing key; session is the single-use value of option 2048. */
size_t tado_pair_request(uint8_t *out, size_t cap, const uint8_t key[16], uint16_t mid, const uint8_t session[8],
                         const uint8_t coordinator[8], const uint8_t joiner[8]);

/* The 2.05 to auth/token: session id (4..8 bytes) and a 1440 min lifetime. */
size_t tado_auth_token_answer(uint8_t *out, size_t cap, const struct coap_msg *request, const uint8_t *session_id,
                              size_t session_len, const struct lowpan_datagram *from,
                              const uint8_t coordinator[8], const uint8_t device[8]);

/* The 2.05 to time: protobuf field 1 fixed32 = Unix seconds. */
size_t tado_time_answer(uint8_t *out, size_t cap, const struct coap_msg *request, uint32_t unix_seconds,
                        const struct lowpan_datagram *from, const uint8_t coordinator[8], const uint8_t device[8]);

/* Router Advertisement to ff02::1 as the bridge sends it. */
size_t tado_router_advert(uint8_t *out, size_t cap, const uint8_t coordinator[8], const uint8_t gateway_v4[4],
                          const uint8_t dns_v4[4]);

/* The empty ACK (0.00) that confirms a CON response, echoing its MID. */
size_t tado_empty_ack(uint8_t *out, size_t cap, const struct coap_msg *con, const struct lowpan_datagram *from,
                      const uint8_t coordinator[8], const uint8_t device[8]);

/* The bridge's default answer to a PUT or POST: a piggybacked 2.04. */
size_t tado_changed_answer(uint8_t *out, size_t cap, const struct coap_msg *request,
                           const struct lowpan_datagram *from, const uint8_t coordinator[8], const uint8_t device[8]);

/* 2.03 with no body, echoing the request's ETag and Block2 if it has them:
 * freedo's validAnswer, to a schedule read when it holds none for the device
 * and to a wall thermostat's d/config while no interface module id is held. */
size_t tado_valid_answer(uint8_t *out, size_t cap, const struct coap_msg *request,
                         const struct lowpan_datagram *from, const uint8_t coordinator[8], const uint8_t device[8]);

/* The wall thermostat's re-read trigger (freedo BuildConfigRereadCoAP): an
 * empty CON PUT d/config from port 4005, Uri-Port ffff, Content-Format 42. The
 * thermostat ignores a d/config payload and GETs its config at once. */
size_t tado_config_reread(uint8_t *out, size_t cap, uint16_t mid, const uint8_t coordinator[8],
                          const uint8_t device[8]);

/* Its answer to a device overlay or an open-window report (PUT or DELETE of
 * h/<home>/z/<n>/overlay or /ow): a piggybacked 2.05 with no body, as
 * captured (freedo PROTOCOL.md, tado/emu.go). */
size_t tado_content_answer(uint8_t *out, size_t cap, const struct coap_msg *request,
                           const struct lowpan_datagram *from, const uint8_t coordinator[8], const uint8_t device[8]);

/* CON PUT d/lock from port 4005, Uri-Port ffff, Content-Format 42: a valve's
 * child lock (tado_device_lock), as freedo's BuildChildLockCoAP. */
size_t tado_lock_write(uint8_t *out, size_t cap, bool locked, uint16_t mid, const uint8_t coordinator[8],
                       const uint8_t device[8]);

/* CON PUT d/config from port 4005, Uri-Port ffff, Content-Format 42: doc
 * (tado_device_document) closed by 015a, its 8-byte ETag, as freedo's
 * BuildConfigWriteCoAP sends a valve's document. 0 when it does not fit cap. */
size_t tado_config_write(uint8_t *out, size_t cap, const uint8_t *doc, size_t doc_len, uint16_t mid,
                         const uint8_t coordinator[8], const uint8_t device[8]);

/* The offline schedule trigger, as freedo's BuildSchedFetchCoAP: an empty CON
 * POST d/sched, Uri-Port ffff. A device with 02b3 = 1 reads its week
 * (h/<home>/z/<N>/sched) again at its next report; it answers 2.05. */
size_t tado_sched_fetch(uint8_t *out, size_t cap, uint16_t mid, const uint8_t coordinator[8],
                        const uint8_t device[8]);

/* CON POST d/reboot?id=<zone> from port 4005, Uri-Port ffff, no payload, as
 * freedo's BuildRebootCoAP: the device resets about 5 s later and joins
 * again with its stored key (freedo PROTOCOL.md). */
size_t tado_reboot_request(uint8_t *out, size_t cap, uint8_t zone, uint16_t mid, const uint8_t coordinator[8],
                           const uint8_t device[8]);

/* CON PUT z/s?id=<zone> from port 4005, Uri-Port ffff, Content-Format 42. */
size_t tado_zone_state_write(uint8_t *out, size_t cap, uint8_t zone, const uint8_t *state, size_t state_len,
                             uint16_t mid, const uint8_t coordinator[8], const uint8_t device[8]);

#endif
