#include "session.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "bytes.h"
#include "coap.h"
#include "hexstr.h"
#include "lowpan.h"
#include "tado.h"

#define ICMP_ROUTER_SOLICITATION 133

static const uint8_t NO_IPV4[4];

/* --- small helpers ---------------------------------------------------------- */

static void say(struct session *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void say(struct session *s, const char *fmt, ...)
{
    char line[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    s->ops.log(s->ops.ctx, line);
}

static bool elapsed(uint32_t now, uint32_t stamp, uint32_t interval) { return now - stamp >= interval; }

static uint32_t rand32(struct session *s)
{
    uint8_t b[4];
    s->ops.rng(s->ops.ctx, b, sizeof b);
    return get32(b);
}

static int send(struct session *s, bool unicast, const uint8_t dst[8], uint8_t flags, const uint8_t *packet,
                size_t len)
{
    struct link_tx tx = {.flags = flags, .unicast = unicast, .packet = packet, .len = len};
    if (unicast)
        memcpy(tx.dst, dst, 8);
    int handle = s->ops.tx(s->ops.ctx, &tx);
    if (handle < 0)
        say(s, "the CC1312 refused a frame");
    return handle;
}

static void schedule_next_ra(struct session *s, uint32_t now)
{
    uint32_t spread = SESSION_RA_INTERVAL_MAX_MS - SESSION_RA_INTERVAL_MIN_MS;
    s->next_ra_ms = now + SESSION_RA_INTERVAL_MIN_MS + rand32(s) % (spread + 1);
}

static bool ra_allowed(const struct session *s, uint32_t now)
{
    return !s->ra_ended_once || elapsed(now, s->ra_ended_ms, SESSION_RA_MIN_GAP_MS);
}

static bool pair_window_open(const struct session *s)
{
    return s->pair == SESSION_PAIR_WAITING || s->pair == SESSION_PAIR_PAIRING;
}

static struct session_zone *zone_find(struct session *s, unsigned zone)
{
    for (size_t i = 0; i < SESSION_MAX_ZONES; i++)
        if (s->zones[i].used && s->zones[i].zone == zone)
            return &s->zones[i];
    return NULL;
}

/* --- setup ------------------------------------------------------------------ */

void session_init(struct session *s, const uint8_t coordinator[8], const uint8_t network_key[16],
                  const struct session_ops *ops, uint32_t now_ms)
{
    memset(s, 0, sizeof *s);
    memcpy(s->coordinator, coordinator, 8);
    memcpy(s->network_key, network_key, 16);
    s->ops = *ops;
    s->overlay_ms = SESSION_DEFAULT_OVERLAY_MS;
    s->ra_handle = s->pair_handle = -1;
    for (size_t i = 0; i < SESSION_MAX_DEVICE_WRITES; i++)
        s->device_writes[i].w.handle = -1;
    s->next_mid = (uint16_t)rand32(s);
    schedule_next_ra(s, now_ms);
}

void session_set_home(struct session *s, uint32_t home_id, uint32_t overlay_ms)
{
    s->home_id = home_id;
    s->overlay_ms = overlay_ms;
}

void session_set_heat_source(struct session *s, const uint8_t eui[8])
{
    s->has_heat_source = eui != NULL;
    if (eui)
        memcpy(s->heat_source, eui, 8);
}

void session_set_flow_limit(struct session *s, uint8_t flow_limit_c) { s->flow_limit_c = flow_limit_c; }

void session_set_utc_offset(struct session *s, int16_t minutes)
{
    s->has_utc_offset = true;
    s->utc_offset_min = minutes;
}

static bool zone_has_member(const struct session_zone *z, const uint8_t eui[8]);
static bool is_heat_source(const struct session *s, const uint8_t device[8]);

bool session_set_zone_members(struct session *s, uint8_t zone, const struct tado_zone_member *members, size_t n)
{
    if (n == 0 || n > SESSION_MAX_MEMBERS)
        return false;
    struct session_zone *z = zone_find(s, zone);
    /* A new owner starts the zone afresh; an owned zone keeps its state and
     * its observers, as the gateway stays its owner. */
    if (!z || (!z->owned && memcmp(session_zone_owner(z), members[0].eui, 8) != 0)) {
        for (size_t i = 0; !z && i < SESSION_MAX_ZONES; i++)
            if (!s->zones[i].used)
                z = &s->zones[i];
        if (!z)
            return false;
        memset(z, 0, sizeof *z);
        z->used = true;
        z->zone = zone;
        z->write.handle = -1;
        for (size_t i = 0; i < SESSION_MAX_MEMBERS; i++) {
            z->push_handle[i] = -1;
            if (i < SESSION_MAX_MEMBERS - 1)
                z->member_writes[i].handle = -1;
        }
        for (size_t i = 0; i < SESSION_MAX_OBSERVERS; i++)
            z->observers[i].handle = -1;
    }
    bool moved = z->owned && (z->n_members != n || memcmp(z->members, members, n * sizeof *members) != 0);
    memcpy(z->members, members, n * sizeof *members);
    z->n_members = (uint8_t)n;
    if (moved) {
        /* The member slots go by index: started afresh for the new members
         * (a frame on its way still ends by its handle); an observer no
         * longer in the zone goes. */
        for (size_t i = 0; i < SESSION_MAX_MEMBERS; i++) {
            z->push_handle[i] = -1;
            z->push_mid[i] = 0;
            if (i < SESSION_MAX_MEMBERS - 1)
                z->member_writes[i].writing = false;
        }
        bool dropped = false;
        for (size_t i = 0; i < SESSION_MAX_OBSERVERS; i++)
            if (z->observers[i].used && !zone_has_member(z, z->observers[i].eui) &&
                !is_heat_source(s, z->observers[i].eui)) {
                z->observers[i].used = false;
                dropped = true;
            }
        if (dropped && s->ops.observers_moved)
            s->ops.observers_moved(s->ops.ctx);
    }
    return true;
}

static bool zone_has_member(const struct session_zone *z, const uint8_t eui[8])
{
    for (size_t i = 0; i < z->n_members; i++)
        if (memcmp(z->members[i].eui, eui, 8) == 0)
            return true;
    return false;
}

const struct session_zone *session_zone(const struct session *s, uint8_t zone)
{
    return zone_find((struct session *)s, zone);
}

void session_drop_zone(struct session *s, uint8_t zone)
{
    struct session_zone *z = zone_find(s, zone);
    if (!z)
        return;
    z->used = false;
    for (size_t i = 0; z->owned && i < SESSION_MAX_OBSERVERS; i++)
        if (z->observers[i].used) {
            if (s->ops.observers_moved) /* its registrations, kept by the caller, go too */
                s->ops.observers_moved(s->ops.ctx);
            break;
        }
}

void session_open_pair_window(struct session *s)
{
    s->pair = SESSION_PAIR_WAITING;
    s->has_joiner = false;
    s->pair_attempts = 0;
    s->pair_deadline_set = false;
}

void session_close_pair_window(struct session *s)
{
    s->pair = SESSION_PAIR_IDLE;
    s->has_joiner = false;
    s->pair_deadline_set = false;
}

enum session_pair_state session_pair_state(const struct session *s) { return s->pair; }

void session_id(const uint8_t device[8], uint8_t out[8]) { tado_etag(device, 8, out); }

/* --- pairing ---------------------------------------------------------------- */

static void pair_left_radio(struct session *s, uint32_t now)
{
    s->pair_handle = -1;
    s->pair_deadline_set = true;
    s->pair_deadline_ms = now + SESSION_PAIR_ANSWER_TIMEOUT_MS;
}

static void send_pair(struct session *s, uint32_t now)
{
    uint8_t session[8], packet[SESSION_MAX_PACKET];
    s->ops.rng(s->ops.ctx, session, sizeof session);
    uint16_t mid = s->next_mid++;
    s->pair_mids[s->pair_attempts % SESSION_PAIR_ATTEMPTS] = mid;
    s->pair_separate_due = false;
    s->pair_attempts++;
    s->pair = SESSION_PAIR_PAIRING;
    size_t n = tado_pair_request(packet, sizeof packet, s->network_key, mid, session, s->coordinator, s->joiner);
    s->pair_handle = send(s, true, s->joiner, LINK_TX_PAIRING_KEY | LINK_TX_TRAIN_FULL, packet, n);
    s->pair_sent_ms = now;
    char e[17];
    say(s, "d/pair to %s (attempt %d)", eui_str(s->joiner, e), s->pair_attempts);
    if (s->pair_handle < 0)
        pair_left_radio(s, now); /* refused: no TX_DONE will come, the attempt times out instead */
}

/* A piggybacked answer (an ACK with one of our d/pair MIDs), or a separate
 * response: a CON/NON response code with d/pair's empty token. */
static bool is_pair_answer(const struct session *s, const struct coap_msg *m)
{
    if (m->type == COAP_ACK) {
        for (int i = 0; i < s->pair_attempts && i < SESSION_PAIR_ATTEMPTS; i++)
            if (s->pair_mids[i] == m->mid)
                return true;
        return false;
    }
    return m->code >> 5 >= 2 && m->tkl == 0 && (m->type == COAP_CON || m->type == COAP_NON);
}

static void pair_joined(struct session *s, const uint8_t src[8], const char *proof)
{
    char e[17];
    say(s, "%s under our network key: %s JOINED", proof, eui_str(src, e));
    s->pair_deadline_set = false;
    s->pair = SESSION_PAIR_JOINED;
    if (s->ops.on_joined)
        s->ops.on_joined(s->ops.ctx, src);
}

static void on_pair_answer(struct session *s, bool pairing_key, const struct coap_msg *m, const uint8_t src[8])
{
    s->pair_deadline_set = false;
    if (pairing_key) {
        say(s, "d/pair answered under the pairing key: device did not adopt our key");
        s->pair = SESSION_PAIR_FAILED;
    } else if (m->code == COAP_CODE(2, 4)) {
        pair_joined(s, src, "2.04");
    } else {
        say(s, "d/pair answered %u.%02u", m->code >> 5, m->code & 0x1f);
        s->pair = SESSION_PAIR_FAILED;
    }
}

/* --- Router Advertisements ----------------------------------------------- */

static void ra_ended(struct session *s, uint32_t now);

/* During a pair window every RA goes twice: network key with Frame Pending,
 * then the pairing key. */
static void send_router_advert(struct session *s, uint32_t now)
{
    uint8_t ra[MAC_BROADCAST_MAX_PACKET];
    size_t n = tado_router_advert(ra, sizeof ra, s->coordinator, NO_IPV4, NO_IPV4);
    schedule_next_ra(s, now);
    if (!pair_window_open(s)) {
        s->ra_handle = send(s, false, NULL, LINK_TX_TRAIN_FULL, ra, n);
        say(s, "router advertisement sent");
    } else {
        send(s, false, NULL, LINK_TX_FRAME_PENDING | LINK_TX_TRAIN_FULL, ra, n);
        s->ra_handle = send(s, false, NULL, LINK_TX_PAIRING_KEY | LINK_TX_TRAIN_FULL, ra, n);
        say(s, "router advertisement sent (network + pairing key)");
    }
    s->ra_sent_ms = now;
    if (s->ra_handle < 0)
        ra_ended(s, now); /* refused: no TX_DONE will come; d/pair and the 3 s gap go on from now */
}

static void ra_ended(struct session *s, uint32_t now)
{
    s->ra_handle = -1;
    s->ra_ended_once = true;
    s->ra_ended_ms = now;
    if (s->pair == SESSION_PAIR_WAITING && s->has_joiner)
        send_pair(s, now); /* as the bridge does: d/pair follows the advertisement for the joiner */
}

static void on_router_solicitation(struct session *s, const struct link_event *ev, uint32_t now)
{
    char e[17];
    say(s, "router solicitation from %s%s", eui_str(ev->rx.src, e), ev->rx.pairing_key ? " (pairing key)" : "");
    if (ev->rx.pairing_key && s->pair == SESSION_PAIR_WAITING && !s->has_joiner) {
        memcpy(s->joiner, ev->rx.src, 8);
        s->has_joiner = true;
    }
    /* One in flight answers this solicitation too; within 3 s of the last, RFC 4861 sends none. */
    if (s->ra_handle < 0 && ra_allowed(s, now))
        send_router_advert(s, now);
    else if (s->ra_handle < 0 && s->pair == SESSION_PAIR_WAITING && s->has_joiner)
        send_pair(s, now); /* the advertisement that just ended reached the joiner too */
}

/* --- answers and documents ------------------------------------------------- */

static struct session_answer *answer_find(struct session *s, const uint8_t device[8], uint16_t mid)
{
    for (size_t i = 0; i < SESSION_MAX_ANSWERS; i++) {
        struct session_answer *a = &s->answers[i];
        if (a->used && a->mid == mid && memcmp(a->device, device, 8) == 0)
            return a;
    }
    return NULL;
}

/* The slot the next answer is built in: a free one, else the oldest. */
static struct session_answer *answer_slot(struct session *s, uint32_t now)
{
    struct session_answer *oldest = &s->answers[0];
    for (size_t i = 0; i < SESSION_MAX_ANSWERS; i++) {
        struct session_answer *x = &s->answers[i];
        if (!x->used)
            return x;
        if (now - x->at_ms > now - oldest->at_ms)
            oldest = x;
    }
    return oldest;
}

/* Sends the answer built in a->packet on the device's sample and keeps it for
 * the request's repeats. */
static void answer(struct session *s, struct session_answer *a, const uint8_t device[8], uint16_t mid, size_t len,
                   uint32_t now)
{
    if (len == 0) {
        a->used = false;
        say(s, "answer to MID %04x does not fit one frame: not sent", mid);
        return;
    }
    a->used = true;
    a->mid = mid;
    a->at_ms = a->sent_ms = now;
    a->len = (uint8_t)len;
    memcpy(a->device, device, 8);
    a->handle = send(s, true, device, LINK_TX_TRAIN_ANCHORED, a->packet, len);
}

/* The Uri-Path segments of a request; n is 0 for a path of more than 5. */
struct path {
    size_t n;
    const struct coap_option *seg[5];
};

static struct path path_of(const struct coap_msg *m)
{
    struct path p = {0};
    for (size_t i = 0; i < m->n_options; i++) {
        if (m->options[i].number != COAP_OPT_URI_PATH)
            continue;
        if (p.n == 5)
            return (struct path){0};
        p.seg[p.n++] = &m->options[i];
    }
    return p;
}

static bool seg_is(const struct coap_option *o, const char *text)
{
    return o->len == strlen(text) && memcmp(o->value, text, o->len) == 0;
}

/* The decimal value of a segment of 1..10 digits, or -1. */
static int64_t seg_number(const struct coap_option *o)
{
    if (o->len < 1 || o->len > 10)
        return -1;
    int64_t v = 0;
    for (size_t i = 0; i < o->len; i++) {
        if (o->value[i] < '0' || o->value[i] > '9')
            return -1;
        v = v * 10 + (o->value[i] - '0');
    }
    return v;
}

/* h/<our home>/z/<n>/<leaf>: the configured zone, with its leaf; NULL else. */
static struct session_zone *zone_path(struct session *s, const struct path *p, const struct coap_option **leaf)
{
    if (p->n != 5 || !seg_is(p->seg[0], "h") || !seg_is(p->seg[2], "z") || seg_number(p->seg[1]) != s->home_id)
        return NULL;
    int64_t zone = seg_number(p->seg[3]);
    *leaf = p->seg[4];
    return zone >= 0 && zone <= 0xff ? zone_find(s, (unsigned)zone) : NULL;
}

static bool overlay_over(const struct session_zone *z, uint32_t now)
{
    return z->overlay_for_ms != 0 && elapsed(now, z->overlay_start_ms, z->overlay_for_ms);
}

static bool overlay_running(const struct session_zone *z, uint32_t now) { return z->overlay && !overlay_over(z, now); }

static void start_overlay(struct session_zone *z, uint8_t kind, bool ours, bool on, uint16_t setpoint, uint32_t now,
                          uint32_t for_ms)
{
    z->overlay = true;
    z->overlay_kind = kind;
    z->overlay_ours = ours;
    z->overlay_on = on;
    z->overlay_setpoint = setpoint;
    z->overlay_start_ms = now;
    z->overlay_for_ms = for_ms;
}

/* The zone's options as the caller keeps them; zeroed (the defaults) without. */
static struct tado_zone_options zone_options(struct session *s, uint8_t zone)
{
    struct tado_zone_options o = {0};
    if (s->ops.zone_options)
        s->ops.zone_options(s->ops.ctx, zone, &o);
    return o;
}

static bool window_open(const struct session_zone *z, uint32_t now)
{
    return (z->window_device && !elapsed(now, z->window_device_ms, z->window_for_ms)) ||
           (z->window_outside && !elapsed(now, z->window_outside_ms, SESSION_WINDOW_OUTSIDE_MAX_MS));
}

/* The zone's state: its program, the overlay it runs and its window. */
static struct tado_zone_block block_of(struct session *s, const struct session_zone *z, uint32_t now)
{
    struct session_program p;
    s->ops.program(s->ops.ctx, z->zone, &p);
    struct tado_zone_block b = {.away = p.away, .on = p.on, .setpoint = p.setpoint,
                                .window_open = window_open(z, now)};
    if (overlay_running(z, now)) {
        b.overlay = z->overlay_kind;
        b.overlay_on = z->overlay_on;
        b.overlay_setpoint = z->overlay_setpoint;
    }
    return b;
}

/* Builds in s->doc the configuration (d/<serial>/config), zone document
 * (h/<home>/z/<n>/config) or zone state (h/<home>/z/<n>/s) for a device of the
 * installation; returns its length, 0 for anything else. */
static size_t device_document(struct session *s, const uint8_t device[8], enum tado_doc_shape shape);

/* The shape of the document a device gets, from its serial: a valve (VA...),
 * the wall thermostat (RU...), else the sensor's. */
static enum tado_doc_shape shape_of(const struct coap_option *serial)
{
    if (serial->len >= 2 && memcmp(serial->value, "VA", 2) == 0)
        return TADO_DOC_VALVE;
    if (serial->len >= 2 && memcmp(serial->value, "RU", 2) == 0)
        return TADO_DOC_THERMOSTAT;
    return TADO_DOC_SENSOR;
}

/* The wall thermostat's interface module id when it drives a boiler, else 0. */
static uint16_t thermostat_module(struct session *s, const uint8_t device[8])
{
    uint16_t module = s->ops.module ? s->ops.module(s->ops.ctx, device) : 0;
    return tado_thermostat_module_ok(module) ? module : 0;
}

/* A wall thermostat's first d/config block that it asks for with an ETag,
 * while we hold no id for it: answered 2.03, so it keeps its own. Every 2.05
 * erases its config store, the id with it, before it takes the body's tags,
 * and only d/config ever writes the id back (freedo PROTOCOL.md "interface
 * module", RU02 firmware): a 2.05 without 015d would leave it driving no
 * boiler. The 2.03 opens its report gate too, and its hvac/codes then tells
 * us the id. Without an ETag it holds no store to keep, and gets the 2.05. */
static bool keeps_its_config(struct session *s, const uint8_t device[8], const struct coap_msg *m,
                             const struct path *p)
{
    if (m->code != COAP_GET || p->n != 3 || !seg_is(p->seg[0], "d") || !seg_is(p->seg[2], "config") ||
        shape_of(p->seg[1]) != TADO_DOC_THERMOSTAT || !coap_find(m, COAP_OPT_ETAG))
        return false;
    const struct coap_option *b2 = coap_find(m, COAP_OPT_BLOCK2);
    return (b2 ? coap_uint(b2) >> 4 : 0) == 0 && !thermostat_module(s, device);
}

/* A wall thermostat's d/config ETag also moves with circuit 1's flow limit,
 * which it reads (c/1/config) only after a changed d/config (freedo
 * flowETagInput): the document's hash carried on over the circuit's. */
static void thermostat_etag(struct session *s, size_t doc_len, uint8_t tag[TADO_ETAG_LEN])
{
    tado_etag(s->doc, doc_len, tag);
    uint8_t circuit[8];
    size_t n = s->flow_limit_c ? tado_circuit_document(circuit, sizeof circuit, s->flow_limit_c) : 0;
    tado_etag_extend(tag, circuit, n);
    /* And with each owned zone: its measuring endpoint moved, which the
     * thermostat observes, and it reloads its observe slots only on a 2.05
     * of d/config (freedo PROTOCOL.md "z<N>"). Nothing owned: as before. */
    uint8_t owned[SESSION_MAX_ZONES];
    size_t k = 0;
    for (size_t i = 0; i < SESSION_MAX_ZONES; i++)
        if (s->zones[i].used && s->zones[i].owned)
            owned[k++] = s->zones[i].zone;
    if (k)
        tado_etag_extend(tag, owned, k);
}

/* *etag: set when the document's ETag is not the hash of the document alone. */
static size_t document_for(struct session *s, const uint8_t device[8], const struct path *p, uint32_t now,
                           uint8_t etag[TADO_ETAG_LEN], bool *has_etag)
{
    *has_etag = false;
    if (p->n == 3 && seg_is(p->seg[0], "d") && seg_is(p->seg[2], "config")) {
        enum tado_doc_shape shape = shape_of(p->seg[1]);
        size_t n = device_document(s, device, shape);
        if (n && shape == TADO_DOC_THERMOSTAT) {
            thermostat_etag(s, n, etag);
            *has_etag = true;
        }
        return n;
    }
    if (p->n == 5 && seg_is(p->seg[0], "h") && seg_number(p->seg[1]) == s->home_id && seg_is(p->seg[2], "c") &&
        seg_number(p->seg[3]) == TADO_CIRCUIT && seg_is(p->seg[4], "config") && s->flow_limit_c)
        return tado_circuit_document(s->doc, sizeof s->doc, s->flow_limit_c);
    /* A valve reads its child lock after its config (freedo PROTOCOL.md). */
    if (p->n == 3 && seg_is(p->seg[0], "d") && seg_is(p->seg[2], "lock"))
        return tado_device_lock(s->doc, sizeof s->doc, s->ops.locked && s->ops.locked(s->ops.ctx, device));
    const struct coap_option *leaf;
    struct session_zone *z = zone_path(s, p, &leaf);
    if (z && seg_is(leaf, "config")) {
        struct tado_zone_doc doc = {.gateway_owner = z->owned ? s->coordinator : NULL, .zone = z->zone,
                                    .members = z->members, .n_members = z->n_members,
                                    .heat_source = s->has_heat_source ? s->heat_source : NULL,
                                    .circuit = TADO_CIRCUIT, .options = zone_options(s, z->zone)};
        return tado_zone_document(s->doc, sizeof s->doc, &doc);
    }
    if (z && seg_is(leaf, "s")) {
        struct tado_zone_block b = block_of(s, z, now);
        return tado_zone_block(s->doc, sizeof s->doc, &b);
    }
    /* The week, of the zone named or of the device's own. */
    if (p->n == 3 && seg_is(p->seg[0], "d") && seg_is(p->seg[2], "sched"))
        for (size_t i = 0; !z && i < SESSION_MAX_ZONES; i++)
            if (s->zones[i].used && zone_has_member(&s->zones[i], device))
                z = &s->zones[i], leaf = p->seg[2];
    if (z && seg_is(leaf, "sched") && s->ops.schedule)
        return s->ops.schedule(s->ops.ctx, z->zone, s->doc, sizeof s->doc);
    return 0;
}

/* h/<home>/z/<n>/<leaf> of any home and zone: how the bridge picks its answer
 * (freedo's normalizeResource). */
static bool zone_leaf_is(const struct path *p, const char *leaf)
{
    return p->n == 5 && seg_is(p->seg[0], "h") && seg_is(p->seg[2], "z") && seg_is(p->seg[4], leaf);
}

/* Every state write of the zone stops: a device's word is newer. */
static void zone_writes_stop(struct session_zone *z)
{
    z->write.writing = false;
    for (size_t i = 0; i < SESSION_MAX_MEMBERS - 1; i++)
        z->member_writes[i].writing = false;
}

/* A member ended the overlay set on it: the device's word is newer than ours. */
static void device_ended_overlay(struct session *s, struct session_zone *z)
{
    z->overlay = false;
    zone_writes_stop(z);
    say(s, "zone %u: the device ended its overlay", z->zone);
}

/* DELETE h/<home>/z/<n>/overlay from a member: it ended the overlay set on
 * it (6240 went to 0 on the device). */
static void on_device_overlay_end(struct session *s, const uint8_t device[8], const struct path *p)
{
    const struct coap_option *leaf;
    struct session_zone *z = zone_path(s, p, &leaf);
    if (z && zone_has_member(z, device) && z->overlay)
        device_ended_overlay(s, z);
}

/* PUT h/<home>/z/<n>/overlay from a member: a setpoint set on the device
 * (6240 manual, 6280 the setpoint), or 6240=0 when the device ended it. It
 * carries no end: the zone keeps it for the installation's overlay time. */
static void on_device_overlay(struct session *s, const uint8_t device[8], const struct coap_msg *m,
                              const struct path *p, uint32_t now)
{
    const struct coap_option *leaf;
    struct session_zone *z = zone_path(s, p, &leaf);
    if (p->n != 5 || !seg_is(p->seg[4], "overlay"))
        return;
    char e[17];
    /* Any member's wheel sets the zone's overlay (freedo: a valve's manual
     * change is the zone's, relayed to the other members). */
    if (!z || !seg_is(leaf, "overlay") || !zone_has_member(z, device)) {
        say(s, "overlay on %s from %s, which is not in it: ignored", z ? "a zone" : "a zone we do not serve",
            eui_str(device, e));
        return;
    }
    unsigned zone = z->zone;
    struct tado_report r;
    if (!tado_report_decode(m->payload, m->payload_len, &r)) {
        say(s, "overlay on zone %u: malformed TLVs", zone);
        return;
    }
    zone_writes_stop(z); /* the device's word is newer than ours */
    if ((r.fields & TADO_OVERLAY) && r.overlay == 0) {
        device_ended_overlay(s, z);
    } else if ((r.fields & TADO_OVERLAY_SETPOINT) || ((r.fields & TADO_OVERLAY_ON) && !r.overlay_on)) {
        /* Turned to off on the device: 6260=0, with or without a 6280 (freedo
         * PROTOCOL.md "A room off overlay"; our valve sent its last 6280). */
        bool on = !(r.fields & TADO_OVERLAY_ON) || r.overlay_on;
        uint32_t c = r.overlay_setpoint;
        /* As the device reports it (a manual change is 2); its end is ours. */
        start_overlay(z, (r.fields & TADO_OVERLAY) && r.overlay >= 1 && r.overlay <= 3 ? r.overlay : TADO_OVERLAY_MANUAL,
                      false, on, (uint16_t)c, now, s->overlay_ms);
        char what[16];
        if (on)
            snprintf(what, sizeof what, "%lu.%02lu C", (unsigned long)c / 100, (unsigned long)c % 100);
        else
            snprintf(what, sizeof what, "off");
        if (z->overlay_for_ms)
            say(s, "zone %u: %s set on the device, for %lu min", zone, what, (unsigned long)s->overlay_ms / 60000u);
        else
            say(s, "zone %u: %s set on the device, until changed", zone, what);
    }
}

/* --- writes to sleeping devices (struct session_write) ---------------------- */

static void write_send(struct session *s, struct session_write *w, uint32_t now)
{
    w->attempts++;
    w->sent_ms = now;
    w->newer = false;
    w->handle = send(s, true, w->dst, LINK_TX_TRAIN_ANCHORED, w->packet, w->len);
}

/* Sends w, whose dst, mid, packet and len the caller just set. */
/* A write to dst under the next MID, which it returns for the packet. */
static uint16_t write_to(struct session *s, struct session_write *w, const uint8_t dst[8])
{
    memcpy(w->dst, dst, 8);
    return w->mid = s->next_mid++;
}

static void write_start(struct session *s, struct session_write *w, uint32_t now)
{
    w->writing = true;
    w->attempts = 0;
    if (w->handle >= 0 && !elapsed(now, w->sent_ms, SESSION_TX_DONE_TIMEOUT_MS))
        w->newer = true;
    else
        write_send(s, w, now);
}

/* Repeats w when its ACK is overdue; true when it gave up after the last
 * attempt (w->writing is false then). */
static bool write_repeat(struct session *s, struct session_write *w, uint32_t now)
{
    if (w->newer && elapsed(now, w->sent_ms, SESSION_TX_DONE_TIMEOUT_MS)) {
        write_send(s, w, now); /* its TX_DONE was lost: the newest goes anyway */
        return false;
    }
    if (!w->writing || w->newer || !elapsed(now, w->sent_ms, SESSION_WRITE_TIMEOUT_MS))
        return false;
    if (w->attempts >= SESSION_WRITE_ATTEMPTS) {
        w->writing = false;
        return true;
    }
    write_send(s, w, now);
    return false;
}

static void write_tx_done(struct session *s, struct session_write *w, int handle, uint32_t now)
{
    if (w->handle != handle)
        return;
    w->handle = -1;
    if (w->newer)
        write_send(s, w, now);
}

/* An ACK from src to w: true, and w is done. */
static bool write_acked(struct session_write *w, const uint8_t src[8], const struct coap_msg *m)
{
    if (!w->writing || m->type != COAP_ACK || w->mid != m->mid || memcmp(w->dst, src, 8) != 0)
        return false;
    w->writing = false;
    return true;
}

static const char *const WRITE_KIND[] = {"child lock", "config", "reboot", "schedule fetch"};

/* The device's slot of this kind, or a free one; NULL when all are busy. A
 * config write or a week fetch, which go to many devices at once, leaves the
 * last free slot to a child lock or a reboot while the devices sleep. */
static struct session_write *device_write(struct session *s, const uint8_t device[8], enum session_write_kind kind)
{
    struct session_device_write *free_slot = NULL;
    size_t free = 0;
    for (size_t i = 0; i < SESSION_MAX_DEVICE_WRITES; i++) {
        struct session_device_write *c = &s->device_writes[i];
        bool busy = c->w.writing || c->w.handle >= 0;
        if (busy && c->kind == kind && memcmp(c->w.dst, device, 8) == 0)
            return &c->w; /* its last write still out: this one replaces it */
        if (!busy && !free_slot)
            free_slot = c;
        free += !busy;
    }
    bool bulk = kind == SESSION_WRITE_CONFIG || kind == SESSION_WRITE_SCHEDULE;
    if (!free_slot || (bulk && free < 2))
        return NULL;
    free_slot->kind = kind;
    return &free_slot->w;
}

static bool is_heat_source(const struct session *s, const uint8_t device[8])
{
    return s->has_heat_source && memcmp(s->heat_source, device, 8) == 0;
}

/* The device's d/config document in s->doc, in its shape, with a role per
 * zone (freedo initialNodeTable): a member 0x05, the heat source 0x03 in a
 * zone it is in and 0x02 in one it is not, bit 3 for the owner. 0 when it has
 * no role, but for the wall thermostat: it holds back every report until its
 * d/config is answered (freedo PROTOCOL.md), so it always gets one. A valve
 * gets its interface module, 112, and nothing else ever does; the thermostat
 * the one we hold for it when it drives a boiler, else none (a thermostat
 * with a store of its own keeps it: keeps_its_config). */
static size_t device_document(struct session *s, const uint8_t device[8], enum tado_doc_shape shape)
{
    struct tado_zone_role roles[SESSION_MAX_ZONES];
    size_t n = 0;
    bool source = is_heat_source(s, device);
    for (size_t i = 0; i < SESSION_MAX_ZONES; i++) {
        const struct session_zone *z = &s->zones[i];
        if (!z->used)
            continue;
        uint8_t role = 0;
        if (zone_has_member(z, device)) {
            role = source ? TADO_ROLE_HEAT_SOURCE | 1 : TADO_ROLE_MEMBER;
            if (!z->owned && memcmp(session_zone_owner(z), device, 8) == 0)
                role |= TADO_ROLE_ELECTED; /* an owned zone elects none (freedo DemandReporter) */
        } else if (source) {
            role = TADO_ROLE_HEAT_SOURCE;
        }
        if (role)
            roles[n++] = (struct tado_zone_role){role, z->zone};
    }
    if (!n && shape != TADO_DOC_THERMOSTAT)
        return 0;
    uint16_t module = shape == TADO_DOC_VALVE        ? TADO_VALVE_MODULE
                      : shape == TADO_DOC_THERMOSTAT ? thermostat_module(s, device)
                                                     : 0;
    struct tado_device_doc d = {.shape = shape, .home_id = s->home_id, .module = module,
                                .offline_schedule = s->ops.schedule != NULL, .has_utc_offset = s->has_utc_offset,
                                .utc_offset_min = s->utc_offset_min, .roles = roles, .n_roles = n};
    return tado_device_document(s->doc, sizeof s->doc, &d);
}

enum session_config_write session_write_config(struct session *s, const uint8_t device[8], enum tado_doc_shape shape,
                                               uint32_t now)
{
    size_t n = device_document(s, device, shape);
    if (!n)
        return SESSION_CONFIG_NONE;
    struct session_write *w = device_write(s, device, SESSION_WRITE_CONFIG);
    if (!w)
        return SESSION_CONFIG_BUSY;
    char e[17];
    uint16_t mid = write_to(s, w, device);
    if (shape == TADO_DOC_THERMOSTAT) {
        /* It takes its config only by reading it: the empty PUT makes it read now. */
        say(s, "config: asking %s to read it again", eui_str(device, e));
        w->len = (uint8_t)tado_config_reread(w->packet, sizeof w->packet, mid, s->coordinator, device);
        write_start(s, w, now);
        return SESSION_CONFIG_SENT;
    }
    say(s, "config: writing it to %s", eui_str(device, e));
    w->len = (uint8_t)tado_config_write(w->packet, sizeof w->packet, s->doc, n, mid, s->coordinator, device);
    if (!w->len) {
        say(s, "config for %s does not fit one frame: not written", eui_str(device, e));
        return SESSION_CONFIG_NONE;
    }
    write_start(s, w, now);
    return SESSION_CONFIG_SENT;
}

bool session_reboot(struct session *s, const uint8_t device[8], uint8_t zone, uint32_t now)
{
    struct session_write *w = device_write(s, device, SESSION_WRITE_REBOOT);
    if (!w)
        return false;
    char e[17];
    say(s, "reboot: asking %s to restart", eui_str(device, e));
    w->len = (uint8_t)tado_reboot_request(w->packet, sizeof w->packet, zone, write_to(s, w, device), s->coordinator,
                                          device);
    write_start(s, w, now);
    return true;
}

bool session_fetch_schedule(struct session *s, const uint8_t device[8], uint32_t now)
{
    struct session_write *w = device_write(s, device, SESSION_WRITE_SCHEDULE);
    if (!w)
        return false;
    char e[17];
    say(s, "schedule: asking %s to read its week again", eui_str(device, e));
    w->len = (uint8_t)tado_sched_fetch(w->packet, sizeof w->packet, write_to(s, w, device), s->coordinator, device);
    write_start(s, w, now);
    return true;
}

bool session_write_lock(struct session *s, const uint8_t device[8], uint32_t now)
{
    struct session_write *w = device_write(s, device, SESSION_WRITE_LOCK);
    if (!w)
        return false;
    bool locked = s->ops.locked && s->ops.locked(s->ops.ctx, device);
    char e[17];
    say(s, "child lock %s: writing it to %s", locked ? "on" : "off", eui_str(device, e));
    w->len = (uint8_t)tado_lock_write(w->packet, sizeof w->packet, locked, write_to(s, w, device), s->coordinator,
                                      device);
    write_start(s, w, now);
    return true;
}

/* Writes the zone's state to its owner, under a new MID; end_overlay drops
 * the overlay first, marker sets 6440. */
static void write_zone(struct session *s, struct session_zone *z, uint32_t now, const char *why, bool end_overlay,
                       bool marker)
{
    if (end_overlay)
        z->overlay = false;
    struct tado_zone_block b = block_of(s, z, now);
    b.marker = marker;
    uint16_t c = b.overlay ? b.overlay_setpoint : b.setpoint;
    const char *to = z->owned ? "its members" : "its owner";
    if (b.window_open)
        say(s, "zone %u: %s, writing an open window to %s", z->zone, why, to);
    else if (b.on || b.overlay)
        say(s, "zone %u: %s, writing %u.%02u C to %s", z->zone, why, c / 100u, c % 100u, to);
    else
        say(s, "zone %u: %s, writing off to %s", z->zone, why, to);
    z->window_written = b.window_open;
    z->marked = marker;
    z->state_len = (uint8_t)tado_zone_block(z->state, sizeof z->state, &b);
    struct session_write *w = &z->write;
    w->len = (uint8_t)tado_zone_state_write(w->packet, sizeof w->packet, z->zone, z->state, z->state_len,
                                            write_to(s, w, session_zone_owner(z)), s->coordinator, session_zone_owner(z));
    write_start(s, w, now);
    /* Owned, no member passes it on: each gets it (freedo, zone_owner). */
    for (size_t i = 1; z->owned && i < z->n_members; i++) {
        w = &z->member_writes[i - 1];
        const uint8_t *dst = z->members[i].eui;
        w->len = (uint8_t)tado_zone_state_write(w->packet, sizeof w->packet, z->zone, z->state, z->state_len,
                                                write_to(s, w, dst), s->coordinator, dst);
        write_start(s, w, now);
    }
}

bool session_write_zone(struct session *s, uint8_t zone, uint32_t now)
{
    struct session_zone *z = zone_find(s, zone);
    if (!z)
        return false;
    /* An overlay it ends is a cancel, which the app marks. */
    write_zone(s, z, now, "new setpoint", true, overlay_running(z, now));
    return true;
}

bool session_restate_zone(struct session *s, uint8_t zone, bool changed, uint32_t now)
{
    struct session_zone *z = zone_find(s, zone);
    if (!z)
        return false;
    /* A write under a running overlay carries no marker (freedo PROTOCOL.md). */
    write_zone(s, z, now, "new program", false, changed && !overlay_running(z, now));
    return true;
}

/* The zone's window changed against what its owner was last written: write
 * it, keeping an overlay, with no 6440 (the bridge's window write). */
static void window_moved(struct session *s, struct session_zone *z, uint32_t now, const char *why)
{
    bool open = window_open(z, now);
    if (!open) /* over, not held until the clock wraps */
        z->window_device = z->window_outside = false;
    /* A write still unacknowledged keeps its 6440: this one replaces it. */
    if (open != z->window_written)
        write_zone(s, z, now, why, false, z->write.writing && z->marked);
}

bool session_window(struct session *s, uint8_t zone, enum session_window w, uint32_t now)
{
    struct session_zone *z = zone_find(s, zone);
    if (!z)
        return false;
    z->window_outside = w == SESSION_WINDOW_OPEN;
    z->window_outside_ms = now;
    if (w == SESSION_WINDOW_RESET)
        z->window_device = false;
    window_moved(s, z, now, w == SESSION_WINDOW_OPEN ? "window opened" : "window closed");
    return true;
}

/* A member's detector: PUT h/<home>/z/<n>/ow (no body) when it sees the
 * window open, DELETE when its zone's 62e0 went to 0 from another source
 * (freedo PROTOCOL.md "z/ow"). */
static void on_device_window(struct session *s, const uint8_t device[8], const struct path *p, bool open,
                             uint32_t now)
{
    const struct coap_option *leaf;
    struct session_zone *z = zone_path(s, p, &leaf);
    if (!z || !seg_is(leaf, "ow") || !zone_has_member(z, device))
        return;
    if (open) {
        struct tado_zone_options o = zone_options(s, z->zone);
        z->window_device = true;
        z->window_device_ms = now;
        /* The time as served now; a valve that has not read a changed one
         * yet (within the hour) runs its own, and ends when we write 0. */
        z->window_for_ms = tado_zone_options_served(&o).window_s * 1000u + SESSION_WINDOW_GRACE_MS;
    } else {
        z->window_device = false;
    }
    window_moved(s, z, now, open ? "a member saw an open window" : "a member closed its window");
}

bool session_zone_block(struct session *s, uint8_t zone, uint32_t now, struct tado_zone_block *out)
{
    const struct session_zone *z = zone_find(s, zone);
    if (z)
        *out = block_of(s, z, now);
    return z != NULL;
}

bool session_boost(struct session *s, uint8_t zone, uint16_t setpoint, uint32_t for_ms, uint32_t now)
{
    struct session_zone *z = zone_find(s, zone);
    if (!z)
        return false;
    start_overlay(z, TADO_OVERLAY_TIMER, true, true, setpoint, now, for_ms);
    write_zone(s, z, now, "boost", false, true);
    return true;
}

bool session_hold(struct session *s, uint8_t zone, uint16_t setpoint, uint32_t now)
{
    struct session_zone *z = zone_find(s, zone);
    if (!z)
        return false;
    start_overlay(z, TADO_OVERLAY_MANUAL, true, true, setpoint, now, 0);
    write_zone(s, z, now, "manual setpoint", false, true);
    return true;
}

uint32_t session_boost_left_ms(struct session *s, uint8_t zone, uint32_t now)
{
    const struct session_zone *z = zone_find(s, zone);
    if (!z || !z->overlay_ours || z->overlay_kind != TADO_OVERLAY_TIMER || !overlay_running(z, now))
        return 0;
    return z->overlay_for_ms - (now - z->overlay_start_ms);
}

/* Ends each overlay whose time is up and tells its device, which would else
 * hold it until its next read. */
static void end_overlays(struct session *s, uint32_t now)
{
    for (size_t i = 0; i < SESSION_MAX_ZONES; i++) {
        struct session_zone *z = &s->zones[i];
        if (!z->used || !z->overlay || !overlay_over(z, now))
            continue;
        /* The expiry the coordinator keeps: no marker, as the bridge writes it. */
        write_zone(s, z, now, "its overlay ran out", true, false);
    }
}

static void repeat_zone_writes(struct session *s, uint32_t now)
{
    char e[17];
    for (size_t i = 0; i < SESSION_MAX_ZONES; i++) {
        struct session_zone *z = &s->zones[i];
        if (z->used && write_repeat(s, &z->write, now))
            say(s, "zone %u state write: no ACK from %s after %u attempts; it reads the state again within 20 min",
                 z->zone, eui_str(session_zone_owner(z), e), z->write.attempts);
        for (size_t k = 0; z->used && z->owned && k + 1 < z->n_members; k++)
            if (write_repeat(s, &z->member_writes[k], now))
                say(s, "zone %u state write: no ACK from %s after %u attempts; it reads the state again within 20 min",
                    z->zone, eui_str(z->member_writes[k].dst, e), z->member_writes[k].attempts);
    }
    for (size_t i = 0; i < SESSION_MAX_DEVICE_WRITES; i++) {
        struct session_device_write *d = &s->device_writes[i];
        if (write_repeat(s, &d->w, now))
            say(s, "%s write: no ACK from %s after %u attempts", WRITE_KIND[d->kind], eui_str(d->w.dst, e),
                d->w.attempts);
    }
}

/* --- the zone plane: forwarding between peers ------------------------------ */

/* A device the session serves in a zone: the only peers it forwards to. */
static bool is_member(const struct session *s, const uint8_t eui[8])
{
    if (is_heat_source(s, eui))
        return true; /* the zones' traffic with it: their z/s, its observes of their z/p, its z/cpe */
    for (size_t i = 0; i < SESSION_MAX_ZONES; i++)
        if (s->zones[i].used && zone_has_member(&s->zones[i], eui))
            return true;
    return false;
}

static uint32_t fnv32(uint32_t h, const void *data, size_t len)
{
    const uint8_t *p = data;
    for (size_t i = 0; i < len; i++)
        h = (h ^ p[i]) * 16777619u;
    return h;
}

/* What a newer datagram on the same route makes stale: a request's resource,
 * a NON notification's token (freedo zoneHopRoute); 0 for anything else. */
static uint32_t hop_route(const uint8_t origin[8], const struct coap_msg *m, const char *path)
{
    uint32_t h = fnv32(2166136261u, origin, 8);
    if (m->code != 0 && m->code >> 5 == 0)
        return fnv32(fnv32(h, "r", 1), path, strlen(path)) | 1;
    if (m->type == COAP_NON && m->tkl)
        return fnv32(fnv32(h, "t", 1), m->token, m->tkl) | 1;
    return 0;
}

static void pump_hops(struct session *s, uint32_t now)
{
    size_t flying = 0;
    for (size_t i = 0; i < SESSION_MAX_HOPS; i++)
        flying += s->hops[i].used && s->hops[i].in_flight;
    while (flying < SESSION_HOPS_IN_FLIGHT) {
        struct session_hop *next = NULL;
        for (size_t i = 0; i < SESSION_MAX_HOPS; i++) {
            struct session_hop *h = &s->hops[i];
            if (!h->used || h->in_flight || (next && h->order >= next->order))
                continue;
            bool busy = false; /* one hop per peer on the air: it takes them in order */
            for (size_t k = 0; k < SESSION_MAX_HOPS; k++)
                busy |= s->hops[k].used && s->hops[k].in_flight && memcmp(s->hops[k].dst, h->dst, 8) == 0;
            if (!busy)
                next = h;
        }
        if (!next)
            return;
        next->handle = send(s, true, next->dst, LINK_TX_TRAIN_ANCHORED, next->packet, next->len);
        if (next->handle < 0)
            return; /* the CC1312 is full: again at the next tick */
        next->in_flight = true;
        next->sent_ms = now;
        flying++;
    }
}

/* Forwards a datagram src addressed to the peer to, unchanged; its author's
 * interface id stays its source. Never answered, reported or cached here. */
static void forward_hop(struct session *s, const uint8_t src[8], const uint8_t to[8], const struct lowpan_datagram *d,
                        const struct coap_msg *m, uint32_t now)
{
    char e[17], t[17], path[64];
    coap_path(m, path, sizeof path);
    uint8_t iid[16];
    if (d->has_src)
        memcpy(iid, d->src, 16);
    else
        lowpan_link_local(src, iid);
    struct session_hop *slot = NULL, *oldest = NULL;
    uint32_t route = hop_route(src, m, path);
    for (size_t i = 0; i < SESSION_MAX_HOPS; i++) {
        struct session_hop *h = &s->hops[i];
        if (!h->used) {
            if (!slot)
                slot = h;
            continue;
        }
        if (memcmp(h->dst, to, 8) != 0)
            continue;
        if (memcmp(h->origin, src, 8) == 0 && h->type == m->type && h->code == m->code && h->mid == m->mid)
            return; /* its author's retransmission, or a repeated answer: already on its way */
        if (route && h->route == route && !h->in_flight) {
            slot = h; /* a newer value of the same running state */
            break;
        }
    }
    if (!slot) {
        for (size_t i = 0; i < SESSION_MAX_HOPS; i++)
            if (!s->hops[i].in_flight && (!oldest || s->hops[i].order < oldest->order))
                oldest = &s->hops[i];
        if (!oldest) {
            say(s, "zone plane: %s from %s to %s dropped, the forward queue is full", path, eui_str(src, e),
                eui_str(to, t));
            return;
        }
        slot = oldest;
    }
    uint8_t packet[SESSION_MAX_PACKET];
    size_t n = lowpan_zone_relay(packet, sizeof packet, &iid[8], to, d->src_port, d->dst_port, d->payload,
                                 d->payload_len);
    if (!n) {
        say(s, "zone plane: %s from %s to %s too large for one frame, dropped", path, eui_str(src, e),
            eui_str(to, t));
        return;
    }
    *slot = (struct session_hop){.used = true, .type = m->type, .code = m->code, .mid = m->mid, .route = route,
                                 .handle = -1, .queued_ms = now, .len = (uint8_t)n};
    memcpy(slot->packet, packet, n);
    memcpy(slot->dst, to, 8);
    memcpy(slot->origin, src, 8);
    /* Until an ACK or RST lands, its target retransmits its CON. */
    slot->order = m->type == COAP_ACK || m->type == COAP_RST ? 0 : ++s->hop_order;
    say(s, "zone plane: forwarding %u.%02u %s from %s to %s", m->code >> 5, m->code & 0x1f, path, eui_str(src, e),
        eui_str(to, t));
    pump_hops(s, now);
}

static void tick_hops(struct session *s, uint32_t now)
{
    for (size_t i = 0; i < SESSION_MAX_HOPS; i++) {
        struct session_hop *h = &s->hops[i];
        if (h->used && (h->in_flight ? elapsed(now, h->sent_ms, SESSION_TX_DONE_TIMEOUT_MS)
                                     : elapsed(now, h->queued_ms, SESSION_HOP_LIFETIME_MS)))
            h->used = false; /* its TX_DONE was lost, or it waited too long */
    }
    pump_hops(s, now);
}

/* --- CoAP ------------------------------------------------------------------- */

static void requested(struct session *s, const uint8_t device[8], const struct coap_msg *m, const char *path,
                      bool answered)
{
    if (s->ops.on_request)
        s->ops.on_request(s->ops.ctx, device, m->code, path, answered);
}

/* --- the gateway as a zone's owner (freedo tado/zone_owner.go) ------------ */

/* A member, or the heat source that observes the zone's measure. */
static bool zone_involves(const struct session *s, const struct session_zone *z, const uint8_t eui[8])
{
    return zone_has_member(z, eui) || is_heat_source(s, eui);
}

/* The Observe value after seq, in 24 bits, never 0 (a registration's). */
static uint32_t next_seq(uint32_t seq)
{
    uint32_t n = (seq + 1) & 0xffffff;
    return n ? n : 1;
}

/* Keeps seq below its mark: past it, a new mark for the caller to store. */
static void observer_marked(struct session *s, struct session_observer *o)
{
    if (o->seq < o->seq_mark)
        return;
    o->seq_mark = o->seq + 256;
    if (s->ops.observers_moved)
        s->ops.observers_moved(s->ops.ctx);
}

/* N of "lid=N" in the request's query, or -1. */
static int query_lid(const struct coap_msg *m)
{
    for (size_t i = 0; i < m->n_options; i++) {
        const struct coap_option *o = &m->options[i];
        if (o->number != COAP_OPT_URI_QUERY || o->len < 5 || o->len > 7 || memcmp(o->value, "lid=", 4) != 0)
            continue;
        struct coap_option digits = {.number = o->number, .len = (uint16_t)(o->len - 4), .value = o->value + 4};
        int64_t v = seg_number(&digits);
        return v >= 0 && v <= 255 ? (int)v : -1;
    }
    return -1;
}

/* The owned zone a GET of a measure is about: z<N> names it; z/p by its
 * lid=N, or, with neither (a thermostat that holds an older document), the
 * owned zone of the requester's with the highest demand, as freedo answers
 * it (ownerRequestZone). NULL: not an owned zone's measure. */
static struct session_zone *measure_zone(struct session *s, const uint8_t src[8], const struct coap_msg *m,
                                         const struct path *p)
{
    struct session_zone *z = NULL;
    if (p->n == 1 && p->seg[0]->len >= 2 && p->seg[0]->len <= 3 && p->seg[0]->value[0] == 'z' &&
        p->seg[0]->value[1] != '0') {
        struct coap_option digits = *p->seg[0];
        digits.value++;
        digits.len--;
        int64_t n = seg_number(&digits);
        z = n > 0 ? zone_find(s, (unsigned)n) : NULL;
    } else if (p->n == 2 && seg_is(p->seg[0], "z") && seg_is(p->seg[1], "p")) {
        int lid = query_lid(m);
        if (lid >= 0) {
            z = zone_find(s, (unsigned)lid);
        } else {
            int best = -1;
            for (size_t i = 0; i < SESSION_MAX_ZONES; i++) {
                struct session_zone *c = &s->zones[i];
                if (!c->used || !c->owned || !c->has_measure || !zone_involves(s, c, src))
                    continue;
                int demand = c->measure_len >= 9 ? c->measure[8] : 0; /* 4060 02 tt tt, 40a0 01 <demand> */
                if (demand > best) {
                    best = demand;
                    z = c;
                }
            }
        }
    } else {
        return NULL;
    }
    return z && z->owned && zone_involves(s, z, src) ? z : NULL;
}

/* A GET of an owned zone's measure: answered here, with Observe when it
 * registers (Observe 0) or under its registration's token. True when it was
 * one. */
static bool measure_get(struct session *s, const uint8_t src[8], const struct coap_msg *m, const struct path *p,
                        const struct lowpan_datagram *d, uint32_t now)
{
    struct session_zone *z = measure_zone(s, src, m, p);
    if (!z)
        return false;
    char e[17], path[64], tok[20];
    coap_path(m, path, sizeof path);
    const struct coap_option *obs = coap_find(m, COAP_OPT_OBSERVE);
    uint32_t value = obs ? coap_uint(obs) : 0;
    struct session_observer *o = NULL, *free_slot = NULL, *oldest = NULL;
    for (size_t i = 0; i < SESSION_MAX_OBSERVERS; i++) {
        struct session_observer *c = &z->observers[i];
        if (c->used && memcmp(c->eui, src, 8) == 0)
            o = c;
        else if (!c->used && !free_slot)
            free_slot = c;
        else if (c->used && (!oldest || (int32_t)(c->sent_ms - oldest->sent_ms) < 0))
            oldest = c;
    }
    bool observe = false;
    uint32_t seq = 0;
    if (obs && value == 0 && m->tkl) {
        /* A registration: a new one of the same device replaces its last,
         * its values still rising; another device's slot starts afresh. */
        if (!o) {
            o = free_slot ? free_slot : oldest;
            *o = (struct session_observer){.used = true, .handle = -1};
            memcpy(o->eui, src, 8);
        }
        /* Taken even with no measure yet: the device holds this token from
         * now on, and refuses a notification under the one before (seen on
         * air: a reset); the first measure notifies it. */
        memcpy(o->token, m->token, m->tkl);
        o->tkl = m->tkl;
        o->port = d->src_port;
        o->seq = next_seq(o->seq);
        o->has_sent_mid = false; /* a reset of one under the old token is no word on this one */
        o->sent_any = z->has_measure;
        memcpy(o->sent, z->measure, z->measure_len);
        o->sent_len = z->measure_len;
        o->sent_ms = now;
        observe = true;
        seq = o->seq;
        say(s, "zone %u measure: %s observes %s, token %s, seq %lu%s", z->zone, eui_str(src, e), path,
            hex_str(m->token, m->tkl, tok, sizeof tok), (unsigned long)seq,
            z->has_measure ? "" : ", no measure yet: notified with the first");
        if (o->seq >= o->seq_mark)
            o->seq_mark = o->seq + 256;
        if (s->ops.observers_moved)
            s->ops.observers_moved(s->ops.ctx);
    } else if (obs && value == 1 && o) {
        say(s, "zone %u measure: %s stops observing", z->zone, eui_str(src, e));
        o->used = false;
        if (s->ops.observers_moved)
            s->ops.observers_moved(s->ops.ctx);
    } else {
        if (o && o->tkl == m->tkl && memcmp(o->token, m->token, m->tkl) == 0) {
            observe = true;
            seq = o->seq;
        }
        say(s, "zone %u measure: GET %s from %s%s", z->zone, path, eui_str(src, e),
            obs ? ", an Observe it cannot take" : "");
    }
    if (!z->has_measure) {
        /* Never a plain or empty 2.05: the device would take it as no
         * observation, or no measure (freedo PROTOCOL.md "z<N>"). */
        say(s, "zone %u measure: none yet, %s not answered", z->zone, path);
        requested(s, src, m, path, false);
        return true;
    }
    requested(s, src, m, path, true);
    struct session_answer *a = answer_slot(s, now);
    size_t n = tado_measure_answer(a->packet, sizeof a->packet, m, d, z->measure, z->measure_len, observe, seq,
                                   s->coordinator, src);
    answer(s, a, src, m->mid, n, now);
    return true;
}

/* A reset of a notification: the device holds no observation under that
 * token, and the registration goes (RFC 7641 3.6); it registers anew. True
 * when it was one. */
static bool notification_reset(struct session *s, const uint8_t src[8], const struct coap_msg *m)
{
    char e[17];
    for (size_t i = 0; i < SESSION_MAX_ZONES; i++) {
        struct session_zone *z = &s->zones[i];
        for (size_t k = 0; z->used && k < SESSION_MAX_OBSERVERS; k++) {
            struct session_observer *o = &z->observers[k];
            if (!o->used || !o->has_sent_mid || o->sent_mid != m->mid || memcmp(o->eui, src, 8) != 0)
                continue;
            o->used = false;
            say(s, "zone %u measure: %s reset its notification, its observation dropped", z->zone, eui_str(src, e));
            if (s->ops.observers_moved)
                s->ops.observers_moved(s->ops.ctx);
            return true;
        }
    }
    return false;
}

/* A member's GET of its owned zone's state at the owner's z/s (63a0 names
 * ours): the zone's block, as its owner would answer. The zone by lid=N, or
 * the owned zone the requester is a member of. True when it was one. */
static bool zone_state_get(struct session *s, const uint8_t src[8], const struct coap_msg *m, const struct path *p,
                           const struct lowpan_datagram *d, uint32_t now)
{
    if (p->n != 2 || !seg_is(p->seg[0], "z") || !seg_is(p->seg[1], "s"))
        return false;
    int lid = query_lid(m);
    struct session_zone *z = lid >= 0 ? zone_find(s, (unsigned)lid) : NULL;
    for (size_t i = 0; lid < 0 && !z && i < SESSION_MAX_ZONES; i++)
        if (s->zones[i].used && s->zones[i].owned && zone_has_member(&s->zones[i], src))
            z = &s->zones[i];
    if (!z || !z->owned || !zone_involves(s, z, src))
        return false;
    char e[17], path[64];
    coap_path(m, path, sizeof path);
    struct tado_zone_block b = block_of(s, z, now);
    uint8_t body[64];
    size_t len = tado_zone_block(body, sizeof body, &b);
    say(s, "zone %u state: GET %s from %s%s", z->zone, path, eui_str(src, e),
        coap_find(m, COAP_OPT_OBSERVE) ? ", with an Observe it gets no notifications for" : "");
    requested(s, src, m, path, true);
    struct session_answer *a = answer_slot(s, now);
    size_t n = tado_octets_answer(a->packet, sizeof a->packet, m, d, body, len, s->coordinator, src);
    answer(s, a, src, m->mid, n, now);
    return true;
}

/* Each observer whose last notification carried another measure, or is
 * SESSION_NOTIFY_EVERY_MS old, gets the measure: NON 2.05 under its token. */
static void notify_observers(struct session *s, struct session_zone *z, uint32_t now)
{
    char e[17];
    for (size_t i = 0; i < SESSION_MAX_OBSERVERS; i++) {
        struct session_observer *o = &z->observers[i];
        if (!o->used)
            continue;
        bool same = o->sent_any && o->sent_len == z->measure_len && memcmp(o->sent, z->measure, z->measure_len) == 0;
        if (same && !elapsed(now, o->sent_ms, SESSION_NOTIFY_EVERY_MS))
            continue;
        if (o->handle >= 0 && !elapsed(now, o->sent_ms, SESSION_TX_DONE_TIMEOUT_MS))
            continue; /* the last still on its way: the next minute's goes */
        uint8_t packet[SESSION_MAX_PACKET];
        uint32_t seq = next_seq(o->seq);
        uint16_t mid = s->next_mid++;
        size_t n = tado_measure_notify(packet, sizeof packet, o->token, o->tkl, seq, mid, o->port, z->measure,
                                       z->measure_len, s->coordinator, o->eui);
        if (!n)
            continue;
        o->sent_mid = mid;
        o->has_sent_mid = true;
        o->handle = send(s, true, o->eui, LINK_TX_TRAIN_ANCHORED, packet, n);
        o->seq = seq;
        memcpy(o->sent, z->measure, z->measure_len);
        o->sent_len = z->measure_len;
        o->sent_any = true;
        o->sent_ms = now;
        say(s, "zone %u measure: notifying %s, seq %lu", z->zone, eui_str(o->eui, e), (unsigned long)seq);
        observer_marked(s, o);
    }
}

/* The measure to every member, PUT z/p?lid=N: one on the air per member. */
static void push_measure(struct session *s, struct session_zone *z, uint32_t now)
{
    for (size_t i = 0; i < z->n_members; i++) {
        if (z->push_handle[i] >= 0 && !elapsed(now, z->push_ms[i], SESSION_TX_DONE_TIMEOUT_MS))
            continue;
        uint8_t packet[SESSION_MAX_PACKET];
        uint16_t mid = s->next_mid++;
        size_t n = tado_measure_push(packet, sizeof packet, z->zone, z->measure, z->measure_len, mid,
                                     s->coordinator, z->members[i].eui);
        if (!n)
            continue;
        z->push_handle[i] = send(s, true, z->members[i].eui, LINK_TX_TRAIN_ANCHORED, packet, n);
        z->push_mid[i] = mid;
        z->push_ms[i] = now;
    }
}

/* A member's ACK to a push: nothing more to do. */
static bool measure_push_acked(const struct session_zone *z, const uint8_t src[8], const struct coap_msg *m)
{
    for (size_t i = 0; z->owned && i < z->n_members; i++)
        if (z->push_mid[i] == m->mid && memcmp(z->members[i].eui, src, 8) == 0)
            return true;
    return false;
}

bool session_set_zone_owned(struct session *s, uint8_t zone, bool owned)
{
    struct session_zone *z = zone_find(s, zone);
    if (!z || z->owned == owned || (owned && (zone < 1 || zone > 99)))
        return false;
    z->owned = owned;
    if (!owned) {
        z->has_measure = false;
        bool had = false;
        for (size_t i = 0; i < SESSION_MAX_OBSERVERS; i++) {
            had |= z->observers[i].used;
            z->observers[i].used = false;
        }
        for (size_t i = 0; i < SESSION_MAX_MEMBERS - 1; i++)
            z->member_writes[i].writing = false;
        if (had && s->ops.observers_moved)
            s->ops.observers_moved(s->ops.ctx);
    }
    say(s, "zone %u: %s", zone, owned ? "the gateway owns it now" : "its device owns it again");
    return true;
}

void session_set_zone_measure(struct session *s, uint8_t zone, bool has, int16_t temp_centi, uint8_t demand,
                              uint16_t humidity_deci, uint32_t now)
{
    struct session_zone *z = zone_find(s, zone);
    if (!z || !z->owned)
        return;
    z->has_measure = has;
    if (!has)
        return;
    z->measure_len = (uint8_t)tado_measure_body(z->measure, sizeof z->measure, temp_centi, demand, humidity_deci);
    notify_observers(s, z, now);
    push_measure(s, z, now);
}

size_t session_observers(const struct session *s, struct session_observer_saved *out, size_t cap)
{
    size_t n = 0;
    for (size_t i = 0; i < SESSION_MAX_ZONES; i++) {
        const struct session_zone *z = &s->zones[i];
        for (size_t k = 0; z->used && z->owned && k < SESSION_MAX_OBSERVERS && n < cap; k++) {
            const struct session_observer *o = &z->observers[k];
            if (!o->used)
                continue;
            struct session_observer_saved *v = &out[n++];
            *v = (struct session_observer_saved){.zone = z->zone, .tkl = o->tkl, .port = o->port, .seq = o->seq_mark};
            memcpy(v->eui, o->eui, 8);
            memcpy(v->token, o->token, sizeof v->token);
        }
    }
    return n;
}

bool session_restore_observer(struct session *s, const struct session_observer_saved *v)
{
    struct session_zone *z = zone_find(s, v->zone);
    if (!z || !z->owned || !zone_involves(s, z, v->eui) || v->tkl > 8)
        return false;
    struct session_observer *slot = NULL;
    for (size_t i = 0; i < SESSION_MAX_OBSERVERS && !slot; i++)
        if (!z->observers[i].used || memcmp(z->observers[i].eui, v->eui, 8) == 0)
            slot = &z->observers[i];
    if (!slot)
        return false;
    /* No measure sent under it yet: the first one notifies, above the mark. */
    *slot = (struct session_observer){.used = true, .tkl = v->tkl, .port = v->port, .seq = v->seq,
                                      .seq_mark = v->seq, .handle = -1};
    memcpy(slot->eui, v->eui, 8);
    memcpy(slot->token, v->token, v->tkl);
    return true;
}

static void on_coap(struct session *s, const struct link_event *ev, const struct lowpan_datagram *d, uint32_t now)
{
    const uint8_t *src = ev->rx.src;
    char e[17], path[64], hex[96];
    struct coap_msg m;
    struct session_answer *a;
    if (!coap_decode(d->payload, d->payload_len, &m)) {
        say(s, "bad CoAP from %s", eui_str(src, e));
        return;
    }
    /* A zone-plane datagram addressed to a peer we serve is forwarded, not
     * ours: from a member of ours, under our key (the pairing key is public,
     * and a frame under it must never reach a device as ours). One to any
     * other address stays ours: the devices send the copy meant for the
     * cloud to the commercial bridge they knew (2026-12-01). */
    uint8_t to[8];
    if (!ev->rx.pairing_key && is_member(s, src) && d->has_dst && lowpan_eui_of(d->dst, to) &&
        memcmp(to, s->coordinator, 8) != 0 && memcmp(to, src, 8) != 0 && is_member(s, to)) {
        forward_hop(s, src, to, d, &m, now);
        return;
    }
    if (d->has_dst && lowpan_eui_of(d->dst, to) && memcmp(to, s->coordinator, 8) != 0) {
        char t[17], up[64];
        coap_path(&m, up, sizeof up);
        say(s, "zone plane: %s from %s to %s, not a device we serve: ours", up, eui_str(src, e), eui_str(to, t));
    }
    bool from_joiner = s->has_joiner && memcmp(s->joiner, src, 8) == 0;
    if (from_joiner && s->pair == SESSION_PAIR_PAIRING && is_pair_answer(s, &m)) {
        if (m.type == COAP_ACK && m.code == 0) {
            /* Empty ACK: the 2.04 follows as a separate response (RFC 7252 5.2.2). */
            say(s, "d/pair acknowledged, waiting for the separate answer");
            s->pair_separate_due = true;
            s->pair_deadline_set = true;
            s->pair_deadline_ms = now + SESSION_PAIR_ANSWER_TIMEOUT_MS;
            return;
        }
        if (m.type == COAP_CON) {
            /* Answer under the key it came in, so the ACK reaches it either way. */
            uint8_t out[SESSION_MAX_PACKET];
            size_t n = tado_empty_ack(out, sizeof out, &m, d, s->coordinator, src);
            send(s, true, src, LINK_TX_TRAIN_FULL | (ev->rx.pairing_key ? LINK_TX_PAIRING_KEY : 0), out, n);
        }
        on_pair_answer(s, ev->rx.pairing_key, &m, src);
        return;
    }
    if (ev->rx.pairing_key)
        return; /* only d/pair's answer matters before the device holds our key */

    if (m.type == COAP_RST && notification_reset(s, src, &m))
        return;
    for (size_t i = 0; m.type == COAP_ACK && i < SESSION_MAX_ZONES; i++) {
        struct session_zone *z = &s->zones[i];
        if (!z->used)
            continue;
        if (measure_push_acked(z, src, &m))
            return;
        bool acked = write_acked(&z->write, src, &m);
        for (size_t k = 0; !acked && z->owned && k < SESSION_MAX_MEMBERS - 1; k++)
            acked = write_acked(&z->member_writes[k], src, &m);
        if (acked) {
            say(s, "zone %u state write: %u.%02u from %s", z->zone, m.code >> 5, m.code & 0x1f, eui_str(src, e));
            /* A 2.xx to a PUT of the state is the device saying it holds that
             * state: reported as such. A device echoes it only when it changed
             * (the sensor ACKed an unchanged restate and sent nothing more). */
            struct tado_report r;
            if (m.code >> 5 == 2 && s->ops.on_report && tado_report_decode(z->state, z->state_len, &r))
                s->ops.on_report(s->ops.ctx, src, "z/s", &r);
            return;
        }
    }
    for (size_t i = 0; m.type == COAP_ACK && i < SESSION_MAX_DEVICE_WRITES; i++) {
        struct session_device_write *d = &s->device_writes[i];
        if (write_acked(&d->w, src, &m)) {
            say(s, "%s write: %u.%02u from %s%s", WRITE_KIND[d->kind], m.code >> 5, m.code & 0x1f, eui_str(src, e),
                m.code >> 5 == 2 ? "" : ", refused");
            return;
        }
    }

    coap_path(&m, path, sizeof path);
    struct session_answer *earlier = m.type == COAP_CON ? answer_find(s, src, m.mid) : NULL;
    if (earlier) {
        /* A repeat: the same answer again, unless it is still on its way. A lost
         * TX_DONE must not hold the answer back for its whole lifetime. */
        if (earlier->handle < 0 || elapsed(now, earlier->sent_ms, SESSION_TX_DONE_TIMEOUT_MS)) {
            say(s, "%s from %s again, answering it again", path, eui_str(src, e));
            earlier->handle = send(s, true, src, LINK_TX_TRAIN_ANCHORED, earlier->packet, earlier->len);
            earlier->sent_ms = now;
        }
        return;
    }
    if (m.type != COAP_CON) {
        say(s, "CoAP %d %u.%02u %s from %s (not handled yet)", m.type, m.code >> 5, m.code & 0x1f, path,
             eui_str(src, e));
        return;
    }
    struct path p = path_of(&m);
    if (m.code == COAP_GET && (measure_get(s, src, &m, &p, d, now) || zone_state_get(s, src, &m, &p, d, now)))
        return;
    bool keep = keeps_its_config(s, src, &m, &p);
    bool content = zone_leaf_is(&p, "overlay") || zone_leaf_is(&p, "ow"); /* answered 2.05 */
    uint8_t etag[TADO_ETAG_LEN];
    bool has_etag = false;
    size_t doc_len = m.code == COAP_GET && !keep ? document_for(s, src, &p, now, etag, &has_etag) : 0;
    size_t n;
    if (keep) {
        say(s, "GET %s from %s: no interface module id held, answering 2.03 so it keeps its own", path,
            eui_str(src, e));
        a = answer_slot(s, now);
        n = tado_valid_answer(a->packet, sizeof a->packet, &m, d, s->coordinator, src);
    } else if (doc_len > 0) {
        const struct coap_option *b = coap_find(&m, COAP_OPT_BLOCK2);
        /* Once per read, not per 64-byte block: a thermostat reading every
         * room after a restart fills the log with them otherwise. */
        if (!b || b->len == 0 || (b->len == 1 && b->value[0] < 0x10))
            say(s, "GET %s from %s, %u bytes", path, eui_str(src, e), (unsigned)doc_len);
        a = answer_slot(s, now);
        n = tado_block_answer(a->packet, sizeof a->packet, &m, s->doc, doc_len, has_etag ? etag : NULL, d,
                              s->coordinator, src);
    } else if (m.code == COAP_GET && p.n == 5 && seg_is(p.seg[0], "h") && seg_is(p.seg[2], "c") &&
               seg_is(p.seg[4], "config")) {
        /* The circuit's config with no flow limit (2040) set: the thermostat
         * caps the flow at the boiler's bound (freedo PROTOCOL.md "Flow
         * limit"); freedo answers it a bare 2.05. */
        say(s, "GET %s from %s: no flow limit, answering 2.05", path, eui_str(src, e));
        a = answer_slot(s, now);
        n = tado_content_answer(a->packet, sizeof a->packet, &m, d, s->coordinator, src);
    } else if (m.code == COAP_GET && (zone_leaf_is(&p, "sched") ||
                                      (p.n == 3 && seg_is(p.seg[0], "d") && seg_is(p.seg[2], "sched")))) {
        /* A week for no zone of ours: 2.03, keep yours, as freedo answers
         * when it holds none. */
        say(s, "GET %s from %s: no schedule, answering 2.03", path, eui_str(src, e));
        a = answer_slot(s, now);
        n = tado_valid_answer(a->packet, sizeof a->packet, &m, d, s->coordinator, src);
    } else if (coap_path_is(&m, "auth/token") || coap_path_is(&m, "auth/key")) {
        say(s, "%s from %s, answering with a session", path, eui_str(src, e));
        uint8_t id[8];
        session_id(src, id);
        a = answer_slot(s, now);
        n = tado_auth_token_answer(a->packet, sizeof a->packet, &m, id, sizeof id, d, s->coordinator, src);
    } else if (coap_path_is(&m, "time")) {
        uint32_t unix = s->ops.unix_time(s->ops.ctx);
        if (unix == 0) {
            say(s, "time from %s: no wall-clock time yet, not answered", eui_str(src, e));
            requested(s, src, &m, path, false);
            return;
        }
        say(s, "time from %s", eui_str(src, e));
        a = answer_slot(s, now);
        n = tado_time_answer(a->packet, sizeof a->packet, &m, unix, d, s->coordinator, src);
    } else if (m.code == COAP_PUT || m.code == COAP_POST || (m.code == COAP_DELETE && content)) {
        /* Reports (d/<serial>/..., z/p): the bridge's default 2.04, or the
         * device retries. A device overlay and an open-window report get 2.05,
         * as the bridge answers them. */
        say(s, "%u.%02u %s from %s, answering %s: %s", m.code >> 5, m.code & 0x1f, path, eui_str(src, e),
            content ? "2.05" : "2.04", hex_str(m.payload, m.payload_len, hex, sizeof hex));
        if (m.code == COAP_PUT)
            on_device_overlay(s, src, &m, &p, now);
        else if (m.code == COAP_DELETE && zone_leaf_is(&p, "overlay"))
            on_device_overlay_end(s, src, &p);
        if ((m.code == COAP_PUT || m.code == COAP_DELETE) && zone_leaf_is(&p, "ow"))
            on_device_window(s, src, &p, m.code == COAP_PUT, now);
        struct tado_report r;
        if (m.code != COAP_DELETE && s->ops.on_report && tado_report_decode(m.payload, m.payload_len, &r))
            s->ops.on_report(s->ops.ctx, src, path, &r);
        a = answer_slot(s, now);
        n = content ? tado_content_answer(a->packet, sizeof a->packet, &m, d, s->coordinator, src)
                    : tado_changed_answer(a->packet, sizeof a->packet, &m, d, s->coordinator, src);
    } else {
        say(s, "CoAP %u.%02u %s from %s (not handled yet)", m.code >> 5, m.code & 0x1f, path, eui_str(src, e));
        requested(s, src, &m, path, false);
        return;
    }
    requested(s, src, &m, path, true);
    answer(s, a, src, m.mid, n, now);
}

/* --- events ----------------------------------------------------------------- */

/* ICMPv6 a device sends the coordinator besides Router Solicitations (freedo
 * icmp.go, from the pairing capture): an Echo Request to us gets an Echo
 * Reply with its identifier, sequence and data; a Neighbor Solicitation for
 * our own address a unicast Neighbor Advertisement (R, S, O; our EUI as target
 * link-layer address; hop limit 255). Anything else, a solicitation for
 * another address included, is logged and left. */
#define ICMP_ECHO_REQUEST   128
#define ICMP_ECHO_REPLY     129
#define ICMP_NEIGHBOR_SOL   135
#define ICMP_NEIGHBOR_ADV   136

static void on_icmp(struct session *s, const struct link_event *ev, const struct lowpan_datagram *d)
{
    char e[17], t[17];
    const uint8_t *src = ev->rx.src, *msg = d->payload;
    size_t len = d->payload_len;
    if (ev->rx.pairing_key || len < 4 || !d->has_src || !d->has_dst)
        return;
    uint8_t self[16], eui[8];
    lowpan_link_local(s->coordinator, self);
    bool to_self = memcmp(d->dst, self, 16) == 0;
    /* Summed with its own checksum in place, a sound message comes to 0. */
    if (lowpan_checksum(d->src, d->dst, LOWPAN_NH_ICMPV6, msg, len) != 0) {
        say(s, "icmpv6 %u from %s: bad checksum, dropped", msg[0], eui_str(src, e));
        return;
    }
    uint8_t out[64], answer[48];
    size_t n = 0;
    if (msg[0] == ICMP_ECHO_REQUEST && msg[1] == 0 && len <= sizeof answer) {
        say(s, "icmpv6 echo request from %s to %s", eui_str(src, e),
            lowpan_eui_of(d->dst, eui) ? eui_str(eui, t) : "a multicast group");
        if (to_self) {
            memcpy(answer, msg, len);
            answer[0] = ICMP_ECHO_REPLY;
            n = lowpan_icmpv6_unicast(out, sizeof out, s->coordinator, src, 64, answer, len);
        }
    } else if (msg[0] == ICMP_NEIGHBOR_SOL && msg[1] == 0 && len >= 24) {
        bool for_self = memcmp(&msg[8], self, 16) == 0;
        say(s, "icmpv6 neighbor solicitation from %s for %s%s", eui_str(src, e),
            lowpan_eui_of(&msg[8], eui) ? eui_str(eui, t) : "another address", for_self ? " (us)" : "");
        uint8_t solicited[16] = {0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01, 0xff, self[13], self[14], self[15]};
        if (for_self && d->hop_limit == 255 && (to_self || memcmp(d->dst, solicited, 16) == 0)) {
            memset(answer, 0, 40);
            answer[0] = ICMP_NEIGHBOR_ADV;
            answer[4] = 0xe0; /* Router, Solicited, Override */
            memcpy(&answer[8], self, 16);
            answer[24] = 2; /* target link-layer address, 2 x 8 bytes */
            answer[25] = 2;
            for (int i = 0; i < 8; i++)
                answer[26 + i] = s->coordinator[7 - i];
            n = lowpan_icmpv6_unicast(out, sizeof out, s->coordinator, src, 255, answer, 40);
        }
    } else {
        say(s, "icmpv6 %u from %s: not answered", msg[0], eui_str(src, e));
    }
    if (n)
        send(s, true, src, LINK_TX_TRAIN_ANCHORED, out, n);
}

static void dispatch_rx(struct session *s, const struct link_event *ev, uint32_t now)
{
    const uint8_t *whole;
    size_t len;
    char e[17];
    enum reasm_result r = reasm_add(&s->reasm, ev->rx.src, ev->rx.packet, ev->rx.len, now, &whole, &len);
    if (r == REASM_PENDING)
        return; /* a fragment of a datagram still incomplete */
    struct lowpan_datagram d;
    if (r == REASM_DROPPED || !lowpan_parse(whole, len, ev->rx.src, ev->rx.broadcast ? NULL : s->coordinator, &d)) {
        say(s, "unparsed datagram from %s", eui_str(ev->rx.src, e));
        return;
    }
    /* whole is valid only until the next reasm_add: act on it now. */
    if (lowpan_icmp_type(&d) == ICMP_ROUTER_SOLICITATION)
        on_router_solicitation(s, ev, now);
    else if (d.next_header == LOWPAN_NH_ICMPV6)
        on_icmp(s, ev, &d);
    else if (d.next_header == LOWPAN_NH_UDP && !ev->rx.broadcast)
        on_coap(s, ev, &d, now);
}

static void on_rx(struct session *s, const struct link_event *ev, uint32_t now)
{
    dispatch_rx(s, ev, now);
    /* Any frame from the joiner that verifies under our network key proves it
     * holds the key, as its 2.04 would. The sensor's 2.04 can go missing on
     * air while the sensor goes on under our key (2026-12-01): without this
     * the join ran into "pairing failed" and d/pair kept going out. Not while
     * a separate 2.04 is due: ending the join closes the window, and that
     * 2.04 must find it open to get its ACK. */
    if (s->pair == SESSION_PAIR_PAIRING && !s->pair_separate_due && s->has_joiner && !ev->rx.pairing_key &&
        memcmp(ev->rx.src, s->joiner, 8) == 0)
        pair_joined(s, ev->rx.src, "a frame");
}

static void on_tx_done(struct session *s, const struct link_event *ev, uint32_t now)
{
    int handle = ev->tx_done.handle;
    for (size_t i = 0; i < SESSION_MAX_ANSWERS; i++)
        if (s->answers[i].used && s->answers[i].handle == handle)
            s->answers[i].handle = -1;
    for (size_t i = 0; i < SESSION_MAX_ZONES; i++) {
        struct session_zone *z = &s->zones[i];
        if (!z->used)
            continue;
        write_tx_done(s, &z->write, handle, now);
        for (size_t k = 0; k < SESSION_MAX_MEMBERS; k++) {
            if (k < SESSION_MAX_MEMBERS - 1)
                write_tx_done(s, &z->member_writes[k], handle, now);
            if (z->push_handle[k] == handle)
                z->push_handle[k] = -1;
        }
        for (size_t k = 0; k < SESSION_MAX_OBSERVERS; k++)
            if (z->observers[k].handle == handle)
                z->observers[k].handle = -1;
    }
    for (size_t i = 0; i < SESSION_MAX_HOPS; i++)
        if (s->hops[i].used && s->hops[i].in_flight && s->hops[i].handle == handle)
            s->hops[i].used = false; /* forwarded once: its author retries, not we */
    pump_hops(s, now);
    for (size_t i = 0; i < SESSION_MAX_DEVICE_WRITES; i++)
        write_tx_done(s, &s->device_writes[i].w, handle, now);
    if (handle == s->ra_handle) {
        ra_ended(s, now);
    } else if (handle == s->pair_handle) {
        static const char *const results[] = {"ACKED", "SENT", "NO_ACK", "RADIO_ERROR"};
        say(s, "d/pair %s", results[ev->tx_done.result & 3]);
        pair_left_radio(s, now);
    }
}

void session_on_event(struct session *s, const struct link_event *ev, uint32_t now_ms)
{
    char e[17];
    switch (ev->type) {
    case LINK_EV_BEACON_ANSWERED:
        say(s, "beacon answered for %s (rssi %d)", eui_str(ev->beacon.joiner, e), ev->beacon.rssi);
        if (s->pair == SESSION_PAIR_WAITING && !s->has_joiner) {
            memcpy(s->joiner, ev->beacon.joiner, 8);
            s->has_joiner = true;
        }
        break;
    case LINK_EV_RX:
        on_rx(s, ev, now_ms);
        break;
    case LINK_EV_TX_DONE:
        on_tx_done(s, ev, now_ms);
        break;
    case LINK_EV_LOG:
        say(s, "cc1312: %.*s", (int)ev->log.len, ev->log.text);
        break;
    }
}

void session_tick(struct session *s, uint32_t now)
{
    if (s->ra_handle >= 0 && elapsed(now, s->ra_sent_ms, SESSION_TX_DONE_TIMEOUT_MS)) {
        say(s, "no TX_DONE for the router advertisement, assuming it went out");
        ra_ended(s, now);
    }
    if (s->pair_handle >= 0 && elapsed(now, s->pair_sent_ms, SESSION_TX_DONE_TIMEOUT_MS)) {
        say(s, "no TX_DONE for d/pair, assuming it went out");
        pair_left_radio(s, now);
    }
    for (size_t i = 0; i < SESSION_MAX_ANSWERS; i++)
        if (s->answers[i].used && elapsed(now, s->answers[i].at_ms, SESSION_ANSWER_LIFETIME_MS))
            s->answers[i].used = false;
    end_overlays(s, now);
    for (size_t i = 0; i < SESSION_MAX_ZONES; i++) {
        struct session_zone *z = &s->zones[i];
        if (z->used && (z->window_device || z->window_outside || z->window_written))
            window_moved(s, z, now, "the window's time is up");
    }
    repeat_zone_writes(s, now);
    tick_hops(s, now);
    if (s->ra_handle < 0 && (int32_t)(now - s->next_ra_ms) >= 0 && ra_allowed(s, now))
        send_router_advert(s, now);
    if (s->pair == SESSION_PAIR_PAIRING && s->pair_deadline_set && (int32_t)(now - s->pair_deadline_ms) >= 0) {
        s->pair_deadline_set = false;
        if (s->pair_attempts >= SESSION_PAIR_ATTEMPTS) {
            s->pair = SESSION_PAIR_FAILED;
            say(s, "no 2.04 to d/pair after %d attempts", SESSION_PAIR_ATTEMPTS);
        } else {
            say(s, "no 2.04 to d/pair yet, sending it again");
            send_pair(s, now);
        }
    }
}
