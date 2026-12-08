/* The session, against the Java host's JoinSessionTest: the same scenarios,
 * one for one, on a stub CC1312 that records every frame and answers with
 * incrementing handles. */
#include <stdlib.h>

#include "coap.h"
#include "harness.h"
#include "lowpan.h"
#include "session.h"
#include "tado.h"

/* --- the stub CC1312 and clock --------------------------------------------- */

struct sent {
    struct link_tx tx;
    uint8_t packet[SESSION_MAX_PACKET];
};
static struct sent sent[64];
static size_t n_sent;
static uint32_t now;      /* ms */
static uint64_t rng_state;
static bool verbose;

static int refuse_next; /* how many of the next frames the CC1312 refuses */

static int stub_tx(void *ctx, const struct link_tx *tx)
{
    (void)ctx;
    if (refuse_next > 0) {
        refuse_next--;
        return -1;
    }
    if (n_sent == sizeof sent / sizeof sent[0])
        return -1;
    struct sent *s = &sent[n_sent++];
    s->tx = *tx;
    memcpy(s->packet, tx->packet, tx->len);
    s->tx.packet = s->packet;
    return (int)n_sent; /* handles 1, 2, ... as the Java stub's */
}

static void stub_log(void *ctx, const char *line)
{
    (void)ctx;
    if (verbose)
        printf("  [session] %s\n", line);
}

static void stub_rng(void *ctx, uint8_t *out, size_t n)
{
    (void)ctx;
    for (size_t i = 0; i < n; i++) {
        rng_state = rng_state * 6364136223846793005u + 1442695040888963407u;
        out[i] = (uint8_t)(rng_state >> 56);
    }
}

static bool clock_unset; /* before SNTP: the gateway's unix_time gives 0 */

/* 2026-11-06T12:00:00Z plus the session clock. */
static uint32_t stub_unix(void *ctx)
{
    (void)ctx;
    return clock_unset ? 0 : 1793966400u + now / 1000u;
}

/* Each zone's setpoint and away temperature (0: off in away), and the home
 * state, as the gateway keeps them. */
static uint16_t setpoints[256], away_temps[256];
static bool away;

static void stub_program(void *ctx, uint8_t zone, struct session_program *p)
{
    (void)ctx;
    p->away = away;
    p->on = !away || away_temps[zone] != 0;
    p->setpoint = away ? away_temps[zone] : setpoints[zone] ? setpoints[zone] : SESSION_DEFAULT_SETPOINT;
}

/* The last report handed to the gateway. */
static struct {
    int count;
    uint8_t device[8];
    char path[64];
    struct tado_report r;
} reported;

static void stub_on_report(void *ctx, const uint8_t device[8], const char *path, const struct tado_report *r)
{
    (void)ctx;
    reported.count++;
    memcpy(reported.device, device, 8);
    snprintf(reported.path, sizeof reported.path, "%s", path);
    reported.r = *r;
}

/* The last request the gateway was told of. */
static struct {
    int count;
    uint8_t code;
    char path[64];
    bool answered;
} requests;

static void stub_on_request(void *ctx, const uint8_t device[8], uint8_t code, const char *path, bool answered)
{
    (void)ctx, (void)device;
    requests.count++;
    requests.code = code;
    snprintf(requests.path, sizeof requests.path, "%s", path);
    requests.answered = answered;
}

/* What the gateway does with a new device: the zone its pair command named. */
static int joined_count;
static int join_into_zone = -1;

static void stub_on_joined(void *ctx, const uint8_t device[8])
{
    joined_count++;
    if (join_into_zone >= 0)
        CHECK(session_set_zone(ctx, (uint8_t)join_into_zone, device));
}

/* The gateway's child lock, for every device. */
static bool locked;

static bool stub_locked(void *ctx, const uint8_t device[8])
{
    (void)ctx, (void)device;
    return locked;
}

static const struct session_ops OPS = {.tx = stub_tx,
                                       .log = stub_log,
                                       .rng = stub_rng,
                                       .unix_time = stub_unix,
                                       .program = stub_program,
                                       .on_report = stub_on_report,
                                       .on_request = stub_on_request,
                                       .on_joined = stub_on_joined,
                                       .locked = stub_locked};

static const uint8_t *coordinator(void) { return V("in.coord_eui")->data; }
static const uint8_t *joiner(void) { return V("in.joiner_eui")->data; }

/* A session with its pair window open, as the Java test's JoinSession. */
static void fresh(struct session *s, bool pair_window)
{
    n_sent = 0;
    now = 0;
    rng_state = 1;
    refuse_next = 0;
    clock_unset = false;
    memset(&reported, 0, sizeof reported);
    memset(setpoints, 0, sizeof setpoints);
    memset(away_temps, 0, sizeof away_temps);
    away = false;
    memset(&requests, 0, sizeof requests);
    joined_count = 0;
    join_into_zone = -1;
    struct session_ops ops = OPS;
    ops.ctx = s;
    session_init(s, coordinator(), V("in.network_key")->data, &ops, now);
    if (pair_window)
        session_open_pair_window(s);
}

static void serving_zone11(struct session *s, uint32_t overlay_ms)
{
    fresh(s, false);
    session_set_home(s, 4242, overlay_ms);
    session_set_zone(s, 11, joiner());
}

/* --- events and frames ------------------------------------------------------ */

static uint8_t rx_packet[256];

static struct link_event rx_event(bool pairing_key, bool broadcast, const uint8_t src[8], const uint8_t *packet,
                                  size_t len)
{
    struct link_event ev = {.type = LINK_EV_RX};
    ev.rx.pairing_key = pairing_key;
    ev.rx.broadcast = broadcast;
    ev.rx.rssi = -50;
    memcpy(ev.rx.src, src, 8);
    memcpy(rx_packet, packet, len);
    ev.rx.packet = rx_packet;
    ev.rx.len = len;
    return ev;
}

/* IPHC: TF elided, NH inline (ICMPv6), hop limit 255, src from L2, dst ff02::2. */
static const uint8_t RS[] = {0x7b, 0x3b, 58, 0x02, 133, 0, 0, 0, 0, 0, 0, 0};

static void router_solicitation(struct session *s)
{
    struct link_event ev = rx_event(true, true, joiner(), RS, sizeof RS);
    session_on_event(s, &ev, now);
}

static void from_device(struct session *s, const uint8_t src[8], bool pairing_key, const struct coap_msg *m)
{
    uint8_t coap[256], packet[256];
    size_t n = coap_encode(m, coap, sizeof coap);
    size_t p = lowpan_udp(packet, sizeof packet, src, coordinator(), 5683, 5683, coap, n);
    struct link_event ev = rx_event(pairing_key, false, src, packet, p);
    session_on_event(s, &ev, now);
}

static void from_joiner(struct session *s, bool pairing_key, const struct coap_msg *m)
{
    from_device(s, joiner(), pairing_key, m);
}

static void tx_done(struct session *s, int handle, enum link_tx_result result)
{
    struct link_event ev = {.type = LINK_EV_TX_DONE};
    ev.tx_done.handle = (uint8_t)handle;
    ev.tx_done.result = result;
    session_on_event(s, &ev, now);
}

static void beacon_answered(struct session *s)
{
    struct link_event ev = {.type = LINK_EV_BEACON_ANSWERED};
    memcpy(ev.beacon.joiner, joiner(), 8);
    ev.beacon.request_counter = 16;
    ev.beacon.rssi = -40;
    ev.beacon.beacon_seq = 0x59;
    session_on_event(s, &ev, now);
}

static struct coap_msg msg(enum coap_type type, uint8_t code, uint16_t mid, const char *path)
{
    struct coap_msg m = {.type = type, .code = code, .mid = mid};
    if (path)
        coap_add_path(&m, path);
    return m;
}

static struct coap_msg ack(uint16_t mid, uint8_t code) { return msg(COAP_ACK, code, mid, NULL); }

/* The CoAP message of a sent frame; its options point into sent[i]. */
static struct coap_msg coap_of(size_t i)
{
    struct lowpan_datagram d;
    struct coap_msg m = {0};
    const struct sent *s = &sent[i];
    CHECK(lowpan_parse(s->packet, s->tx.len, coordinator(), s->tx.unicast ? s->tx.dst : NULL, &d) &&
          coap_decode(d.payload, d.payload_len, &m));
    return m;
}

static bool path_of(size_t i, const char *path)
{
    struct coap_msg m = coap_of(i);
    return coap_path_is(&m, path);
}

static bool same_packet(size_t a, size_t b)
{
    return sent[a].tx.len == sent[b].tx.len && memcmp(sent[a].packet, sent[b].packet, sent[a].tx.len) == 0;
}

/* What went to the device: not the periodic Router Advertisements a long wait
 * brings. Returns the index of the n-th unicast in sent[], or -1. */
static int unicast(size_t n)
{
    for (size_t i = 0; i < n_sent; i++)
        if (sent[i].tx.unicast && n-- == 0)
            return (int)i;
    return -1;
}

static size_t unicasts(void)
{
    size_t k = 0;
    for (size_t i = 0; i < n_sent; i++)
        k += sent[i].tx.unicast;
    return k;
}

/* --- the join ------------------------------------------------------------- */

static void walks_a_valve_from_beacon_to_joined(void)
{
    static struct session s;
    fresh(&s, true);
    beacon_answered(&s);
    router_solicitation(&s);

    /* The RA goes twice: network key with Frame Pending, then the pairing key;
     * both behind full trains. */
    CHECK(n_sent == 2);
    CHECK(sent[0].tx.flags == (LINK_TX_FRAME_PENDING | LINK_TX_TRAIN_FULL) && !sent[0].tx.unicast);
    CHECK(sent[1].tx.flags == (LINK_TX_PAIRING_KEY | LINK_TX_TRAIN_FULL) && !sent[1].tx.unicast);
    CHECK(same_packet(0, 1));

    tx_done(&s, 2, LINK_SENT);

    CHECK(n_sent == 3);
    CHECK(sent[2].tx.flags == (LINK_TX_PAIRING_KEY | LINK_TX_TRAIN_FULL) && sent[2].tx.unicast &&
          memcmp(sent[2].tx.dst, joiner(), 8) == 0);
    struct coap_msg m = coap_of(2);
    CHECK(coap_path_is(&m, "d/pair"));
    CHECK(m.payload_len == 18 && memcmp(&m.payload[2], V("in.network_key")->data, 16) == 0);
    CHECK(session_pair_state(&s) == SESSION_PAIR_PAIRING);

    tx_done(&s, 3, LINK_ACKED);
    struct coap_msg a = ack(m.mid, COAP_CODE(2, 4));
    from_joiner(&s, false, &a);
    CHECK(session_pair_state(&s) == SESSION_PAIR_JOINED);
}

static void a_solicitation_within_three_seconds_of_the_last_advertisement_gets_none(void)
{
    static struct session s;
    fresh(&s, true);
    router_solicitation(&s);
    router_solicitation(&s); /* while the first pair is still on air */
    CHECK(n_sent == 2);

    tx_done(&s, 2, LINK_SENT);
    size_t after_pair = n_sent; /* the RA ended, so d/pair followed */
    now += 2000;
    router_solicitation(&s);
    CHECK(n_sent == after_pair);

    now += 2000;
    router_solicitation(&s);
    CHECK(n_sent == after_pair + 2);
}

static void retries_d_pair_with_a_new_mid_and_gives_up_after_the_last_attempt(void)
{
    static struct session s;
    fresh(&s, true);
    beacon_answered(&s);
    router_solicitation(&s);
    tx_done(&s, 2, LINK_SENT);
    uint16_t mids[SESSION_PAIR_ATTEMPTS];
    for (int attempt = 0; attempt < SESSION_PAIR_ATTEMPTS; attempt++) {
        mids[attempt] = coap_of(n_sent - 1).mid;
        tx_done(&s, (int)n_sent, LINK_NO_ACK);
        now += SESSION_PAIR_ANSWER_TIMEOUT_MS;
        session_tick(&s, now);
    }
    CHECK(session_pair_state(&s) == SESSION_PAIR_FAILED);
    bool distinct = true;
    for (int i = 0; i < SESSION_PAIR_ATTEMPTS; i++)
        for (int j = i + 1; j < SESSION_PAIR_ATTEMPTS; j++)
            distinct &= mids[i] != mids[j];
    CHECK(distinct);
}

static void a_late_204_to_an_earlier_attempt_still_counts_as_joined(void)
{
    static struct session s;
    fresh(&s, true);
    beacon_answered(&s);
    router_solicitation(&s);
    tx_done(&s, 2, LINK_SENT);
    uint16_t first = coap_of(2).mid;
    tx_done(&s, 3, LINK_NO_ACK);
    now += SESSION_PAIR_ANSWER_TIMEOUT_MS;
    session_tick(&s, now); /* attempt 2 goes out with a new MID */
    CHECK(coap_of(3).mid != first);

    struct coap_msg a = ack(first, COAP_CODE(2, 4));
    from_joiner(&s, false, &a);
    CHECK(session_pair_state(&s) == SESSION_PAIR_JOINED);
}

static void lost_tx_done_events_do_not_stall_the_join(void)
{
    static struct session s;
    fresh(&s, true);
    beacon_answered(&s);
    router_solicitation(&s);
    CHECK(n_sent == 2);

    now += SESSION_TX_DONE_TIMEOUT_MS; /* the RA's TX_DONE never comes */
    session_tick(&s, now);
    CHECK(n_sent == 3); /* d/pair follows the RA anyway */

    now += SESSION_TX_DONE_TIMEOUT_MS; /* nor does d/pair's */
    session_tick(&s, now);
    now += SESSION_PAIR_ANSWER_TIMEOUT_MS;
    session_tick(&s, now);
    CHECK(n_sent == 4); /* d/pair is retried */
}

/* The CC1312 refusing d/pair (its queue full) must not leave the window stuck:
 * the attempt times out like a lost answer, and the next one goes. */
static void a_refused_d_pair_is_tried_again(void)
{
    static struct session s;
    fresh(&s, true);
    beacon_answered(&s);
    router_solicitation(&s);
    refuse_next = 1;
    tx_done(&s, 2, LINK_SENT); /* the RA ended: d/pair, refused */
    CHECK(n_sent == 2 && session_pair_state(&s) == SESSION_PAIR_PAIRING);
    now += SESSION_PAIR_ANSWER_TIMEOUT_MS;
    session_tick(&s, now);
    CHECK(n_sent == 3 && path_of(2, "d/pair"));
}

/* A refused Router Advertisement is as good as sent: d/pair still follows,
 * and the next solicitation within 3 s gets none. */
static void a_refused_advertisement_still_leads_to_d_pair(void)
{
    static struct session s;
    fresh(&s, true);
    beacon_answered(&s);
    refuse_next = 2; /* both copies of the pair-window RA */
    router_solicitation(&s);
    CHECK(n_sent == 1 && path_of(0, "d/pair"));
    now += 1000;
    router_solicitation(&s);
    CHECK(n_sent == 1);
}

static void an_empty_ack_then_a_separate_204_joins(void)
{
    static struct session s;
    fresh(&s, true);
    beacon_answered(&s);
    router_solicitation(&s);
    tx_done(&s, 2, LINK_SENT);
    uint16_t mid = coap_of(2).mid;

    int joined_before = joined_count;
    struct coap_msg empty = ack(mid, 0);
    from_joiner(&s, false, &empty);
    CHECK(session_pair_state(&s) == SESSION_PAIR_PAIRING); /* the join stays open for the 2.04 */

    struct coap_msg separate = msg(COAP_CON, COAP_CODE(2, 4), 0x7777, NULL);
    from_joiner(&s, false, &separate);
    CHECK(session_pair_state(&s) == SESSION_PAIR_JOINED);
    struct coap_msg confirm = coap_of(3);
    CHECK(confirm.type == COAP_ACK && confirm.code == 0 && confirm.mid == 0x7777); /* or it repeats it */
    CHECK(joined_count == joined_before + 1);
}

static void a_joiner_learned_within_the_advertisement_gap_still_gets_d_pair(void)
{
    static struct session s;
    fresh(&s, true);
    struct link_event other = rx_event(false, true, coordinator(), RS, sizeof RS); /* RS from another node */
    session_on_event(&s, &other, now);
    tx_done(&s, 2, LINK_SENT);
    now += 1000;

    router_solicitation(&s); /* the joiner, under the pairing key, 1 s after the RA */
    CHECK(n_sent == 3 && path_of(2, "d/pair"));
}

/* As the sensor did on the ESP (2026-12-01): its 2.04 never arrived, but 53 ms
 * after d/pair it sent a Router Solicitation under our network key. That frame
 * proves the key as well as the 2.04, so the join ends there and d/pair does
 * not go out again under the pairing key. */
static void a_frame_under_our_network_key_joins_when_the_204_is_lost(void)
{
    static struct session s;
    fresh(&s, true);
    beacon_answered(&s);
    router_solicitation(&s);
    tx_done(&s, 2, LINK_SENT);
    tx_done(&s, 3, LINK_ACKED); /* d/pair reached it; its 2.04 is lost */

    int joined_before = joined_count;
    struct link_event rs = rx_event(false, true, joiner(), RS, sizeof RS);
    session_on_event(&s, &rs, now);
    CHECK(session_pair_state(&s) == SESSION_PAIR_JOINED);
    CHECK(joined_count == joined_before + 1);

    size_t sent_after = n_sent;
    now += SESSION_PAIR_ANSWER_TIMEOUT_MS;
    session_tick(&s, now);
    for (size_t i = sent_after; i < n_sent; i++)
        CHECK(!path_of(i, "d/pair"));
}

/* A frame from another device under the network key proves nothing about the
 * joiner. */
static void another_devices_frame_does_not_end_the_join(void)
{
    static struct session s;
    fresh(&s, true);
    beacon_answered(&s);
    router_solicitation(&s);
    tx_done(&s, 2, LINK_SENT);
    struct link_event rs = rx_event(false, true, coordinator(), RS, sizeof RS);
    session_on_event(&s, &rs, now);
    CHECK(session_pair_state(&s) == SESSION_PAIR_PAIRING);
}

static void an_answer_under_the_pairing_key_means_the_valve_did_not_adopt_our_key(void)
{
    static struct session s;
    fresh(&s, true);
    beacon_answered(&s);
    router_solicitation(&s);
    tx_done(&s, 2, LINK_SENT);
    struct coap_msg a = ack(coap_of(2).mid, COAP_CODE(2, 4));
    from_joiner(&s, true, &a);
    CHECK(session_pair_state(&s) == SESSION_PAIR_FAILED);
}

static void ignores_requests_under_the_pairing_key(void)
{
    static struct session s;
    fresh(&s, true);
    struct coap_msg time = msg(COAP_CON, COAP_GET, 0x0102, "time");
    from_joiner(&s, true, &time);
    CHECK(n_sent == 0 && session_pair_state(&s) != SESSION_PAIR_FAILED);
}

/* --- serving ----------------------------------------------------------------- */

static void serves_a_session_and_the_time_after_the_join(void)
{
    static struct session s;
    fresh(&s, true);
    struct coap_msg auth = msg(COAP_CON, COAP_POST, 0x0101, "auth/token");
    auth.tkl = 1;
    auth.token[0] = 1;
    from_joiner(&s, false, &auth);

    /* Replies go on the device's next channel sample, not behind a 1 s train. */
    CHECK(sent[0].tx.flags == LINK_TX_TRAIN_ANCHORED);
    struct coap_msg a = coap_of(0);
    uint8_t id[8];
    session_id(joiner(), id);
    CHECK(a.type == COAP_ACK && a.mid == 0x0101 && a.payload_len >= 11);
    CHECK(a.payload[0] == 0x02 && a.payload[1] == 0x5e && memcmp(&a.payload[3], id, 8) == 0);
    CHECK_VEC(id, 8, "doc.session_id");

    now = 5000;
    struct coap_msg time = msg(COAP_CON, COAP_GET, 0x0102, "time");
    time.tkl = 1;
    time.token[0] = 2;
    from_joiner(&s, false, &time);
    struct coap_msg t = coap_of(1);
    uint32_t seconds = (uint32_t)t.payload[1] | (uint32_t)t.payload[2] << 8 | (uint32_t)t.payload[3] << 16 |
                       (uint32_t)t.payload[4] << 24;
    CHECK(t.payload_len == 5 && seconds == stub_unix(NULL));
}

static void serving_sends_an_unsolicited_router_advertisement_every_200_to_600_seconds(void)
{
    static struct session s;
    fresh(&s, false);
    now += SESSION_RA_INTERVAL_MIN_MS - 1000;
    session_tick(&s, now);
    CHECK(n_sent == 0);

    now += SESSION_RA_INTERVAL_MAX_MS - SESSION_RA_INTERVAL_MIN_MS + 1000;
    session_tick(&s, now);
    /* One copy under the network key: with no pair window there is no pairing-key copy. */
    CHECK(n_sent == 1 && sent[0].tx.flags == LINK_TX_TRAIN_FULL && !sent[0].tx.unicast);
    struct lowpan_datagram d;
    CHECK(lowpan_parse(sent[0].packet, sent[0].tx.len, coordinator(), NULL, &d) && lowpan_icmp_type(&d) == 134);

    tx_done(&s, 1, LINK_SENT);
    now += SESSION_RA_INTERVAL_MIN_MS - 1000;
    session_tick(&s, now);
    CHECK(n_sent == 1);
    now += SESSION_RA_INTERVAL_MAX_MS - SESSION_RA_INTERVAL_MIN_MS + 1000;
    session_tick(&s, now);
    CHECK(n_sent == 2);
}

static void serving_answers_a_solicitation_under_the_network_key_only(void)
{
    static struct session s;
    fresh(&s, false);
    struct link_event ev = rx_event(false, true, joiner(), RS, sizeof RS);
    session_on_event(&s, &ev, now);
    CHECK(n_sent == 1 && sent[0].tx.flags == LINK_TX_TRAIN_FULL);
}

static void answers_a_repeat_again_when_the_tx_done_of_the_first_answer_was_lost(void)
{
    static struct session s;
    fresh(&s, true);
    static const uint8_t body[] = {0x40, 0x60};
    struct coap_msg put = msg(COAP_CON, COAP_PUT, 0xa340, "z/p");
    put.payload = body;
    put.payload_len = sizeof body;
    from_joiner(&s, false, &put); /* its TX_DONE never comes */
    now += SESSION_TX_DONE_TIMEOUT_MS;
    from_joiner(&s, false, &put);
    CHECK(n_sent == 2 && same_packet(0, 1));
}

static void answers_a_repeated_request_once_while_its_answer_is_on_its_way(void)
{
    static struct session s;
    fresh(&s, true);
    static const uint8_t body[] = {0x40, 0x60};
    struct coap_msg put = msg(COAP_CON, COAP_PUT, 0xa339, "z/p");
    put.payload = body;
    put.payload_len = sizeof body;
    from_joiner(&s, false, &put);
    from_joiner(&s, false, &put); /* the device repeats before our answer lands */
    CHECK(n_sent == 1);

    tx_done(&s, 1, LINK_NO_ACK);
    from_joiner(&s, false, &put); /* it repeats again: the same answer goes again */
    CHECK(n_sent == 2 && same_packet(0, 1));

    struct coap_msg next = put;
    next.mid = 0xa33a;
    from_joiner(&s, false, &next); /* a new MID is a new request */
    CHECK(n_sent == 3 && coap_of(2).mid == 0xa33a);
}

static struct coap_msg get(uint16_t mid, const char *path)
{
    static const uint8_t block = 0x03; /* Block2 0/0/128 */
    struct coap_msg m = msg(COAP_CON, COAP_GET, mid, path);
    coap_add_option(&m, COAP_OPT_BLOCK2, &block, 1);
    return m;
}

/* --- the wall thermostat ---------------------------------------------------- */

static size_t peer_datagram(uint8_t *out, const uint8_t to[8], const struct coap_msg *m);

/* A whole document as a device reads it, block by block (64-byte blocks).
 * False when an answer is not a 2.05. */
static bool read_document(struct session *s, const uint8_t dev[8], const char *path, uint8_t *out, size_t cap,
                          size_t *len)
{
    static uint16_t mid = 0x5000;
    *len = 0;
    for (uint8_t block = 0; block < 16; block++) {
        struct coap_msg m = msg(COAP_CON, COAP_GET, ++mid, path);
        uint8_t b2 = (uint8_t)(block << 4 | 2);
        coap_add_option(&m, COAP_OPT_BLOCK2, &b2, 1);
        size_t before = n_sent;
        from_device(s, dev, false, &m);
        if (n_sent != before + 1)
            return false;
        struct coap_msg c = coap_of(n_sent - 1);
        if (c.code != COAP_CODE(2, 5) || *len + c.payload_len > cap)
            return false;
        memcpy(out + *len, c.payload, c.payload_len);
        *len += c.payload_len;
        const struct coap_option *o = coap_find(&c, COAP_OPT_BLOCK2);
        if (!o || !o->len || !(o->value[o->len - 1] & 0x08))
            return true;
    }
    return false;
}

/* A document without the TLVs whose value is the installation's choice: 02b2
 * (the UTC offset, which ours leave out) and 02b3 (the offline schedule:
 * freedo's installation enables it, ours carry the bridge's 0). */
static size_t without_choices(const uint8_t *doc, size_t len, uint8_t *out)
{
    size_t n = 0;
    for (size_t i = 0; i + 3 <= len;) {
        size_t tl = 3 + doc[i + 2];
        unsigned tag = (unsigned)(doc[i] << 8 | doc[i + 1]);
        if (tag != 0x02b2 && tag != 0x02b3) {
            memcpy(out + n, &doc[i], tl);
            n += tl;
        }
        i += tl;
    }
    return n;
}

static uint16_t module_reported;

static uint16_t stub_module(void *ctx, const uint8_t device[8])
{
    (void)ctx, (void)device;
    return module_reported;
}

/* freedo's installation of golden thermostatMemberInstall: the thermostat
 * owns zone 4 with a valve following it, zone 5 has a valve of its own, and
 * the thermostat is the heat source of circuit 1. */
static void serving_a_thermostat(struct session *s, uint16_t module)
{
    fresh(s, false);
    struct session_ops ops = OPS;
    ops.ctx = s;
    ops.module = stub_module;
    module_reported = module;
    session_init(s, coordinator(), V("in.network_key")->data, &ops, now);
    const uint8_t *h = V("in.thermostat_home_id")->data;
    session_set_home(s, (uint32_t)h[0] << 24 | h[1] << 16 | h[2] << 8 | h[3], SESSION_DEFAULT_OVERLAY_MS);
    struct tado_zone_member four[2] = {{.valve = false}, {.valve = true}}, five = {.valve = true};
    memcpy(four[0].eui, V("in.member_thermostat_eui")->data, 8);
    memcpy(four[1].eui, V("in.member_valve_eui")->data, 8);
    memcpy(five.eui, V("in.member_other_valve_eui")->data, 8);
    CHECK(session_set_zone_members(s, 4, four, 2) && session_set_zone_members(s, 5, &five, 1));
    session_set_heat_source(s, V("in.member_thermostat_eui")->data);
}

/* Every document of that installation as freedo serves it: the thermostat's
 * roles (0x0b in the zone it owns, 0x02 in the other), its module, the
 * valves', and both zone documents with the heat source and circuit 1. */
static void serves_a_thermostat_installation_as_freedo_does(void)
{
    static struct session s;
    serving_a_thermostat(&s, 80);
    const uint8_t *ru = V("in.member_thermostat_eui")->data, *va = V("in.member_valve_eui")->data,
                  *vb = V("in.member_other_valve_eui")->data;
    uint8_t doc[SESSION_MAX_DOCUMENT], want[SESSION_MAX_DOCUMENT];
    size_t n, wn;
    const uint8_t *devs[3] = {ru, va, vb};
    const char *paths[3] = {"d/RU0000000001/config", "d/VA0000000001/config", "d/VA0000000002/config"};
    const char *vecs[3] = {"member.thermostat_config", "member.valve_config", "member.other_valve_config"};
    for (size_t i = 0; i < 3; i++) {
        uint8_t ours[SESSION_MAX_DOCUMENT];
        CHECK(read_document(&s, devs[i], paths[i], doc, sizeof doc, &n));
        size_t on = without_choices(doc, n, ours);
        const struct vec *v = V(vecs[i]);
        wn = without_choices(v->data, v->len, want);
        CHECK_BYTES(ours, on, want, wn);
    }

    char path[48];
    const uint8_t *h = V("in.thermostat_home_id")->data;
    uint32_t home = (uint32_t)h[0] << 24 | h[1] << 16 | h[2] << 8 | h[3];
    snprintf(path, sizeof path, "h/%u/z/4/config", home);
    CHECK(read_document(&s, va, path, doc, sizeof doc, &n));
    CHECK_VEC(doc, n, "member.zone_owned");
    snprintf(path, sizeof path, "h/%u/z/5/config", home);
    CHECK(read_document(&s, ru, path, doc, sizeof doc, &n)); /* the heat source reads every zone */
    CHECK_VEC(doc, n, "member.zone_other");
}

/* Its module is served only when it drives a boiler: 0 (factory reset), 200
 * and 202 (no module, the stub), 112 (the valve's) and 7fff never.
 * It gets a document even in no zone and with none: it holds back every
 * report, hvac/codes with its module included, until d/config is answered. */
static void a_thermostat_gets_a_document_with_a_valid_module_only(void)
{
    static struct session s;
    const uint8_t *ru = V("in.member_thermostat_eui")->data;
    uint8_t doc[SESSION_MAX_DOCUMENT];
    size_t n;
    static const uint16_t refused[] = {0, TADO_VALVE_MODULE, 0x7fff, 200, 202};
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        serving_a_thermostat(&s, refused[i]);
        CHECK(read_document(&s, ru, "d/RU0000000001/config", doc, sizeof doc, &n));
        struct tado_report r;
        CHECK(tado_report_decode(doc, n, &r) && !(r.fields & TADO_MODULE));
    }

    fresh(&s, false);
    session_set_home(&s, 4242, SESSION_DEFAULT_OVERLAY_MS);
    session_set_heat_source(&s, ru);
    CHECK(read_document(&s, ru, "d/RU0000000001/config", doc, sizeof doc, &n));
    uint8_t want[64];
    struct tado_device_doc none = {.shape = TADO_DOC_THERMOSTAT, .home_id = 4242};
    size_t wn = tado_device_document(want, sizeof want, &none);
    CHECK_BYTES(doc, n, want, wn);
    /* A sensor or valve in no zone still waits for one. */
    size_t before = n_sent;
    struct coap_msg m = get(0x0601, "d/VA0000000001/config");
    from_device(&s, V("in.member_valve_eui")->data, false, &m);
    CHECK(n_sent == before);
}

/* Every d/config 2.05 erases the thermostat's config store, its interface
 * module id with it (freedo PROTOCOL.md). So while we hold no id, its first
 * block asked with an ETag (the store it holds, the tado cloud's) gets 2.03
 * with that ETag and no body: it keeps its id, and its report gate opens. One
 * with no ETag holds no store and gets the document; once we hold an id it
 * gets the document with the id, whatever ETag it holds. */
static void a_thermostat_keeps_its_store_while_no_id_is_held(void)
{
    static struct session s;
    const uint8_t *ru = V("in.member_thermostat_eui")->data;
    static const uint8_t cloud_tag[] = {0xc1, 0x0d, 0x5e, 0x7a};
    static const uint16_t none[] = {0, 200, TADO_VALVE_MODULE};
    for (size_t i = 0; i < 3; i++) {
        serving_a_thermostat(&s, none[i]);
        struct coap_msg m = get(0x0701, "d/RU0000000001/config");
        coap_add_option(&m, COAP_OPT_ETAG, cloud_tag, sizeof cloud_tag);
        size_t before = n_sent;
        from_device(&s, ru, false, &m);
        CHECK(n_sent == before + 1);
        struct coap_msg c = coap_of(n_sent - 1);
        const struct coap_option *tag = coap_find(&c, COAP_OPT_ETAG);
        const struct coap_option *b2 = coap_find(&c, COAP_OPT_BLOCK2);
        CHECK(c.code == COAP_CODE(2, 3) && c.payload_len == 0);
        CHECK(b2 && b2->len == 1 && b2->value[0] == 0x03); /* echoed, as freedo */
        CHECK(tag && tag->len == sizeof cloud_tag && memcmp(tag->value, cloud_tag, sizeof cloud_tag) == 0);
    }

    /* A later block of a transfer with an ETag is no store to keep. */
    struct coap_msg later = msg(COAP_CON, COAP_GET, 0x0703, "d/RU0000000001/config");
    static const uint8_t block1 = 0x12;
    coap_add_option(&later, COAP_OPT_ETAG, cloud_tag, sizeof cloud_tag);
    coap_add_option(&later, COAP_OPT_BLOCK2, &block1, 1);
    size_t sent = n_sent;
    from_device(&s, ru, false, &later);
    CHECK(n_sent == sent + 1 && coap_of(n_sent - 1).code == COAP_CODE(2, 5));

    /* With no ETag: the document, without 015d. */
    uint8_t doc[SESSION_MAX_DOCUMENT];
    size_t n;
    struct tado_report r;
    CHECK(read_document(&s, ru, "d/RU0000000001/config", doc, sizeof doc, &n));
    CHECK(tado_report_decode(doc, n, &r) && !(r.fields & TADO_MODULE));

    /* With an id held, the ETag of another store gets the document with it. */
    serving_a_thermostat(&s, 80);
    struct coap_msg m = get(0x0702, "d/RU0000000001/config");
    coap_add_option(&m, COAP_OPT_ETAG, cloud_tag, sizeof cloud_tag);
    size_t before = n_sent;
    from_device(&s, ru, false, &m);
    CHECK(n_sent == before + 1 && coap_of(n_sent - 1).code == COAP_CODE(2, 5));
    CHECK(read_document(&s, ru, "d/RU0000000001/config", doc, sizeof doc, &n));
    CHECK(tado_report_decode(doc, n, &r) && (r.fields & TADO_MODULE) && r.module == 80);
}

/* A flow limit is circuit 1's config: 2040 in centi-C of whole degrees,
 * under its own ETag (2.03 for it); with none the bare 2.05 stays. It moves
 * the thermostat's d/config ETag but not its document: the thermostat reads
 * c/1/config only after a changed d/config (freedo flowETagInput). */
static void a_flow_limit_is_served_and_moves_the_thermostats_etag(void)
{
    static struct session s;
    serving_a_thermostat(&s, 80);
    const uint8_t *ru = V("in.member_thermostat_eui")->data;
    const uint8_t *h = V("in.thermostat_home_id")->data;
    uint32_t home = (uint32_t)h[0] << 24 | h[1] << 16 | h[2] << 8 | h[3];
    char path[48];
    snprintf(path, sizeof path, "h/%u/c/1/config", home);

    struct coap_msg m = get(0x0801, "d/RU0000000001/config");
    from_device(&s, ru, false, &m);
    struct coap_msg c = coap_of(n_sent - 1);
    const struct coap_option *t = coap_find(&c, COAP_OPT_ETAG);
    uint8_t none_tag[TADO_ETAG_LEN], doc_none[SESSION_MAX_DOCUMENT], doc[SESSION_MAX_DOCUMENT];
    CHECK(t && t->len == TADO_ETAG_LEN);
    memcpy(none_tag, t->value, TADO_ETAG_LEN);
    size_t n_none, n;
    CHECK(read_document(&s, ru, "d/RU0000000001/config", doc_none, sizeof doc_none, &n_none));

    session_set_flow_limit(&s, 55);
    m = get(0x0802, "d/RU0000000001/config");
    coap_add_option(&m, COAP_OPT_ETAG, none_tag, sizeof none_tag);
    from_device(&s, ru, false, &m);
    c = coap_of(n_sent - 1);
    t = coap_find(&c, COAP_OPT_ETAG);
    CHECK(c.code == COAP_CODE(2, 5) && t && memcmp(t->value, none_tag, TADO_ETAG_LEN) != 0);
    CHECK(read_document(&s, ru, "d/RU0000000001/config", doc, sizeof doc, &n));
    CHECK_BYTES(doc, n, doc_none, n_none); /* the same document */

    CHECK(read_document(&s, ru, path, doc, sizeof doc, &n));
    static const uint8_t limit55[] = {0x20, 0x40, 0x02, 0x15, 0x7c}; /* 55.00 C */
    CHECK_BYTES(doc, n, limit55, sizeof limit55);
    m = get(0x0803, path);
    c = coap_of(n_sent - 1);
    uint8_t tag[TADO_ETAG_LEN];
    tado_etag(limit55, sizeof limit55, tag);
    coap_add_option(&m, COAP_OPT_ETAG, tag, sizeof tag);
    from_device(&s, ru, false, &m);
    CHECK(coap_of(n_sent - 1).code == COAP_CODE(2, 3));

    session_set_flow_limit(&s, 0);
    m = msg(COAP_CON, COAP_GET, 0x0804, path);
    from_device(&s, ru, false, &m);
    c = coap_of(n_sent - 1);
    CHECK(c.code == COAP_CODE(2, 5) && c.payload_len == 0);
}

/* The largest zone document there is, four valves and the heat source
 * outside them, every EUI byte non-zero (the URIs at their longest), fits the
 * session's buffer. */
static void the_largest_zone_document_fits(void)
{
    struct tado_zone_member m[SESSION_MAX_MEMBERS];
    for (size_t i = 0; i < SESSION_MAX_MEMBERS; i++) {
        m[i].valve = true;
        for (size_t k = 0; k < 8; k++)
            m[i].eui[k] = (uint8_t)(0xa1 + 0x11 * i + k);
    }
    static const uint8_t source[8] = {0xfe, 0xdc, 0xba, 0x98, 0x76, 0xc5, 0x1b, 0x99};
    static uint8_t doc[SESSION_MAX_DOCUMENT];
    size_t n = tado_zone_document(doc, sizeof doc, &(struct tado_zone_doc){.members = m, .n_members = SESSION_MAX_MEMBERS,
                                                                          .heat_source = source, .circuit = TADO_CIRCUIT});
    CHECK(n > 0 && n <= SESSION_MAX_DOCUMENT);
    printf("largest zone document: %zu of %d bytes\n", n, SESSION_MAX_DOCUMENT);
}

/* With no thermostat the zone documents stay as they were: no circuit, no
 * heat source (the documents that ran on the bench). */
static void without_a_thermostat_a_zone_has_no_circuit(void)
{
    static struct session s;
    serving_zone11(&s, SESSION_DEFAULT_OVERLAY_MS);
    uint8_t doc[SESSION_MAX_DOCUMENT], want[SESSION_MAX_DOCUMENT];
    size_t n;
    CHECK(read_document(&s, joiner(), "h/4242/z/11/config", doc, sizeof doc, &n));
    struct tado_zone_member owner = {.valve = false};
    memcpy(owner.eui, joiner(), 8);
    size_t wn = tado_zone_document(want, sizeof want, &(struct tado_zone_doc){.members = &owner, .n_members = 1});
    CHECK_BYTES(doc, n, want, wn);
    CHECK(wn == tado_zone_with_owner(want, sizeof want, joiner()));
}

/* What the thermostat reads besides: its circuit's config gets a bare 2.05
 * (no flow limit served) and a schedule 2.03 (none held), as freedo answers
 * them; its config write is the re-read trigger, freedo's empty PUT. */
static void a_thermostat_gets_its_circuit_schedule_and_reread(void)
{
    static struct session s;
    serving_a_thermostat(&s, 80);
    const uint8_t *ru = V("in.member_thermostat_eui")->data;
    const uint8_t *h = V("in.thermostat_home_id")->data;
    uint32_t home = (uint32_t)h[0] << 24 | h[1] << 16 | h[2] << 8 | h[3];
    char path[48];
    snprintf(path, sizeof path, "h/%u/c/1/config", home);
    struct coap_msg m = msg(COAP_CON, COAP_GET, 0x0701, path);
    from_device(&s, ru, false, &m);
    struct coap_msg c = coap_of(n_sent - 1);
    const struct vec *want = V("member.circuit_config_answer"); /* "2.05", no body */
    CHECK(c.type == COAP_ACK && c.mid == 0x0701 && c.code == COAP_CODE(2, 5) && c.payload_len == 0 &&
          want->len == 4 && memcmp(want->data, "2.05", 4) == 0);

    snprintf(path, sizeof path, "h/%u/z/4/sched", home);
    m = msg(COAP_CON, COAP_GET, 0x0702, path);
    static const uint8_t etag[] = {1, 2, 3, 4};
    coap_add_option(&m, COAP_OPT_ETAG, etag, sizeof etag);
    from_device(&s, ru, false, &m);
    c = coap_of(n_sent - 1);
    want = V("member.sched_answer");
    CHECK(c.code == COAP_CODE(2, 3) && c.payload_len == 0 && want->len == 4 && memcmp(want->data, "2.03", 4) == 0);
    const struct coap_option *o = coap_find(&c, COAP_OPT_ETAG);
    CHECK(o && o->len == 4 && memcmp(o->value, etag, 4) == 0);

    /* The re-read trigger, against freedo's: path, options, no payload. */
    size_t before = n_sent;
    CHECK(session_write_config(&s, ru, TADO_DOC_THERMOSTAT, now) == SESSION_CONFIG_SENT);
    CHECK(n_sent == before + 1 && memcmp(sent[before].tx.dst, ru, 8) == 0);
    struct lowpan_datagram fd, od;
    struct coap_msg f, o2;
    const struct vec *vec = V("config.reread");
    CHECK(lowpan_parse(vec->data, vec->len, V("in.coord_eui")->data, V("in.joiner_eui")->data, &fd) &&
          coap_decode(fd.payload, fd.payload_len, &f));
    CHECK(lowpan_parse(sent[before].packet, sent[before].tx.len, coordinator(), ru, &od) &&
          coap_decode(od.payload, od.payload_len, &o2));
    CHECK(o2.type == f.type && o2.code == f.code && o2.n_options == f.n_options && o2.payload_len == 0 &&
          f.payload_len == 0 && od.src_port == fd.src_port && od.dst_port == fd.dst_port);
    for (size_t i = 0; i < o2.n_options && i < f.n_options; i++)
        CHECK(o2.options[i].number == f.options[i].number && o2.options[i].len == f.options[i].len &&
              memcmp(o2.options[i].value, f.options[i].value, o2.options[i].len) == 0);
}

/* Zone-plane traffic to the heat source is forwarded, though it is no member
 * of the sender's zone: a valve's z/s to it, and its z/cpe back (freedo's
 * frames_69ec: the thermostat is where every zone's z/s goes). */
static void forwards_a_zones_traffic_to_and_from_the_heat_source(void)
{
    static struct session s;
    serving_a_thermostat(&s, 80);
    const uint8_t *ru = V("in.member_thermostat_eui")->data, *vb = V("in.member_other_valve_eui")->data;
    static const uint8_t body[] = {0x61, 0x60, 0x01, 0x01};
    const uint8_t *ends[2][2] = {{vb, ru}, {ru, vb}};
    const char *paths[2] = {"z/s", "z/cpe"};
    for (size_t k = 0; k < 2; k++) {
        const uint8_t *from = ends[k][0], *to = ends[k][1];
        struct coap_msg m = msg(k ? COAP_NON : COAP_CON, COAP_PUT, (uint16_t)(0x0801 + k), paths[k]);
        m.payload = body, m.payload_len = sizeof body;
        uint8_t packet[256];
        size_t pn = peer_datagram(packet, to, &m);
        struct link_event ev = rx_event(false, false, from, packet, pn);
        size_t before = n_sent;
        session_on_event(&s, &ev, now);
        CHECK(n_sent == before + 1 && sent[before].tx.unicast && memcmp(sent[before].tx.dst, to, 8) == 0);
        uint8_t coap[64], iid[16], want[128];
        size_t cn = coap_encode(&m, coap, sizeof coap);
        lowpan_link_local(from, iid);
        size_t wn = lowpan_zone_relay(want, sizeof want, &iid[8], to, 5683, 5683, coap, cn);
        CHECK_BYTES(sent[before].packet, sent[before].tx.len, want, wn); /* unchanged */
        tx_done(&s, (int)n_sent, LINK_ACKED);
    }
}

static void serves_the_installations_devices_their_config_and_zone_document(void)
{
    static struct session s;
    serving_zone11(&s, SESSION_DEFAULT_OVERLAY_MS);
    struct coap_msg m = get(0x0201, "d/VA0000000001/config");
    from_joiner(&s, false, &m);
    struct coap_msg c = coap_of(0);
    uint8_t want[64];
    static const struct tado_zone_role owner11 = {TADO_ROLE_OWNER, 11};
    /* A valve gets the valve's document, with its interface module 112. */
    struct tado_device_doc valve = {.shape = TADO_DOC_VALVE, .home_id = 4242, .module = TADO_VALVE_MODULE,
                                    .roles = &owner11, .n_roles = 1};
    size_t wn = tado_device_document(want, sizeof want, &valve);
    CHECK(c.code == COAP_CODE(2, 5));
    CHECK_BYTES(c.payload, c.payload_len, want, wn);
    /* A sensor the sensor's, without a module. */
    m = get(0x0206, "d/SU0000000001/config");
    from_joiner(&s, false, &m);
    c = coap_of(n_sent - 1);
    wn = tado_device_config(want, sizeof want, 4242, &owner11, 1);
    CHECK_BYTES(c.payload, c.payload_len, want, wn);

    m = get(0x0202, "h/4242/z/11/config");
    from_joiner(&s, false, &m);
    c = coap_of(2);
    CHECK(c.code == COAP_CODE(2, 5) && c.payload_len == 64); /* block 0 of a longer document */

    m = get(0x0205, "h/4242/z/11/s");
    from_joiner(&s, false, &m);
    c = coap_of(3);
    wn = home_state(want, sizeof want, SESSION_DEFAULT_SETPOINT, -1);
    CHECK_BYTES(c.payload, c.payload_len, want, wn);

    m = get(0x0203, "h/4242/z/12/config");
    from_joiner(&s, false, &m);
    m = get(0x0204, "h/1/z/11/config");
    from_joiner(&s, false, &m);
    CHECK(n_sent == 4); /* no zone 12, no home 1: not ours to answer */
}

/* A valve reads its child lock after its config, as Block2 0/0/128; with no
 * lock setting it reads unlocked, as every captured valve's 0290=00. */
static void serves_a_valve_its_child_lock(void)
{
    static struct session s;
    serving_zone11(&s, SESSION_DEFAULT_OVERLAY_MS);
    struct coap_msg m = get(0x0301, "d/VA9876543210/lock");
    static const uint8_t block0_128 = 0x03;
    coap_add_option(&m, COAP_OPT_BLOCK2, &block0_128, 1);
    from_joiner(&s, false, &m);
    struct coap_msg c = coap_of(0);
    static const uint8_t unlocked[] = {0x02, 0x90, 0x01, 0x00};
    CHECK(n_sent == 1 && c.code == COAP_CODE(2, 5) && c.mid == 0x0301);
    CHECK_BYTES(c.payload, c.payload_len, unlocked, sizeof unlocked);
    CHECK(coap_find(&c, COAP_OPT_ETAG) != NULL && coap_find(&c, COAP_OPT_BLOCK2) != NULL);
}

/* The lock write: on the valve's sample, the newest value once the frame on
 * the CC1312 left, a 2.04 takes it and a refusal ends it; served from then on. */
static void writes_a_valves_child_lock(void)
{
    static struct session s;
    serving_zone11(&s, SESSION_DEFAULT_OVERLAY_MS);
    static const uint8_t on[] = {0x02, 0x90, 0x01, 0x01}, off[] = {0x02, 0x90, 0x01, 0x00};
    locked = true;
    CHECK(session_write_lock(&s, joiner(), now));
    struct coap_msg w = coap_of(0);
    CHECK(n_sent == 1 && sent[0].tx.flags == LINK_TX_TRAIN_ANCHORED && memcmp(sent[0].tx.dst, joiner(), 8) == 0);
    CHECK(w.type == COAP_CON && w.code == COAP_PUT && coap_path_is(&w, "d/lock"));
    CHECK_BYTES(w.payload, w.payload_len, on, sizeof on);

    /* Unlocked again while that frame waits for the sample: the newest goes,
     * under a new MID, once it left. */
    locked = false;
    CHECK(session_write_lock(&s, joiner(), now) && n_sent == 1);
    struct coap_msg late = ack(w.mid, COAP_CODE(2, 4));
    from_joiner(&s, false, &late);
    tx_done(&s, 1, LINK_ACKED);
    CHECK(n_sent == 2);
    struct coap_msg w2 = coap_of(1);
    CHECK(w2.mid != w.mid);
    CHECK_BYTES(w2.payload, w2.payload_len, off, sizeof off);
    struct coap_msg a = ack(w2.mid, COAP_CODE(2, 4));
    from_joiner(&s, false, &a);
    tx_done(&s, 2, LINK_ACKED);
    now += SESSION_WRITE_TIMEOUT_MS;
    session_tick(&s, now);
    CHECK(n_sent == 2); /* taken: no repeat */

    /* A 4.04 (no lock on this device) ends it too. */
    locked = true;
    CHECK(session_write_lock(&s, joiner(), now) && n_sent == 3);
    struct coap_msg nf = ack(coap_of(2).mid, COAP_CODE(4, 4));
    from_joiner(&s, false, &nf);
    tx_done(&s, 3, LINK_ACKED);
    now += SESSION_WRITE_TIMEOUT_MS;
    session_tick(&s, now);
    CHECK(n_sent == 3);

    /* What a valve reads now is the lock. */
    struct coap_msg m = get(0x0302, "d/VA9876543210/lock");
    from_joiner(&s, false, &m);
    struct coap_msg c = coap_of(3);
    CHECK_BYTES(c.payload, c.payload_len, on, sizeof on);
    locked = false;
}

/* No ACK: repeated, then given up; one slot per device, and a full table
 * says so. */
static void a_lock_write_without_an_ack_gives_up(void)
{
    static struct session s;
    serving_zone11(&s, SESSION_DEFAULT_OVERLAY_MS);
    CHECK(session_write_lock(&s, joiner(), now));
    for (int i = 1; i < SESSION_WRITE_ATTEMPTS; i++) {
        tx_done(&s, (int)n_sent, LINK_NO_ACK);
        now += SESSION_WRITE_TIMEOUT_MS;
        session_tick(&s, now);
    }
    CHECK(n_sent == SESSION_WRITE_ATTEMPTS);
    tx_done(&s, (int)n_sent, LINK_NO_ACK);
    now += SESSION_WRITE_TIMEOUT_MS;
    session_tick(&s, now);
    CHECK(n_sent == SESSION_WRITE_ATTEMPTS); /* given up */

    uint8_t other[8];
    memcpy(other, joiner(), 8);
    for (int i = 0; i < SESSION_MAX_DEVICE_WRITES; i++) {
        other[0] = (uint8_t)(0x10 + i);
        CHECK(session_write_lock(&s, other, now));
    }
    other[0] = 0x20;
    CHECK(!session_write_lock(&s, other, now));
}

/* Fetches and config writes to many devices leave the last slot to a lock
 * or a reboot; a device's newer fetch replaces its own. */
static void bulk_writes_leave_a_slot_free(void)
{
    static struct session s;
    serving_zone11(&s, SESSION_DEFAULT_OVERLAY_MS);
    uint8_t dev[8];
    memcpy(dev, joiner(), 8);
    for (int i = 0; i < SESSION_MAX_DEVICE_WRITES - 1; i++) {
        dev[0] = (uint8_t)(0x10 + i);
        CHECK(session_fetch_schedule(&s, dev, now));
    }
    CHECK(session_fetch_schedule(&s, dev, now)); /* the last one again: its own slot */
    dev[0] = 0x30;
    CHECK(!session_fetch_schedule(&s, dev, now));
    CHECK(session_write_config(&s, joiner(), TADO_DOC_VALVE, now) == SESSION_CONFIG_BUSY);
    CHECK(session_write_lock(&s, dev, now));
}

/* --- the zone plane ---------------------------------------------------------- */

static const uint8_t PEER[8] = {0x87, 0x65, 0x43, 0x21, 0x07, 0xc5, 0x1b, 0x00};
static const uint8_t OLD_BRIDGE[8] = {0x11, 0x22, 0x33, 0x44, 0x07, 0xc5, 0x1b, 0x00};

/* Zone 11 owned by the joiner, zone 12 by PEER. */
static void serving_two_zones(struct session *s)
{
    serving_zone11(s, SESSION_DEFAULT_OVERLAY_MS);
    session_set_zone(s, 12, PEER);
}

/* What the joiner sends a peer, as the sensor did on 2026-11-17: IPHC 7e f5,
 * context 0, the peer's interface id inline, the source from L2. */
static size_t peer_datagram(uint8_t *out, const uint8_t to[8], const struct coap_msg *m)
{
    uint8_t a[16];
    lowpan_link_local(to, a);
    out[0] = 0x7e, out[1] = 0xf5, out[2] = 0x00;
    memcpy(&out[3], &a[8], 8);
    out[11] = 0xf0, out[12] = 0x16, out[13] = 0x33, out[14] = 0x16, out[15] = 0x33, out[16] = out[17] = 0;
    return 18 + coap_encode(m, &out[18], 200);
}

static void to_peer(struct session *s, const uint8_t to[8], const struct coap_msg *m)
{
    uint8_t packet[256];
    size_t n = peer_datagram(packet, to, m);
    struct link_event ev = rx_event(false, false, joiner(), packet, n);
    session_on_event(s, &ev, now);
}

static const uint8_t ZP[] = {0x40, 0x60, 0x02, 0x07, 0xd8, 0x40, 0xa0, 0x01, 0x00};

/* Addressed to a peer we serve: forwarded unchanged on the peer's sample, the
 * author's id its source; no answer, no report. Addressed to an address we
 * do not serve (the bridge it knew): ours, as before. */
static void forwards_a_zone_datagram_to_its_peer(void)
{
    static struct session s;
    serving_two_zones(&s);
    struct coap_msg m = msg(COAP_CON, COAP_PUT, 0x0901, "z/p");
    m.payload = ZP;
    m.payload_len = sizeof ZP;
    int reports = reported.count;
    to_peer(&s, PEER, &m);
    CHECK(n_sent == 1 && sent[0].tx.unicast && memcmp(sent[0].tx.dst, PEER, 8) == 0);
    CHECK(sent[0].tx.flags == LINK_TX_TRAIN_ANCHORED && reported.count == reports);
    uint8_t coap[64], iid[16], want[128];
    size_t cn = coap_encode(&m, coap, sizeof coap);
    lowpan_link_local(joiner(), iid);
    size_t wn = lowpan_zone_relay(want, sizeof want, &iid[8], PEER, 5683, 5683, coap, cn);
    CHECK_BYTES(sent[0].packet, sent[0].tx.len, want, wn);

    m.mid = 0x0902;
    to_peer(&s, OLD_BRIDGE, &m);
    CHECK(n_sent == 2 && memcmp(sent[1].tx.dst, joiner(), 8) == 0 && coap_of(1).code == COAP_CODE(2, 4));
    CHECK(reported.count == reports + 1);

    /* Under the pairing key, which anyone may know, or from a device that is
     * no member of ours: never forwarded to the peer. */
    uint8_t packet[256];
    m.mid = 0x0903;
    size_t pn = peer_datagram(packet, PEER, &m);
    struct link_event ev = rx_event(true, false, joiner(), packet, pn);
    session_on_event(&s, &ev, now);
    static const uint8_t stranger[8] = {0x77, 0x01, 0x02, 0x03, 0x04, 0xc5, 0x1b, 0x00};
    ev = rx_event(false, false, stranger, packet, pn);
    session_on_event(&s, &ev, now);
    for (size_t i = 2; i < n_sent; i++)
        CHECK(memcmp(sent[i].tx.dst, PEER, 8) != 0);
}

/* The forward queue: one hop per peer on the air; its author's repeat
 * collapses; a newer value of the same resource replaces one not sent yet;
 * an ACK goes ahead; a hop that waits too long is dropped. */
static void the_forward_queue_keeps_the_newest_and_puts_acks_first(void)
{
    static struct session s;
    serving_two_zones(&s);
    struct coap_msg a = msg(COAP_CON, COAP_PUT, 0x0a01, "z/p");
    a.payload = ZP;
    a.payload_len = sizeof ZP;
    to_peer(&s, PEER, &a);
    CHECK(n_sent == 1);
    to_peer(&s, PEER, &a); /* its retransmission */
    struct coap_msg b = msg(COAP_CON, COAP_PUT, 0x0a02, "z/s");
    to_peer(&s, PEER, &b);
    struct coap_msg b2 = msg(COAP_CON, COAP_PUT, 0x0a03, "z/s"); /* newer state of z/s */
    to_peer(&s, PEER, &b2);
    struct coap_msg empty = ack(0x5555, 0); /* the joiner's ACK to something of PEER's */
    to_peer(&s, PEER, &empty);
    CHECK(n_sent == 1); /* PEER has one on the air */

    tx_done(&s, 1, LINK_ACKED);
    CHECK(n_sent == 2 && coap_of(1).type == COAP_ACK && coap_of(1).mid == 0x5555); /* the ACK first */
    tx_done(&s, 2, LINK_ACKED);
    CHECK(n_sent == 3 && coap_of(2).mid == 0x0a03); /* the newest z/s; 0x0a02 replaced */
    tx_done(&s, 3, LINK_ACKED);
    CHECK(n_sent == 3); /* nothing else: the repeat collapsed */

    struct coap_msg c = msg(COAP_CON, COAP_PUT, 0x0a04, "z/p");
    to_peer(&s, PEER, &c);
    struct coap_msg d = msg(COAP_CON, COAP_PUT, 0x0a05, "z/s");
    to_peer(&s, PEER, &d);
    CHECK(n_sent == 4);
    now += SESSION_TX_DONE_TIMEOUT_MS; /* its TX_DONE is lost: the next one goes */
    session_tick(&s, now);
    CHECK(n_sent == 5 && coap_of(4).mid == 0x0a05);
    struct coap_msg e = msg(COAP_CON, COAP_PUT, 0x0a06, "z/cpe");
    to_peer(&s, PEER, &e); /* waits behind 0x0a05, whose TX_DONE never comes either */
    now += SESSION_HOP_LIFETIME_MS;
    session_tick(&s, now);
    CHECK(n_sent == 5); /* waited too long: dropped */
}

/* --- ICMPv6 ------------------------------------------------------------------ */

/* msg with its ICMPv6 checksum for src -> dst. */
static void icmp_sum(uint8_t *msg, size_t len, const uint8_t src[16], const uint8_t dst[16])
{
    msg[2] = msg[3] = 0;
    uint16_t ck = lowpan_checksum(src, dst, LOWPAN_NH_ICMPV6, msg, len);
    msg[2] = (uint8_t)(ck >> 8);
    msg[3] = (uint8_t)ck;
}

/* An Echo Request to us (the sensor's, 2026-11-17: id 4040, seq 0708) gets an
 * Echo Reply with the same identifier and sequence, on its sample; the type
 * is the only change, so the checksum drops by 0x0100 (freedo icmp_test.go).
 * A bad checksum or an Echo Reply gets nothing. */
static void answers_an_echo_request(void)
{
    static struct session s;
    serving_zone11(&s, SESSION_DEFAULT_OVERLAY_MS);
    uint8_t dev[16], self[16];
    lowpan_link_local(joiner(), dev);
    lowpan_link_local(coordinator(), self);
    uint8_t req[11] = {0x7a, 0x33, 58, 128, 0, 0, 0, 0x40, 0x40, 0x07, 0x08};
    icmp_sum(&req[3], 8, dev, self);
    struct link_event ev = rx_event(false, false, joiner(), req, sizeof req);
    session_on_event(&s, &ev, now);
    CHECK(n_sent == 1 && memcmp(sent[0].tx.dst, joiner(), 8) == 0 && sent[0].tx.flags == LINK_TX_TRAIN_ANCHORED);
    const uint8_t *r = sent[0].packet;
    CHECK(sent[0].tx.len == 11 && r[0] == 0x7a && r[1] == 0x33 && r[2] == 58 && r[3] == 129 && r[4] == 0);
    CHECK(memcmp(&r[7], &req[7], 4) == 0);
    CHECK((uint16_t)((req[5] << 8 | req[6]) - (r[5] << 8 | r[6])) == 0x0100);

    req[6] ^= 1; /* a bad checksum */
    ev = rx_event(false, false, joiner(), req, sizeof req);
    session_on_event(&s, &ev, now);
    uint8_t reply[11] = {0x7a, 0x33, 58, 129, 0, 0, 0, 0x40, 0x40, 0x07, 0x08};
    icmp_sum(&reply[3], 8, dev, self);
    ev = rx_event(false, false, joiner(), reply, sizeof reply);
    session_on_event(&s, &ev, now);
    CHECK(n_sent == 1);
}

/* What a valve broadcasts after pairing: a Neighbor Solicitation for target,
 * to its solicited-node group (7b 39, as the pairing capture holds it). */
static size_t neighbor_solicitation(uint8_t *out, const uint8_t target[16])
{
    uint8_t dev[16], group[16] = {0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01, 0xff, target[13], target[14], target[15]};
    lowpan_link_local(joiner(), dev);
    size_t i = 0;
    out[i++] = 0x7b, out[i++] = 0x39, out[i++] = 58, out[i++] = 0x02, out[i++] = 0x01, out[i++] = 0xff;
    memcpy(&out[i], &target[13], 3);
    i += 3;
    uint8_t *msg = &out[i];
    memset(msg, 0, 40);
    msg[0] = 135;
    memcpy(&msg[8], target, 16);
    msg[24] = 1, msg[25] = 2;
    for (int k = 0; k < 8; k++)
        msg[26 + k] = joiner()[7 - k];
    icmp_sum(msg, 40, dev, group);
    return i + 40;
}

/* A Neighbor Solicitation for our address gets the Neighbor Advertisement
 * the bridge sends: R, S, O, our address, our EUI as target link-layer
 * address, hop limit 255, addresses elided (freedo icmp_test.go). One for
 * another address gets none. */
static void answers_a_neighbor_solicitation_for_us_only(void)
{
    static struct session s;
    serving_zone11(&s, SESSION_DEFAULT_OVERLAY_MS);
    uint8_t self[16], dev[16], ns[64];
    lowpan_link_local(coordinator(), self);
    lowpan_link_local(joiner(), dev);
    size_t n = neighbor_solicitation(ns, self);
    struct link_event ev = rx_event(false, true, joiner(), ns, n);
    session_on_event(&s, &ev, now);
    CHECK(n_sent == 1 && memcmp(sent[0].tx.dst, joiner(), 8) == 0);
    uint8_t want[43] = {0x7b, 0x33, 58, 136, 0, 0, 0, 0xe0, 0, 0, 0};
    memcpy(&want[11], self, 16);
    want[27] = 2, want[28] = 2;
    for (int k = 0; k < 8; k++)
        want[29 + k] = coordinator()[7 - k];
    icmp_sum(&want[3], 40, self, dev);
    CHECK_BYTES(sent[0].packet, sent[0].tx.len, want, sizeof want);

    uint8_t other[16];
    lowpan_link_local(PEER, other);
    n = neighbor_solicitation(ns, other);
    ev = rx_event(false, true, joiner(), ns, n);
    session_on_event(&s, &ev, now);
    CHECK(n_sent == 1);
}

/* The checksum is checked at any length: a solicitation with more options
 * than 64 bytes is answered when sound and dropped when one byte is off. */
static void checks_the_sum_of_a_long_neighbor_solicitation(void)
{
    static struct session s;
    serving_zone11(&s, SESSION_DEFAULT_OVERLAY_MS);
    uint8_t self[16], dev[16], ns[128];
    lowpan_link_local(coordinator(), self);
    lowpan_link_local(joiner(), dev);
    size_t n = neighbor_solicitation(ns, self);
    uint8_t group[16] = {0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01, 0xff, self[13], self[14], self[15]};
    uint8_t *msg = &ns[n - 40];
    memset(&ns[n], 0, 40); /* five more 8-byte options of an unknown type 99 */
    for (int k = 0; k < 5; k++)
        ns[n + 8 * k] = 99, ns[n + 8 * k + 1] = 1;
    icmp_sum(msg, 80, dev, group);
    struct link_event ev = rx_event(false, true, joiner(), ns, n + 40);
    session_on_event(&s, &ev, now);
    CHECK(n_sent == 1);
    msg[70] ^= 1;
    ev = rx_event(false, true, joiner(), ns, n + 40);
    session_on_event(&s, &ev, now);
    CHECK(n_sent == 1);
}

static void answers_a_fragmented_report_with_204(void)
{
    static struct session s;
    fresh(&s, true);
    static const uint8_t body[40] = {0};
    struct coap_msg put = msg(COAP_CON, COAP_PUT, 0xa302, "d/SU0000000001/fw/state");
    put.tkl = 1;
    put.token[0] = 7;
    put.payload = body;
    put.payload_len = sizeof body;
    uint8_t coap[128], packet[160];
    size_t cn = coap_encode(&put, coap, sizeof coap);
    size_t pn = lowpan_udp(packet, sizeof packet, joiner(), coordinator(), 5683, 5683, coap, cn);
    /* RFC 4944: FRAG1 holds the 9 compressed header bytes (48 uncompressed) and
     * 16 CoAP bytes, so the FRAGN starts at offset 64 (8 x 8). */
    size_t size = 48 + pn - 9;
    uint8_t f1[4 + 25], fn[5 + 160];
    f1[0] = (uint8_t)(0xc0 | size >> 8);
    f1[1] = (uint8_t)size;
    f1[2] = 0;
    f1[3] = 5;
    memcpy(&f1[4], packet, 25);
    fn[0] = (uint8_t)(0xe0 | size >> 8);
    fn[1] = (uint8_t)size;
    fn[2] = 0;
    fn[3] = 5;
    fn[4] = 8;
    memcpy(&fn[5], &packet[25], pn - 25);

    struct link_event e1 = rx_event(false, false, joiner(), f1, sizeof f1);
    session_on_event(&s, &e1, now);
    CHECK(n_sent == 0);
    struct link_event e2 = rx_event(false, false, joiner(), fn, 5 + pn - 25);
    session_on_event(&s, &e2, now);

    struct coap_msg a = coap_of(0);
    CHECK(a.type == COAP_ACK && a.code == COAP_CODE(2, 4) && a.mid == 0xa302 && a.tkl == 1 && a.token[0] == 7);
}

/* One session serves and pairs at once: a pair window on top of a served
 * installation leaves the owner served, and the joiner's own reports answered. */
static void a_pair_window_does_not_interrupt_serving(void)
{
    static struct session s;
    serving_zone11(&s, SESSION_DEFAULT_OVERLAY_MS);
    uint8_t newcomer[8];
    memcpy(newcomer, joiner(), 8);
    newcomer[0] ^= 2;
    session_open_pair_window(&s);
    struct link_event b = {.type = LINK_EV_BEACON_ANSWERED};
    memcpy(b.beacon.joiner, newcomer, 8);
    session_on_event(&s, &b, now);
    struct link_event rs = rx_event(true, true, newcomer, RS, sizeof RS);
    session_on_event(&s, &rs, now);
    tx_done(&s, 2, LINK_SENT); /* the RA ended: d/pair to the newcomer */
    CHECK(session_pair_state(&s) == SESSION_PAIR_PAIRING && path_of(2, "d/pair"));

    /* The owner of zone 11 reads its state as usual, on its own sample. */
    struct coap_msg m = get(0x0401, "h/4242/z/11/s");
    from_joiner(&s, false, &m);
    CHECK(n_sent == 4 && sent[3].tx.flags == LINK_TX_TRAIN_ANCHORED && coap_of(3).code == COAP_CODE(2, 5));

    /* A report from the newcomer under the network key while d/pair waits: a
     * request with a token, not a pair answer. It gets its 2.04, and as a
     * frame under our key it ends the join. */
    static const uint8_t body[] = {0x40, 0x60, 0x02, 0x07, 0x08};
    struct coap_msg report = msg(COAP_CON, COAP_PUT, 0x0402, "z/p");
    report.tkl = 1;
    report.token[0] = 9;
    report.payload = body;
    report.payload_len = sizeof body;
    from_device(&s, newcomer, false, &report);
    CHECK(n_sent == 5 && coap_of(4).code == COAP_CODE(2, 4) && coap_of(4).mid == 0x0402);
    CHECK(session_pair_state(&s) == SESSION_PAIR_JOINED);
}

/* --- device overlays -------------------------------------------------------- */

/* The device's report of a setpoint set on it, as the sensor sent it. */
static struct coap_msg overlay_put(uint16_t mid, const char *zone_path, const uint8_t *body, size_t len)
{
    struct coap_msg m = msg(COAP_CON, COAP_PUT, mid, zone_path);
    m.payload = body;
    m.payload_len = len;
    return m;
}

static const uint8_t OVERLAY_21C[] = {0x62, 0x80, 0x02, 0x08, 0x34, 0x62, 0x40, 0x01, 0x02, 0x62, 0x60, 0x01, 0x01};
static const uint8_t OVERLAY_ENDED[] = {0x62, 0x40, 0x01, 0x00, 0x62, 0x60, 0x01, 0x01};

/* A valve ends its own overlay with DELETE h/<home>/z/<n>/overlay, no body;
 * the open-window report goes to z/<n>/ow. Both get the bridge's 2.05, and
 * the zone is served without the overlay from then on. */
static void a_device_ends_its_overlay_with_delete_and_reports_an_open_window(void)
{
    static struct session s;
    serving_zone11(&s, 3600000u);
    struct coap_msg m = overlay_put(0x0311, "h/4242/z/11/overlay", OVERLAY_21C, sizeof OVERLAY_21C);
    from_joiner(&s, false, &m);
    struct coap_msg del = msg(COAP_CON, COAP_DELETE, 0x0312, "h/4242/z/11/overlay");
    from_joiner(&s, false, &del);
    struct coap_msg a = coap_of(n_sent - 1);
    CHECK(a.code == COAP_CODE(2, 5) && a.mid == 0x0312);
    struct tado_zone_block b;
    CHECK(session_zone_block(&s, 11, now, &b) && !b.overlay);

    struct coap_msg ow = msg(COAP_CON, COAP_PUT, 0x0313, "h/4242/z/11/ow");
    from_joiner(&s, false, &ow);
    a = coap_of(n_sent - 1);
    CHECK(a.code == COAP_CODE(2, 5) && a.mid == 0x0313);
    struct coap_msg closed = msg(COAP_CON, COAP_DELETE, 0x0314, "h/4242/z/11/ow");
    from_joiner(&s, false, &closed);
    a = coap_of(n_sent - 1);
    CHECK(a.code == COAP_CODE(2, 5) && a.mid == 0x0314);

    /* Any other report keeps the default 2.04. */
    struct coap_msg zp = msg(COAP_CON, COAP_PUT, 0x0315, "z/p");
    from_joiner(&s, false, &zp);
    CHECK(coap_of(n_sent - 1).code == COAP_CODE(2, 4));
}

static bool window_held(struct session *s)
{
    struct tado_zone_block b;
    return session_zone_block(s, 11, now, &b) && b.window_open;
}

/* The zone state written to its owner last is want; the owner ACKs it. */
static bool last_zone_write(struct session *s, const struct tado_zone_block *want)
{
    struct coap_msg write = {0};
    size_t at = n_sent;
    while (at > 0 && !coap_path_is(&write, "z/s"))
        if (sent[--at].tx.unicast)
            write = coap_of(at);
    tx_done(s, (int)at + 1, LINK_ACKED); /* the stub's handles are index + 1 */
    uint8_t wanted[64];
    size_t wn = tado_zone_block(wanted, sizeof wanted, want);
    bool ok = write.type == COAP_CON && coap_path_is(&write, "z/s") && write.payload_len == wn &&
              memcmp(write.payload, wanted, wn) == 0;
    struct coap_msg a = ack(write.mid, COAP_CODE(2, 4));
    from_joiner(s, false, &a);
    return ok;
}

/* A member's detector (PUT z/<n>/ow): the zone holds off with 62e0=1,
 * written to its owner at once with no 6440 and the overlay kept, served the
 * same, until the window time (900 s by default) and 5 s more; then 62e0=0. */
static void an_open_window_a_member_detects_holds_the_zone_for_its_window_time(void)
{
    static struct session s;
    serving_zone11(&s, 3600000u);
    struct coap_msg m = overlay_put(0x0331, "h/4242/z/11/overlay", OVERLAY_21C, sizeof OVERLAY_21C);
    from_joiner(&s, false, &m);
    size_t before = unicasts();
    struct coap_msg ow = msg(COAP_CON, COAP_PUT, 0x0332, "h/4242/z/11/ow");
    from_joiner(&s, false, &ow);
    CHECK(unicasts() == before + 2 && coap_of((size_t)unicast(before + 1)).code == COAP_CODE(2, 5));
    struct tado_zone_block open = {.on = true, .setpoint = 1800, .overlay = TADO_OVERLAY_MANUAL, .overlay_on = true,
                                   .overlay_setpoint = 2100, .window_open = true};
    CHECK(last_zone_write(&s, &open) && window_held(&s));
    struct coap_msg get11 = get(0x0333, "h/4242/z/11/s");
    from_joiner(&s, false, &get11);
    uint8_t want[64];
    size_t wn = tado_zone_block(want, sizeof want, &open);
    struct coap_msg st = coap_of((size_t)unicast(unicasts() - 1));
    CHECK_BYTES(st.payload, st.payload_len, want, wn);

    /* Another report of it changes nothing; the time runs from the last. */
    now += 600000u;
    before = unicasts();
    ow.mid = 0x0334;
    from_joiner(&s, false, &ow);
    CHECK(unicasts() == before + 1); /* its 2.05 only */
    now += TADO_WINDOW_S_DEFAULT * 1000u;
    session_tick(&s, now);
    CHECK(unicasts() == before + 1 && window_held(&s));
    now += SESSION_WINDOW_GRACE_MS;
    session_tick(&s, now);
    struct tado_zone_block closed = open;
    closed.window_open = false;
    CHECK(unicasts() == before + 2 && last_zone_write(&s, &closed) && !window_held(&s));
    session_tick(&s, now + 1000);
    CHECK(unicasts() == before + 2);

    /* A member that closes it (DELETE z/<n>/ow) ends it at once; one that is
     * no member of the zone opens nothing. */
    ow.mid = 0x0335;
    from_joiner(&s, false, &ow);
    CHECK(last_zone_write(&s, &open));
    struct coap_msg del = msg(COAP_CON, COAP_DELETE, 0x0336, "h/4242/z/11/ow");
    from_joiner(&s, false, &del);
    CHECK(last_zone_write(&s, &closed));
    struct coap_msg stranger = msg(COAP_CON, COAP_PUT, 0x0337, "h/4242/z/11/ow");
    from_device(&s, PEER, false, &stranger);
    CHECK(!window_held(&s));
}

/* A window told from outside (Home Assistant): open until closed, at most
 * two hours; a close from outside keeps what a member detected, a person's
 * reset ends both. */
static void a_window_told_from_outside_holds_until_closed(void)
{
    static struct session s;
    serving_zone11(&s, 3600000u);
    struct tado_zone_block open = {.on = true, .setpoint = 1800, .window_open = true}, closed = open;
    closed.window_open = false;
    CHECK(!session_window(&s, 12, SESSION_WINDOW_OPEN, now)); /* no such zone */
    CHECK(session_window(&s, 11, SESSION_WINDOW_OPEN, now) && last_zone_write(&s, &open));
    size_t before = unicasts();
    now += SESSION_WINDOW_OUTSIDE_MAX_MS - 1000u;
    CHECK(session_window(&s, 11, SESSION_WINDOW_OPEN, now) && unicasts() == before); /* again: its time restarts */
    now += SESSION_WINDOW_OUTSIDE_MAX_MS - 1000u;
    session_tick(&s, now);
    CHECK(unicasts() == before && window_held(&s));
    now += 1000u;
    session_tick(&s, now);
    CHECK(last_zone_write(&s, &closed)); /* no close came: it ends by itself */

    CHECK(session_window(&s, 11, SESSION_WINDOW_OPEN, now) && last_zone_write(&s, &open));
    struct coap_msg ow = msg(COAP_CON, COAP_PUT, 0x0341, "h/4242/z/11/ow");
    from_joiner(&s, false, &ow);
    before = unicasts();
    CHECK(session_window(&s, 11, SESSION_WINDOW_CLOSED, now) && unicasts() == before && window_held(&s));
    CHECK(session_window(&s, 11, SESSION_WINDOW_RESET, now) && last_zone_write(&s, &closed));
    CHECK(!window_held(&s));

    /* A window that ran out stays over, also when the clock wraps. */
    CHECK(session_window(&s, 11, SESSION_WINDOW_OPEN, now) && last_zone_write(&s, &open));
    now += SESSION_WINDOW_OUTSIDE_MAX_MS;
    session_tick(&s, now);
    CHECK(last_zone_write(&s, &closed));
    before = unicasts();
    now += 0xffffffffu - SESSION_WINDOW_OUTSIDE_MAX_MS + 1000u; /* 2^32 ms after it opened */
    session_tick(&s, now);
    CHECK(unicasts() == before && !window_held(&s));

    /* A window write over a setpoint write not acknowledged yet keeps its
     * 6440; one over an acknowledged write carries none. */
    setpoints[11] = 2000;
    CHECK(session_restate_zone(&s, 11, true, now)); /* a new target: marked */
    tx_done(&s, (int)n_sent, LINK_ACKED);            /* sent, not acknowledged yet */
    struct tado_zone_block marked = {.on = true, .setpoint = 2000, .window_open = true, .marker = true};
    CHECK(session_window(&s, 11, SESSION_WINDOW_OPEN, now) && last_zone_write(&s, &marked));
    marked.window_open = false;
    marked.marker = false;
    CHECK(session_window(&s, 11, SESSION_WINDOW_RESET, now) && last_zone_write(&s, &marked));
}

/* Turned to off on the valve: our valve's PUT of 2026-12-01 (6280=20.00
 * still in it, 6240=2, 6260=0). Served as off: 6260=0 and no 6280. */
static void an_overlay_turned_off_on_the_device_is_served_as_off(void)
{
    static struct session s;
    serving_zone11(&s, 3600000u);
    static const uint8_t off[] = {0x62, 0x80, 0x02, 0x07, 0xd0, 0x62, 0x40, 0x01, 0x02, 0x62, 0x60, 0x01, 0x00};
    struct coap_msg m = overlay_put(0x0321, "h/4242/z/11/overlay", off, sizeof off);
    from_joiner(&s, false, &m);
    struct tado_zone_block b;
    CHECK(session_zone_block(&s, 11, now, &b) && b.overlay == TADO_OVERLAY_MANUAL && !b.overlay_on);
    uint8_t doc[64], want[64];
    size_t n = tado_zone_block(doc, sizeof doc, &b);
    size_t wn = tado_zone_block(want, sizeof want, &(struct tado_zone_block){
        .on = true, .setpoint = SESSION_DEFAULT_SETPOINT, .overlay = TADO_OVERLAY_MANUAL, .overlay_on = false});
    CHECK_BYTES(doc, n, want, wn);
    CHECK(!memmem(doc, n, "\x62\x80", 2)); /* no 6280 */
}

/* Zone 11 with two members: the joiner owns it (a sensor), PEER follows (a
 * valve). The zone document lists both, owner first; each device's d/config
 * carries its role; a member's wheel sets the zone's overlay; zone-plane
 * traffic between them is forwarded; writes go to the owner. */
static void a_zone_with_an_owner_and_a_member(void)
{
    static struct session s;
    fresh(&s, false);
    session_set_home(&s, 4242, SESSION_DEFAULT_OVERLAY_MS);
    struct tado_zone_member m[2] = {{.valve = false}, {.valve = true}};
    memcpy(m[0].eui, joiner(), 8);
    memcpy(m[1].eui, PEER, 8);
    CHECK(session_set_zone_members(&s, 11, m, 2));
    CHECK(!session_set_zone_members(&s, 11, m, 0) && !session_set_zone_members(&s, 11, m, SESSION_MAX_MEMBERS + 1));
    /* A full zone of valves still fits the session's document buffer. */
    struct tado_zone_member full[SESSION_MAX_MEMBERS];
    for (size_t i = 0; i < SESSION_MAX_MEMBERS; i++) {
        full[i] = (struct tado_zone_member){.valve = true};
        memcpy(full[i].eui, PEER, 8);
        full[i].eui[0] = (uint8_t)i;
    }
    uint8_t big[SESSION_MAX_DOCUMENT];
    CHECK(tado_zone_document(big, sizeof big,
                             &(struct tado_zone_doc){.members = full, .n_members = SESSION_MAX_MEMBERS}) > 0);

    struct coap_msg g = get(0x0b01, "h/4242/z/11/config");
    from_joiner(&s, false, &g);
    uint8_t want[512];
    size_t wn = tado_zone_document(want, sizeof want, &(struct tado_zone_doc){.members = m, .n_members = 2});
    struct coap_msg c = coap_of(0);
    CHECK(c.code == COAP_CODE(2, 5) && c.payload_len == 64 && memcmp(c.payload, want, 64) == 0 && wn > 64);

    /* Roles: 0x0d for the owner, 0x05 for the member. */
    g = get(0x0b02, "d/SU0000000001/config");
    from_joiner(&s, false, &g);
    c = coap_of(1);
    static const struct tado_zone_role owner11 = {TADO_ROLE_OWNER, 11}, member11 = {TADO_ROLE_MEMBER, 11};
    wn = tado_device_config(want, sizeof want, 4242, &owner11, 1);
    CHECK_BYTES(c.payload, c.payload_len, want, wn);
    g = get(0x0b03, "d/VA0000000002/config");
    from_device(&s, PEER, false, &g);
    c = coap_of(2);
    struct tado_device_doc v = {.shape = TADO_DOC_VALVE, .home_id = 4242, .module = TADO_VALVE_MODULE,
                                .roles = &member11, .n_roles = 1};
    wn = tado_device_document(want, sizeof want, &v);
    CHECK_BYTES(c.payload, c.payload_len, want, wn);

    /* The member's wheel: the zone's overlay. */
    struct coap_msg o = overlay_put(0x0b04, "h/4242/z/11/overlay", OVERLAY_21C, sizeof OVERLAY_21C);
    from_device(&s, PEER, false, &o);
    struct tado_zone_block b;
    CHECK(session_zone_block(&s, 11, now, &b) && b.overlay && b.overlay_setpoint == 2100);

    /* The owner's z/p to the member: forwarded. */
    size_t before = n_sent;
    struct coap_msg zp = msg(COAP_CON, COAP_PUT, 0x0b05, "z/p");
    to_peer(&s, PEER, &zp);
    CHECK(n_sent == before + 1 && memcmp(sent[before].tx.dst, PEER, 8) == 0);

    /* A write goes to the owner, not the member. */
    setpoints[11] = 2000;
    CHECK(session_restate_zone(&s, 11, true, now)); /* a new target: marked */
    tx_done(&s, (int)n_sent, LINK_ACKED);            /* sent, not acknowledged yet */
    CHECK(memcmp(sent[n_sent - 1].tx.dst, joiner(), 8) == 0);

    /* The same owner with another member list keeps the zone's state; a new
     * owner starts it afresh. */
    CHECK(session_set_zone_members(&s, 11, m, 1));
    CHECK(session_zone(&s, 11)->write.writing);
    struct tado_zone_member swapped[2] = {m[1], m[0]};
    CHECK(session_set_zone_members(&s, 11, swapped, 2));
    CHECK(!session_zone(&s, 11)->write.writing && memcmp(session_zone_owner(session_zone(&s, 11)), PEER, 8) == 0);
}

static void keeps_a_setpoint_set_on_the_device_for_the_overlay_time_then_writes_the_zone_back(void)
{
    static struct session s;
    serving_zone11(&s, 3600000u);
    struct coap_msg m = overlay_put(0x0301, "h/4242/z/11/overlay", OVERLAY_21C, sizeof OVERLAY_21C);
    from_joiner(&s, false, &m);
    struct coap_msg answer = coap_of((size_t)unicast(0));
    CHECK(answer.code == COAP_CODE(2, 5) && answer.payload_len == 0); /* as the bridge answers it */

    now += 59u * 60000u;
    m = get(0x0302, "h/4242/z/11/s");
    from_joiner(&s, false, &m);
    uint8_t want[64];
    size_t wn = home_state(want, sizeof want, 1800, 2100);
    struct coap_msg st = coap_of((size_t)unicast(1));
    CHECK_BYTES(st.payload, st.payload_len, want, wn);

    now += 60000u;
    session_tick(&s, now);
    CHECK(unicasts() == 3);
    int w = unicast(2);
    CHECK(sent[w].tx.flags == LINK_TX_TRAIN_ANCHORED);
    struct coap_msg write = coap_of((size_t)w);
    CHECK(write.type == COAP_CON && write.code == COAP_PUT && coap_path_is(&write, "z/s"));
    const struct coap_option *q = coap_find(&write, COAP_OPT_URI_QUERY);
    CHECK(q && q->len == 5 && memcmp(q->value, "id=11", 5) == 0);
    wn = home_state(want, sizeof want, 1800, -1); /* 6240=0, no 6440 */
    CHECK_BYTES(write.payload, write.payload_len, want, wn);

    m = get(0x0303, "h/4242/z/11/s");
    from_joiner(&s, false, &m);
    st = coap_of((size_t)unicast(3));
    CHECK_BYTES(st.payload, st.payload_len, want, wn);

    struct coap_msg a = ack(write.mid, COAP_CODE(2, 4));
    from_joiner(&s, false, &a);
    now += 60000u;
    session_tick(&s, now);
    CHECK(unicasts() == 4); /* acknowledged: not again */
}

static void repeats_an_unacknowledged_zone_write_under_its_mid_then_gives_up(void)
{
    static struct session s;
    serving_zone11(&s, 60000u);
    struct coap_msg m = overlay_put(0x0311, "h/4242/z/11/overlay", OVERLAY_21C, sizeof OVERLAY_21C);
    from_joiner(&s, false, &m);
    now += 60000u;
    session_tick(&s, now);
    uint16_t mid = coap_of((size_t)unicast(1)).mid;
    for (int i = 0; i < 10; i++) {
        now += SESSION_WRITE_TIMEOUT_MS;
        session_tick(&s, now);
    }
    CHECK(unicasts() == 1 + SESSION_WRITE_ATTEMPTS);
    for (size_t i = 1; i < unicasts(); i++)
        CHECK(coap_of((size_t)unicast(i)).mid == mid);
}

static void an_overlay_the_device_ends_or_that_is_not_its_zone_leaves_nothing_to_write(void)
{
    static struct session s;
    serving_zone11(&s, 60000u);
    struct coap_msg m = overlay_put(0x0321, "h/4242/z/11/overlay", OVERLAY_21C, sizeof OVERLAY_21C);
    from_joiner(&s, false, &m);
    m = overlay_put(0x0322, "h/4242/z/11/overlay", OVERLAY_ENDED, sizeof OVERLAY_ENDED); /* ended on the device */
    from_joiner(&s, false, &m);
    m = overlay_put(0x0323, "h/4242/z/12/overlay", OVERLAY_21C, sizeof OVERLAY_21C); /* not the joiner's zone */
    from_joiner(&s, false, &m);
    uint8_t other[8];
    memcpy(other, joiner(), 8);
    other[0] ^= 1;
    m = overlay_put(0x0324, "h/4242/z/11/overlay", OVERLAY_21C, sizeof OVERLAY_21C); /* zone 11, not its owner */
    from_device(&s, other, false, &m);
    now += 120000u;
    session_tick(&s, now);
    CHECK(unicasts() == 4); /* four 2.04s, no write */

    m = get(0x0325, "h/4242/z/11/s");
    from_joiner(&s, false, &m);
    uint8_t want[64];
    size_t wn = home_state(want, sizeof want, 1800, -1);
    struct coap_msg st = coap_of((size_t)unicast(4));
    CHECK_BYTES(st.payload, st.payload_len, want, wn);
}

static void an_overlay_time_of_zero_keeps_the_devices_setpoint_until_changed(void)
{
    static struct session s;
    serving_zone11(&s, 0);
    struct coap_msg m = overlay_put(0x0331, "h/4242/z/11/overlay", OVERLAY_21C, sizeof OVERLAY_21C);
    from_joiner(&s, false, &m);
    for (int day = 0; day < 30; day++) { /* well past 2^31 ms */
        now += 86400000u;
        session_tick(&s, now);
    }
    m = get(0x0332, "h/4242/z/11/s");
    from_joiner(&s, false, &m);
    CHECK(unicasts() == 2);
    uint8_t want[64];
    size_t wn = home_state(want, sizeof want, 1800, 2100);
    struct coap_msg st = coap_of((size_t)unicast(1));
    CHECK_BYTES(st.payload, st.payload_len, want, wn);
}

/* An overlay time of 2^31 ms or more (25 days) is a time like any other. */
static void a_thirty_day_overlay_lasts_thirty_days(void)
{
    static struct session s;
    serving_zone11(&s, 30u * 86400000u);
    struct coap_msg m = overlay_put(0x0341, "h/4242/z/11/overlay", OVERLAY_21C, sizeof OVERLAY_21C);
    from_joiner(&s, false, &m);
    for (int day = 0; day < 29; day++) {
        now += 86400000u;
        session_tick(&s, now);
    }
    CHECK(unicasts() == 1); /* still running: no write */
    now += 86400000u;
    session_tick(&s, now);
    CHECK(unicasts() == 2 && path_of((size_t)unicast(1), "z/s"));
}

/* The gateway's view of the join: told once, it gives the device the zone the
 * pair command named, and the device's config request is then answered. */
static void a_joined_device_gets_the_zone_the_gateway_gives_it_and_its_config(void)
{
    static struct session s;
    fresh(&s, true);
    session_set_home(&s, 4242, SESSION_DEFAULT_OVERLAY_MS);
    join_into_zone = 3;
    beacon_answered(&s);
    router_solicitation(&s);
    tx_done(&s, 2, LINK_SENT);
    tx_done(&s, 3, LINK_ACKED);
    struct coap_msg a = ack(coap_of(2).mid, COAP_CODE(2, 4));
    from_joiner(&s, false, &a);
    from_joiner(&s, false, &a); /* a repeated 2.04 is not a second join */
    CHECK(session_pair_state(&s) == SESSION_PAIR_JOINED && joined_count == 1);

    struct coap_msg m = get(0x0301, "d/VA0000000001/config");
    from_joiner(&s, false, &m);
    struct coap_msg c = coap_of(n_sent - 1);
    static const struct tado_zone_role owner3 = {TADO_ROLE_OWNER, 3};
    uint8_t want[64];
    struct tado_device_doc valve = {.shape = TADO_DOC_VALVE, .home_id = 4242, .module = TADO_VALVE_MODULE,
                                    .roles = &owner3, .n_roles = 1};
    size_t wn = tado_device_document(want, sizeof want, &valve);
    CHECK(c.code == COAP_CODE(2, 5) && c.mid == 0x0301);
    CHECK_BYTES(c.payload, c.payload_len, want, wn);
}

/* Without a zone a joined device's config request goes unanswered: the
 * gateway must give it one. */
static void a_device_without_a_zone_gets_no_config(void)
{
    static struct session s;
    fresh(&s, false);
    session_set_home(&s, 4242, SESSION_DEFAULT_OVERLAY_MS);
    struct coap_msg m = get(0x0302, "d/VA0000000001/config");
    from_joiner(&s, false, &m);
    CHECK(n_sent == 0);
    /* The gateway hears of it: the device waits for a room. */
    CHECK(requests.count == 1 && requests.code == COAP_GET && !requests.answered);
    CHECK(strcmp(requests.path, "d/VA0000000001/config") == 0);

    session_set_zone(&s, 2, joiner());
    m = get(0x0303, "d/VA0000000001/config");
    from_joiner(&s, false, &m);
    CHECK(n_sent == 1 && requests.count == 2 && requests.answered);

    /* Repeats and requests under the pairing key are not new requests. */
    from_joiner(&s, false, &m);
    m = get(0x0304, "d/VA0000000001/config");
    from_joiner(&s, true, &m);
    CHECK(requests.count == 2);
}

/* The sensor's report as it sent it (docs/SENSOR.md): handed to the gateway
 * decoded, with its device and path, and answered 2.04. */
static void hands_a_decoded_report_to_the_gateway(void)
{
    static struct session s;
    serving_zone11(&s, SESSION_DEFAULT_OVERLAY_MS);
    static const uint8_t sen[] = {0x01, 0x62, 0x02, 0x10, 0x4f, 0x01, 0x2d, 0x02, 0x07, 0x4a, 0x01, 0x2e, 0x02,
                                  0x07, 0x4b, 0x01, 0x35, 0x02, 0x02, 0x35, 0x01, 0x36, 0x01, 0x04};
    struct coap_msg put = msg(COAP_CON, COAP_PUT, 0x0501, "d/SU9876543210/sen");
    put.payload = sen;
    put.payload_len = sizeof sen;
    from_joiner(&s, false, &put);
    CHECK(reported.count == 1 && memcmp(reported.device, joiner(), 8) == 0);
    CHECK(strcmp(reported.path, "d/SU9876543210/sen") == 0);
    CHECK(reported.r.fields == (TADO_BATTERY | TADO_TEMPERATURE | TADO_TEMPERATURE_RAW | TADO_HUMIDITY | TADO_LIGHT));
    CHECK(reported.r.battery_mv == 4175 && reported.r.temperature == 1866 && reported.r.temperature_raw == 1867);
    CHECK(reported.r.humidity == 565 && reported.r.light == 4);
    CHECK(coap_of(0).code == COAP_CODE(2, 4));

    /* A malformed body is still answered (or the device retries), not reported. */
    static const uint8_t torn[] = {0x01, 0x2d, 0x02, 0x07};
    put = msg(COAP_CON, COAP_PUT, 0x0502, "d/SU9876543210/sen");
    put.payload = torn;
    put.payload_len = sizeof torn;
    from_joiner(&s, false, &put);
    CHECK(reported.count == 1 && n_sent == 2 && coap_of(1).code == COAP_CODE(2, 4));

    /* A repeat of an answered report is answered again, not reported twice. */
    put = msg(COAP_CON, COAP_PUT, 0x0501, "d/SU9876543210/sen");
    put.payload = sen;
    put.payload_len = sizeof sen;
    from_joiner(&s, false, &put);
    CHECK(reported.count == 1);
}

/* Before SNTP the clock says 1970: the device would take it, so the request
 * goes unanswered and the device asks again. */
static void leaves_time_unanswered_until_the_clock_is_set(void)
{
    static struct session s;
    fresh(&s, false);
    clock_unset = true;
    struct coap_msg time = msg(COAP_CON, COAP_GET, 0x0601, "time");
    from_joiner(&s, false, &time);
    CHECK(n_sent == 0);

    clock_unset = false;
    time.mid = 0x0602;
    from_joiner(&s, false, &time);
    CHECK(n_sent == 1 && coap_of(0).code == COAP_CODE(2, 5) && coap_of(0).payload_len == 5);
}

/* A setpoint from Home Assistant: the zone state goes to the owner on its
 * sample, ends an overlay set on the device, and is what the zone serves
 * from then on; a 2.05 ACK (a VA01 answers so, freedo) ends it as a 2.04. */
/* A 2.xx to a zone write is the device's word that it holds that state, so
 * the gateway hears it as a z/s report; a refusal is not. */
static void an_acked_zone_write_is_reported_as_the_devices_state(void)
{
    static struct session s;
    serving_zone11(&s, SESSION_DEFAULT_OVERLAY_MS);
    setpoints[11] = 2150;
    CHECK(session_write_zone(&s, 11, now));
    int before = reported.count;
    struct coap_msg refused = ack(coap_of(0).mid, COAP_CODE(4, 0));
    from_joiner(&s, false, &refused);
    CHECK(reported.count == before);

    CHECK(session_write_zone(&s, 11, now));
    tx_done(&s, 1, LINK_ACKED);
    struct coap_msg taken = ack(coap_of(n_sent - 1).mid, COAP_CODE(2, 4));
    from_joiner(&s, false, &taken);
    CHECK(reported.count == before + 1 && strcmp(reported.path, "z/s") == 0);
    CHECK((reported.r.fields & TADO_SETPOINT) && reported.r.setpoint == 2150 && reported.r.on);
    CHECK(memcmp(reported.device, joiner(), 8) == 0);
}

static void writes_a_new_setpoint_to_the_owner(void)
{
    static struct session s;
    serving_zone11(&s, 3600000u);
    struct coap_msg m = overlay_put(0x0601, "h/4242/z/11/overlay", OVERLAY_21C, sizeof OVERLAY_21C);
    from_joiner(&s, false, &m);
    CHECK(!session_write_zone(&s, 12, now)); /* not served */

    setpoints[11] = 2150;
    CHECK(session_write_zone(&s, 11, now));
    int w = unicast(1);
    CHECK(w >= 0 && sent[w].tx.flags == LINK_TX_TRAIN_ANCHORED);
    struct coap_msg write = coap_of((size_t)w);
    CHECK(write.type == COAP_CON && write.code == COAP_PUT && coap_path_is(&write, "z/s"));
    /* It ends the device's overlay: a cancel, with 6440. */
    uint8_t want[64];
    size_t wn = tado_zone_block(want, sizeof want, &(struct tado_zone_block){.on = true, .setpoint = 2150, .marker = true});
    CHECK_BYTES(write.payload, write.payload_len, want, wn);

    /* The zone serves it, without the device's overlay. */
    m = get(0x0602, "h/4242/z/11/s");
    from_joiner(&s, false, &m);
    struct coap_msg st = coap_of((size_t)unicast(2));
    wn = home_state(want, sizeof want, 2150, -1);
    CHECK_BYTES(st.payload, st.payload_len, want, wn);

    struct coap_msg a = ack(write.mid, COAP_CODE(2, 5));
    from_joiner(&s, false, &a);
    now += SESSION_WRITE_TIMEOUT_MS;
    session_tick(&s, now);
    CHECK(unicasts() == 3); /* acknowledged: not again */

    /* A burst of changes while the first frame waits for the device's sample:
     * nothing more is queued; when that frame left, the newest goes, once. */
    setpoints[11] = 1900;
    session_write_zone(&s, 11, now);
    int first = unicast(3);
    setpoints[11] = 1950;
    session_write_zone(&s, 11, now);
    setpoints[11] = 2000;
    session_write_zone(&s, 11, now);
    CHECK(unicasts() == 4);
    tx_done(&s, first + 1, LINK_ACKED); /* handles are index + 1 */
    CHECK(unicasts() == 5);
    struct coap_msg w1 = coap_of((size_t)first), w2 = coap_of((size_t)unicast(4));
    wn = home_state(want, sizeof want, 2000, -1);
    CHECK(w1.mid != w2.mid);
    CHECK_BYTES(w2.payload, w2.payload_len, want, wn);
    struct coap_msg a2 = ack(w2.mid, COAP_CODE(2, 4));
    from_joiner(&s, false, &a2);
    now += SESSION_WRITE_TIMEOUT_MS;
    session_tick(&s, now);
    CHECK(unicasts() == 5); /* the newest was ACKed; the older MID is not repeated */

    /* A lost TX_DONE does not hold the newest back for good. */
    setpoints[11] = 2100;
    session_write_zone(&s, 11, now);
    setpoints[11] = 2200;
    session_write_zone(&s, 11, now);
    CHECK(unicasts() == 6);
    now += SESSION_TX_DONE_TIMEOUT_MS;
    session_tick(&s, now);
    CHECK(unicasts() == 7);
    wn = home_state(want, sizeof want, 2200, -1);
    struct coap_msg w3 = coap_of((size_t)unicast(6));
    CHECK_BYTES(w3.payload, w3.payload_len, want, wn);
}

/* The block of the last write to the device, against what it should be. */
static void last_write_is(const struct tado_zone_block *b)
{
    int w = unicast(unicasts() - 1);
    CHECK(w >= 0);
    struct coap_msg m = coap_of((size_t)w);
    CHECK(m.code == COAP_PUT && coap_path_is(&m, "z/s"));
    uint8_t want[64];
    size_t wn = tado_zone_block(want, sizeof want, b);
    CHECK_BYTES(m.payload, m.payload_len, want, wn);
}

/* Boost: a timer overlay at 25 C, served while it runs, and the return to the
 * program at its end (no marker) or at a cancel (marker). */
static void a_boost_runs_its_time_or_until_cancelled(void)
{
    static struct session s;
    serving_zone11(&s, 3600000u);
    CHECK(session_boost_left_ms(&s, 11, now) == 0); /* none runs */
    CHECK(session_boost(&s, 11, 2500, 1800000u, now));
    CHECK(session_boost_left_ms(&s, 11, now) == 1800000u);
    last_write_is(&(struct tado_zone_block){.on = true, .setpoint = 1800, .overlay = TADO_OVERLAY_TIMER,
                                            .overlay_on = true, .overlay_setpoint = 2500, .marker = true});
    struct coap_msg m = get(0x0701, "h/4242/z/11/s");
    from_joiner(&s, false, &m);
    struct coap_msg st = coap_of((size_t)unicast(unicasts() - 1));
    uint8_t want[64];
    size_t wn = tado_zone_block(want, sizeof want, &(struct tado_zone_block){
        .on = true, .setpoint = 1800, .overlay = TADO_OVERLAY_TIMER, .overlay_on = true, .overlay_setpoint = 2500});
    CHECK_BYTES(st.payload, st.payload_len, want, wn);

    size_t before = unicasts();
    tx_done(&s, (int)n_sent, LINK_ACKED);
    struct coap_msg a = ack(coap_of((size_t)unicast(0)).mid, COAP_CODE(2, 4));
    from_joiner(&s, false, &a);
    now += 1800000u - 1;
    session_tick(&s, now);
    CHECK(unicasts() == before); /* not yet */
    now += 1;
    session_tick(&s, now);
    last_write_is(&(struct tado_zone_block){.on = true, .setpoint = 1800}); /* expiry: no 6440 */

    /* Cancelled before its end. */
    serving_zone11(&s, 3600000u);
    CHECK(session_boost(&s, 11, 2500, 1800000u, now));
    tx_done(&s, (int)n_sent, LINK_ACKED);
    CHECK(session_write_zone(&s, 11, now)); /* a cancel ends it */
    CHECK(session_boost_left_ms(&s, 11, now) == 0);
    last_write_is(&(struct tado_zone_block){.on = true, .setpoint = 1800, .marker = true});
}

/* Home and away: each zone is restated with the program in force. A target
 * that moved is marked; a running overlay is kept, unmarked. */
static void the_switch_to_away_restates_each_zone(void)
{
    static struct session s;
    serving_zone11(&s, 3600000u);
    away = true;
    away_temps[11] = 1500;
    CHECK(session_restate_zone(&s, 11, true, now));
    last_write_is(&(struct tado_zone_block){.away = true, .on = true, .setpoint = 1500, .marker = true});
    tx_done(&s, (int)n_sent, LINK_ACKED);

    away_temps[11] = 0; /* off in away */
    CHECK(session_restate_zone(&s, 11, true, now));
    last_write_is(&(struct tado_zone_block){.away = true, .marker = true});
    tx_done(&s, (int)n_sent, LINK_ACKED);

    /* A setpoint set on the device survives the switch home. */
    struct coap_msg m = overlay_put(0x0801, "h/4242/z/11/overlay", OVERLAY_21C, sizeof OVERLAY_21C);
    from_joiner(&s, false, &m);
    tx_done(&s, (int)n_sent, LINK_ACKED);
    away = false;
    CHECK(session_restate_zone(&s, 11, true, now));
    last_write_is(&(struct tado_zone_block){.on = true, .setpoint = 1800, .overlay = TADO_OVERLAY_MANUAL,
                                            .overlay_on = true, .overlay_setpoint = 2100});
    CHECK(!session_restate_zone(&s, 12, true, now));
}

/* A timer overlay the device reports is kept as a timer, not turned manual. */
static void keeps_the_kind_of_overlay_the_device_reports(void)
{
    static struct session s;
    serving_zone11(&s, 3600000u);
    static const uint8_t timer[] = {0x62, 0x80, 0x02, 0x09, 0xc4, 0x62, 0x40, 0x01, 0x03, 0x62, 0x60, 0x01, 0x01};
    struct coap_msg m = overlay_put(0x0901, "h/4242/z/11/overlay", timer, sizeof timer);
    from_joiner(&s, false, &m);
    CHECK(s.zones[0].overlay && s.zones[0].overlay_kind == TADO_OVERLAY_TIMER);
    CHECK(session_boost_left_ms(&s, 11, now) == 0); /* the device's timer is not our boost */
    m = overlay_put(0x0902, "h/4242/z/11/overlay", OVERLAY_21C, sizeof OVERLAY_21C);
    from_joiner(&s, false, &m);
    CHECK(s.zones[0].overlay_kind == TADO_OVERLAY_MANUAL);
}

/* --- the gateway as a zone's owner (docs/PLAN.md "Virtual devices", phase B) -- */

/* The value of the first TLV with that tag in doc, or NULL. */
static const uint8_t *tlv_of(const uint8_t *doc, size_t len, uint16_t tag, size_t *n)
{
    for (size_t i = 0; i + 3 <= len; i += 3u + doc[i + 2])
        if ((unsigned)(doc[i] << 8 | doc[i + 1]) == tag && i + 3u + doc[i + 2] <= len) {
            *n = doc[i + 2];
            return &doc[i + 3];
        }
    return NULL;
}

static bool tlv_is(const uint8_t *doc, size_t len, uint16_t tag, const char *text)
{
    size_t n;
    const uint8_t *v = tlv_of(doc, len, tag, &n);
    return v && n == strlen(text) && memcmp(v, text, n) == 0;
}

/* The role the device's d/config gives it in zone, or -1. */
static int role_in(const uint8_t *doc, size_t len, uint8_t zone)
{
    for (size_t i = 0; i + 5 <= len; i += 3u + doc[i + 2])
        if (doc[i] == 0x01 && doc[i + 1] == 0x5e && doc[i + 2] == 2 && doc[i + 4] == zone)
            return doc[i + 3];
    return -1;
}

static uint32_t thermostat_home(void)
{
    const uint8_t *h = V("in.thermostat_home_id")->data;
    return (uint32_t)h[0] << 24 | h[1] << 16 | h[2] << 8 | h[3];
}

/* Owned, zone 4's document names the gateway as owner (z/s) and its z4 as
 * the measuring endpoint; no member is elected, the thermostat keeps its
 * heat-source role; zone 5 is untouched. Given back, every document is the
 * one freedo serves again, byte for byte. */
static void an_owned_zone_names_the_gateway_and_elects_none_and_goes_back(void)
{
    static struct session s;
    serving_a_thermostat(&s, 80);
    const uint8_t *ru = V("in.member_thermostat_eui")->data, *va = V("in.member_valve_eui")->data;
    char path[48], base[48], want[64];
    snprintf(path, sizeof path, "h/%u/z/4/config", thermostat_home());
    uint8_t doc[SESSION_MAX_DOCUMENT];
    size_t n;
    CHECK(!session_set_zone_owned(&s, 4, false)); /* not owned: nothing changed */
    CHECK(session_set_zone_owned(&s, 4, true) && !session_set_zone_owned(&s, 4, true));
    CHECK(read_document(&s, va, path, doc, sizeof doc, &n));
    CHECK(tado_zone_uri(base, sizeof base, coordinator()));
    snprintf(want, sizeof want, "%ss", base);
    CHECK(tlv_is(doc, n, 0x63a0, want));
    base[strlen(base) - 2] = '\0';
    snprintf(want, sizeof want, "%sz4", base);
    CHECK(tlv_is(doc, n, 0x6040, want));
    CHECK(read_document(&s, ru, "d/RU0000000001/config", doc, sizeof doc, &n));
    CHECK(role_in(doc, n, 4) == (TADO_ROLE_HEAT_SOURCE | 1) && role_in(doc, n, 5) == TADO_ROLE_HEAT_SOURCE);
    CHECK(read_document(&s, va, "d/VA0000000001/config", doc, sizeof doc, &n));
    CHECK(role_in(doc, n, 4) == TADO_ROLE_MEMBER);
    snprintf(path, sizeof path, "h/%u/z/5/config", thermostat_home());
    CHECK(read_document(&s, ru, path, doc, sizeof doc, &n));
    CHECK_VEC(doc, n, "member.zone_other");

    CHECK(session_set_zone_owned(&s, 4, false));
    snprintf(path, sizeof path, "h/%u/z/4/config", thermostat_home());
    CHECK(read_document(&s, va, path, doc, sizeof doc, &n));
    CHECK_VEC(doc, n, "member.zone_owned");
    uint8_t ours[SESSION_MAX_DOCUMENT], theirs[SESSION_MAX_DOCUMENT];
    CHECK(read_document(&s, ru, "d/RU0000000001/config", doc, sizeof doc, &n));
    size_t on = without_choices(doc, n, ours);
    const struct vec *v = V("member.thermostat_config");
    size_t tn = without_choices(v->data, v->len, theirs);
    CHECK_BYTES(ours, on, theirs, tn);
}

/* The thermostat's d/config ETag moves when a zone it is not in becomes
 * owned (its document stays the same), so it reloads its observe slots. */
static void owning_a_zone_moves_the_thermostats_etag(void)
{
    static struct session s;
    serving_a_thermostat(&s, 80);
    const uint8_t *ru = V("in.member_thermostat_eui")->data;
    uint8_t before[TADO_ETAG_LEN], after[TADO_ETAG_LEN];
    struct coap_msg m = get(0x5101, "d/RU0000000001/config");
    from_device(&s, ru, false, &m);
    struct coap_msg c = coap_of(n_sent - 1);
    const struct coap_option *e = coap_find(&c, COAP_OPT_ETAG);
    CHECK(e && e->len == TADO_ETAG_LEN);
    memcpy(before, e->value, TADO_ETAG_LEN);
    CHECK(session_set_zone_owned(&s, 5, true));
    m = get(0x5102, "d/RU0000000001/config");
    from_device(&s, ru, false, &m);
    c = coap_of(n_sent - 1);
    e = coap_find(&c, COAP_OPT_ETAG);
    CHECK(e && e->len == TADO_ETAG_LEN);
    memcpy(after, e->value, TADO_ETAG_LEN);
    CHECK(memcmp(before, after, TADO_ETAG_LEN) != 0);
}

static struct coap_msg observe_get(uint16_t mid, const char *path, int observe, uint8_t token)
{
    struct coap_msg m = msg(COAP_CON, COAP_GET, mid, path);
    static uint8_t value[2];
    m.tkl = 2;
    m.token[0] = 0xa1, m.token[1] = token;
    if (observe >= 0) {
        value[0] = (uint8_t)observe;
        coap_add_option(&m, COAP_OPT_OBSERVE, value, observe ? 1 : 0);
    }
    return m;
}

static uint32_t observe_of(const struct coap_msg *c, bool *has)
{
    const struct coap_option *o = coap_find(c, COAP_OPT_OBSERVE);
    *has = o != NULL;
    return o ? coap_uint(o) : 0;
}

/* The thermostat registers on z4 and gets the measure as an ACK 2.05 with
 * Observe above 0, Max-Age 1800 and the body a valve owner sends; before any
 * measure it gets no answer; a plain GET gets no Observe. */
static void serves_an_owned_zones_measure_to_an_observer(void)
{
    static struct session s;
    serving_a_thermostat(&s, 80);
    const uint8_t *ru = V("in.member_thermostat_eui")->data, *vb = V("in.member_other_valve_eui")->data;
    CHECK(session_set_zone_owned(&s, 4, true));
    size_t before = n_sent;
    struct coap_msg m = observe_get(0x5201, "z4", 0, 1);
    from_device(&s, ru, false, &m);
    CHECK(n_sent == before); /* no measure yet: unanswered, not a plain 2.05 */

    session_set_zone_measure(&s, 4, true, 2107, 35, 465, now);
    before = n_sent;
    m = observe_get(0x5202, "z4", 0, 1);
    from_device(&s, ru, false, &m);
    CHECK(n_sent == before + 1);
    struct coap_msg c = coap_of(n_sent - 1);
    bool has;
    uint32_t seq = observe_of(&c, &has);
    CHECK(c.type == COAP_ACK && c.code == COAP_CODE(2, 5) && c.mid == 0x5202 && c.tkl == 2 && c.token[1] == 1);
    CHECK(has && seq > 0);
    const struct coap_option *age = coap_find(&c, COAP_OPT_MAX_AGE);
    CHECK(age && coap_uint(age) == 1800);
    static const uint8_t body[] = {0x40, 0x60, 2, 0x08, 0x3b, 0x40, 0xa0, 1, 35, 0x01, 0x35, 2, 0x01, 0xd1};
    CHECK_BYTES(c.payload, c.payload_len, body, sizeof body);

    m = observe_get(0x5203, "z4", -1, 9); /* another token, no Observe */
    from_device(&s, ru, false, &m);
    c = coap_of(n_sent - 1);
    observe_of(&c, &has);
    CHECK(c.code == COAP_CODE(2, 5) && !has);

    before = n_sent;
    m = observe_get(0x5204, "z4", 0, 2); /* a valve of zone 5: not the zone's */
    from_device(&s, vb, false, &m);
    CHECK(n_sent == before || coap_of(n_sent - 1).code != COAP_CODE(2, 5));
}

/* A changed measure is notified to the observer at once, NON under its
 * token with a higher Observe; the same one only after ten minutes; every
 * minute's measure goes to each member as PUT z/p?lid=4. */
static void notifies_observers_and_pushes_to_members(void)
{
    static struct session s;
    serving_a_thermostat(&s, 80);
    const uint8_t *ru = V("in.member_thermostat_eui")->data, *va = V("in.member_valve_eui")->data;
    CHECK(session_set_zone_owned(&s, 4, true));
    session_set_zone_measure(&s, 4, true, 2000, 0, 500, now);
    struct coap_msg m = observe_get(0x5301, "z4", 0, 7);
    from_device(&s, ru, false, &m);
    bool has;
    uint32_t seq = observe_of(&(struct coap_msg){0}, &has);
    struct coap_msg c = coap_of(n_sent - 1);
    seq = observe_of(&c, &has);
    for (int k = 0; k < 16; k++)
        tx_done(&s, k + 1, LINK_ACKED);

    now += 60000;
    size_t before = n_sent;
    session_set_zone_measure(&s, 4, true, 2000, 40, 500, now);
    int notified = 0, pushed_ru = 0, pushed_va = 0;
    for (size_t i = before; i < n_sent; i++) {
        c = coap_of(i);
        if (c.type == COAP_NON) {
            uint32_t v = observe_of(&c, &has);
            CHECK(memcmp(sent[i].tx.dst, ru, 8) == 0 && c.tkl == 2 && c.token[1] == 7 && has && v > seq);
            CHECK(c.payload_len == 14 && c.payload[8] == 40);
            seq = v;
            notified++;
        } else if (c.type == COAP_CON && c.code == COAP_PUT && path_of(i, "z/p")) {
            const struct coap_option *q = coap_find(&c, COAP_OPT_URI_QUERY);
            CHECK(q && q->len == 5 && memcmp(q->value, "lid=4", 5) == 0 && c.tkl == 0);
            pushed_ru += memcmp(sent[i].tx.dst, ru, 8) == 0;
            pushed_va += memcmp(sent[i].tx.dst, va, 8) == 0;
        }
    }
    CHECK(notified == 1 && pushed_ru == 1 && pushed_va == 1);
    for (size_t i = before; i < n_sent; i++)
        tx_done(&s, (int)i + 1, LINK_ACKED);

    now += 60000; /* the same measure: pushed, not notified */
    before = n_sent;
    session_set_zone_measure(&s, 4, true, 2000, 40, 500, now);
    for (size_t i = before; i < n_sent; i++)
        CHECK(coap_of(i).type != COAP_NON);
    CHECK(n_sent == before + 2);
    for (size_t i = before; i < n_sent; i++)
        tx_done(&s, (int)i + 1, LINK_ACKED);

    now += SESSION_NOTIFY_EVERY_MS; /* ten minutes on: notified again */
    before = n_sent;
    session_set_zone_measure(&s, 4, true, 2000, 40, 500, now);
    notified = 0;
    for (size_t i = before; i < n_sent; i++)
        notified += coap_of(i).type == COAP_NON;
    CHECK(notified == 1);

    /* A member's ACK to a push is taken quietly, not as a write's. */
    struct coap_msg a = ack(coap_of(n_sent - 1).mid, COAP_CODE(2, 5));
    before = n_sent;
    from_device(&s, sent[n_sent - 1].tx.dst, false, &a);
    CHECK(n_sent == before);
}

/* Owned, a zone's state goes to every member, each its own write. */
static void an_owned_zones_state_goes_to_every_member(void)
{
    static struct session s;
    serving_a_thermostat(&s, 80);
    const uint8_t *ru = V("in.member_thermostat_eui")->data, *va = V("in.member_valve_eui")->data;
    size_t before = n_sent;
    CHECK(session_write_zone(&s, 4, now));
    CHECK(n_sent == before + 1 && memcmp(sent[before].tx.dst, ru, 8) == 0); /* device-owned: its owner only */
    tx_done(&s, (int)n_sent, LINK_ACKED); /* that frame left */
    CHECK(session_set_zone_owned(&s, 4, true));
    before = n_sent;
    CHECK(session_write_zone(&s, 4, now + 1000));
    bool to_ru = false, to_va = false;
    for (size_t i = before; i < n_sent; i++) {
        CHECK(path_of(i, "z/s"));
        to_ru |= memcmp(sent[i].tx.dst, ru, 8) == 0;
        to_va |= memcmp(sent[i].tx.dst, va, 8) == 0;
    }
    CHECK(to_ru && to_va);
}

/* The registrations go over a restart: the first notification after it is
 * under the same token, above every value sent before. */
static void an_observer_is_kept_over_a_restart(void)
{
    static struct session s;
    serving_a_thermostat(&s, 80);
    const uint8_t *ru = V("in.member_thermostat_eui")->data;
    CHECK(session_set_zone_owned(&s, 4, true));
    session_set_zone_measure(&s, 4, true, 2000, 10, 500, now);
    struct coap_msg m = observe_get(0x5401, "z4", 0, 5);
    from_device(&s, ru, false, &m);
    uint32_t last = 0;
    for (int k = 0; k < 5; k++) { /* a few notifications */
        for (size_t i = 0; i < n_sent; i++)
            tx_done(&s, (int)i + 1, LINK_ACKED);
        now += 60000;
        session_set_zone_measure(&s, 4, true, 2000, (uint8_t)(20 + k), 500, now);
        for (size_t i = 0; i < n_sent; i++) {
            struct coap_msg c = coap_of(i);
            bool has;
            uint32_t v = observe_of(&c, &has);
            if (has && v > last)
                last = v;
        }
    }
    struct session_observer_saved kept[4];
    size_t n = session_observers(&s, kept, 4);
    CHECK(n == 1 && kept[0].zone == 4 && kept[0].seq > last && kept[0].tkl == 2 && kept[0].token[1] == 5);

    serving_a_thermostat(&s, 80); /* the restart */
    CHECK(!session_restore_observer(&s, &kept[0])); /* not owned yet */
    CHECK(session_set_zone_owned(&s, 4, true) && session_restore_observer(&s, &kept[0]));
    size_t before = n_sent;
    session_set_zone_measure(&s, 4, true, 2000, 24, 500, now);
    bool found = false;
    for (size_t i = before; i < n_sent; i++) {
        struct coap_msg c = coap_of(i);
        bool has;
        uint32_t v = observe_of(&c, &has);
        if (c.type == COAP_NON) {
            CHECK(has && v > kept[0].seq - 1 && v > last && c.token[1] == 5);
            found = true;
        }
    }
    CHECK(found);
    /* Given back to its device, the registrations go. */
    CHECK(session_set_zone_owned(&s, 4, false) && session_observers(&s, kept, 4) == 0);
}

/* A registration before any measure is kept, unanswered: the first measure
 * notifies it under its token. A reset of a notification drops it. Every
 * member and the heat source fit. */
static void a_registration_before_the_measure_and_a_reset(void)
{
    static struct session s;
    serving_a_thermostat(&s, 80);
    const uint8_t *ru = V("in.member_thermostat_eui")->data, *va = V("in.member_valve_eui")->data;
    CHECK(session_set_zone_owned(&s, 4, true));
    size_t before = n_sent;
    struct coap_msg m = observe_get(0x5801, "z4", 0, 0x9d);
    from_device(&s, ru, false, &m);
    m = observe_get(0x5802, "z4", 0, 0x11);
    from_device(&s, va, false, &m);
    CHECK(n_sent == before); /* no measure: unanswered */
    struct session_observer_saved kept[8];
    CHECK(session_observers(&s, kept, 8) == 2); /* both kept */
    session_set_zone_measure(&s, 4, true, 2000, 10, 500, now);
    int notified = 0;
    size_t note = 0;
    for (size_t i = before; i < n_sent; i++) {
        struct coap_msg c = coap_of(i);
        if (c.type == COAP_NON && memcmp(sent[i].tx.dst, ru, 8) == 0) {
            CHECK(c.tkl == 2 && c.token[1] == 0x9d);
            note = i;
            notified++;
        }
        notified += c.type == COAP_NON && memcmp(sent[i].tx.dst, va, 8) == 0;
    }
    CHECK(notified == 2);
    /* Registered anew under another token before its reset of that
     * notification lands (seen on air): the new registration stays. */
    uint16_t old_mid = coap_of(note).mid;
    m = observe_get(0x5803, "z4", 0, 0xa5);
    from_device(&s, ru, false, &m);
    struct coap_msg rst = msg(COAP_RST, 0, old_mid, NULL);
    from_device(&s, ru, false, &rst);
    CHECK(session_observers(&s, kept, 8) == 2);
    /* A reset of a notification under its current token drops it. */
    for (size_t i = 0; i < n_sent; i++)
        tx_done(&s, (int)i + 1, LINK_ACKED);
    now += 60000;
    before = n_sent;
    session_set_zone_measure(&s, 4, true, 2000, 30, 500, now);
    note = 0;
    for (size_t i = before; i < n_sent; i++)
        if (coap_of(i).type == COAP_NON && memcmp(sent[i].tx.dst, ru, 8) == 0)
            note = i;
    CHECK(note && coap_of(note).token[1] == 0xa5);
    rst = msg(COAP_RST, 0, coap_of(note).mid, NULL);
    from_device(&s, ru, false, &rst);
    CHECK(session_observers(&s, kept, 8) == 1 && memcmp(kept[0].eui, va, 8) == 0);
}

/* A member reads the owned zone's state at our z/s, as it would at its
 * owner's: the zone's block, 2.05 with Content-Format octets. */
static void a_member_reads_an_owned_zones_state_from_the_gateway(void)
{
    static struct session s;
    serving_a_thermostat(&s, 80);
    const uint8_t *va = V("in.member_valve_eui")->data, *vb = V("in.member_other_valve_eui")->data;
    CHECK(session_set_zone_owned(&s, 4, true));
    struct coap_msg m = msg(COAP_CON, COAP_GET, 0x5701, "z/s");
    m.tkl = 1, m.token[0] = 0x42;
    from_device(&s, va, false, &m);
    struct coap_msg c = coap_of(n_sent - 1);
    struct tado_zone_block b;
    uint8_t want[64];
    CHECK(session_zone_block(&s, 4, now, &b));
    size_t wn = tado_zone_block(want, sizeof want, &b);
    const struct coap_option *cf = coap_find(&c, COAP_OPT_CONTENT_FORMAT);
    CHECK(c.type == COAP_ACK && c.code == COAP_CODE(2, 5) && c.mid == 0x5701 && cf && coap_uint(cf) == 42);
    CHECK_BYTES(c.payload, c.payload_len, want, wn);
    size_t before = n_sent;
    m = msg(COAP_CON, COAP_GET, 0x5702, "z/s"); /* zone 5's valve: its zone is not ours */
    from_device(&s, vb, false, &m);
    CHECK(n_sent == before || coap_of(n_sent - 1).code != COAP_CODE(2, 5));
}

/* A member that leaves an owned zone leaves its observation behind; the
 * heat source, in it or not, keeps its. */
static void a_member_leaving_an_owned_zone_stops_observing_it(void)
{
    static struct session s;
    serving_a_thermostat(&s, 80);
    const uint8_t *ru = V("in.member_thermostat_eui")->data, *va = V("in.member_valve_eui")->data;
    CHECK(session_set_zone_owned(&s, 4, true));
    session_set_zone_measure(&s, 4, true, 2000, 10, 500, now);
    struct coap_msg m = observe_get(0x5601, "z4", 0, 1);
    from_device(&s, ru, false, &m);
    m = observe_get(0x5602, "z4", 0, 2);
    from_device(&s, va, false, &m);
    struct session_observer_saved kept[4];
    CHECK(session_observers(&s, kept, 4) == 2);
    struct tado_zone_member only = {.valve = false};
    memcpy(only.eui, ru, 8);
    CHECK(session_set_zone_members(&s, 4, &only, 1) && session_zone(&s, 4)->owned);
    CHECK(session_observers(&s, kept, 4) == 1 && memcmp(kept[0].eui, ru, 8) == 0);
}

/* A thermostat with the older document reads z/p with no query: the owned
 * zone it is involved in. */
static void a_measure_read_without_a_query_is_the_requesters_owned_zone(void)
{
    static struct session s;
    serving_a_thermostat(&s, 80);
    const uint8_t *ru = V("in.member_thermostat_eui")->data;
    CHECK(session_set_zone_owned(&s, 4, true));
    session_set_zone_measure(&s, 4, true, 1950, 12, 400, now);
    struct coap_msg m = observe_get(0x5501, "z/p", -1, 3);
    from_device(&s, ru, false, &m);
    struct coap_msg c = coap_of(n_sent - 1);
    CHECK(c.type == COAP_ACK && c.code == COAP_CODE(2, 5) && c.payload_len == 14 && c.payload[8] == 12);
}

void run_session_tests(void)
{
    verbose = getenv("VERBOSE") != NULL;
    walks_a_valve_from_beacon_to_joined();
    a_solicitation_within_three_seconds_of_the_last_advertisement_gets_none();
    retries_d_pair_with_a_new_mid_and_gives_up_after_the_last_attempt();
    a_late_204_to_an_earlier_attempt_still_counts_as_joined();
    lost_tx_done_events_do_not_stall_the_join();
    a_refused_d_pair_is_tried_again();
    a_refused_advertisement_still_leads_to_d_pair();
    an_empty_ack_then_a_separate_204_joins();
    a_joiner_learned_within_the_advertisement_gap_still_gets_d_pair();
    a_frame_under_our_network_key_joins_when_the_204_is_lost();
    another_devices_frame_does_not_end_the_join();
    an_answer_under_the_pairing_key_means_the_valve_did_not_adopt_our_key();
    ignores_requests_under_the_pairing_key();
    serves_a_session_and_the_time_after_the_join();
    serving_sends_an_unsolicited_router_advertisement_every_200_to_600_seconds();
    serving_answers_a_solicitation_under_the_network_key_only();
    answers_a_repeat_again_when_the_tx_done_of_the_first_answer_was_lost();
    answers_a_repeated_request_once_while_its_answer_is_on_its_way();
    serves_the_installations_devices_their_config_and_zone_document();
    serves_a_valve_its_child_lock();
    serves_a_thermostat_installation_as_freedo_does();
    a_thermostat_gets_a_document_with_a_valid_module_only();
    a_thermostat_keeps_its_store_while_no_id_is_held();
    a_flow_limit_is_served_and_moves_the_thermostats_etag();
    without_a_thermostat_a_zone_has_no_circuit();
    the_largest_zone_document_fits();
    a_thermostat_gets_its_circuit_schedule_and_reread();
    forwards_a_zones_traffic_to_and_from_the_heat_source();
    writes_a_valves_child_lock();
    a_lock_write_without_an_ack_gives_up();
    bulk_writes_leave_a_slot_free();
    forwards_a_zone_datagram_to_its_peer();
    the_forward_queue_keeps_the_newest_and_puts_acks_first();
    answers_an_echo_request();
    answers_a_neighbor_solicitation_for_us_only();
    checks_the_sum_of_a_long_neighbor_solicitation();
    a_zone_with_an_owner_and_a_member();
    answers_a_fragmented_report_with_204();
    a_pair_window_does_not_interrupt_serving();
    keeps_a_setpoint_set_on_the_device_for_the_overlay_time_then_writes_the_zone_back();
    a_device_ends_its_overlay_with_delete_and_reports_an_open_window();
    an_open_window_a_member_detects_holds_the_zone_for_its_window_time();
    a_window_told_from_outside_holds_until_closed();
    an_overlay_turned_off_on_the_device_is_served_as_off();
    repeats_an_unacknowledged_zone_write_under_its_mid_then_gives_up();
    an_overlay_the_device_ends_or_that_is_not_its_zone_leaves_nothing_to_write();
    an_overlay_time_of_zero_keeps_the_devices_setpoint_until_changed();
    a_thirty_day_overlay_lasts_thirty_days();
    a_joined_device_gets_the_zone_the_gateway_gives_it_and_its_config();
    a_device_without_a_zone_gets_no_config();
    hands_a_decoded_report_to_the_gateway();
    leaves_time_unanswered_until_the_clock_is_set();
    writes_a_new_setpoint_to_the_owner();
    an_acked_zone_write_is_reported_as_the_devices_state();
    a_boost_runs_its_time_or_until_cancelled();
    the_switch_to_away_restates_each_zone();
    keeps_the_kind_of_overlay_the_device_reports();
    an_owned_zone_names_the_gateway_and_elects_none_and_goes_back();
    owning_a_zone_moves_the_thermostats_etag();
    serves_an_owned_zones_measure_to_an_observer();
    notifies_observers_and_pushes_to_members();
    an_owned_zones_state_goes_to_every_member();
    an_observer_is_kept_over_a_restart();
    a_measure_read_without_a_query_is_the_requesters_owned_zone();
    a_member_leaving_an_owned_zone_stops_observing_it();
    a_member_reads_an_owned_zones_state_from_the_gateway();
    a_registration_before_the_measure_and_a_reset();
}
