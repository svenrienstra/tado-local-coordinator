#include "tado.h"

#include <stdio.h>
#include <string.h>

#include "bytes.h"

#define CONTENT_FORMAT_OCTETS 42
#define PAIR_KEY_TAG          0x12 /* plaintext network key (0x07 is cloud-KEK wrapped) */
#define SESSION_LIFETIME_MIN  1440
#define PROTOBUF_FIXED32_F1   0x0d

/* A bounded writer: once something does not fit, the result is 0. */
struct out {
    uint8_t *p;
    size_t len, cap;
    bool overflow;
};

static void put(struct out *o, const void *b, size_t n)
{
    if (o->overflow || o->len + n > o->cap) {
        o->overflow = true;
        return;
    }
    memcpy(&o->p[o->len], b, n);
    o->len += n;
}

static void tlv(struct out *o, uint16_t tag, const void *value, size_t n)
{
    uint8_t head[3] = {(uint8_t)(tag >> 8), (uint8_t)tag, (uint8_t)n};
    if (n > 0xff) {
        o->overflow = true;
        return;
    }
    put(o, head, 3);
    put(o, value, n);
}

static void tlv_u8(struct out *o, uint16_t tag, uint8_t v) { tlv(o, tag, &v, 1); }

static void tlv_u16(struct out *o, uint16_t tag, uint16_t v)
{
    uint8_t b[2] = {(uint8_t)(v >> 8), (uint8_t)v};
    tlv(o, tag, b, 2);
}

static size_t done(const struct out *o) { return o->overflow ? 0 : o->len; }

size_t tado_device_document(uint8_t *out, size_t cap, const struct tado_device_doc *d)
{
    if (d->home_id == 0)
        return 0; /* a device applies nothing with 0 */
    struct out o = {.p = out, .cap = cap};
    uint8_t home[4] = {(uint8_t)(d->home_id >> 24), (uint8_t)(d->home_id >> 16), (uint8_t)(d->home_id >> 8),
                       (uint8_t)d->home_id};
    tlv_u8(&o, 0x0143, 0); /* trace off */
    if (d->module)
        tlv_u16(&o, 0x015d, d->module);
    tlv(&o, 0x015c, home, 4);
    tlv_u8(&o, 0x02b3, d->offline_schedule);
    if (d->has_utc_offset)
        tlv_u16(&o, 0x02b2, (uint16_t)d->utc_offset_min);
    if (d->shape == TADO_DOC_VALVE) {
        tlv_u16(&o, 0x021a, 0); /* a constant no store reads */
        tlv_u8(&o, 0x0149, 0);  /* horizontal */
    }
    for (size_t i = 0; i < d->n_roles; i++) {
        uint8_t r[2] = {d->roles[i].role, d->roles[i].zone};
        tlv(&o, 0x015e, r, 2);
    }
    tlv_u16(&o, 0x0158, d->shape == TADO_DOC_THERMOSTAT ? 0x0000 : 0x0200); /* notify on a remote change */
    return done(&o);
}

size_t tado_device_lock(uint8_t *out, size_t cap, bool locked)
{
    struct out o = {.p = out, .cap = cap};
    tlv_u8(&o, 0x0290, locked);
    return done(&o);
}

const char *tado_module_family(uint16_t module)
{
    static const struct {
        uint16_t id;
        const char *family;
    } FAMILIES[] = {
        {71, "opentherm"},
        {80, "ebus_a"},  {83, "ebus_a"},
        {1, "relay"},    {5, "relay"},    {6, "relay"},    {7, "relay"},    {9, "relay"},
        {0, "none"},     {200, "none"}, /* the eBUS A image with null functions */
        {121, "ebus_b"},
        {4, "ebus_c"},   {122, "ebus_c"},
        {20, "km"},      {22, "km"},      {23, "km"},      {24, "km"},      {50, "km"},
        {41, "ht_bus"},  {43, "ht_bus"},  {44, "ht_bus"},
        {120, "ems"},
        {100, "bsb"},    {110, "bsb"},    {111, "bsb"},    {123, "bsb"},
        {31, "scom"},    {32, "scom"},
        {3, "analog"},   {10, "analog"},  {11, "analog"},  {12, "analog"},  {30, "analog"},
        {40, "analog"},  {42, "analog"},  {60, "analog"},  {61, "analog"},
        {202, "stub"}, /* drives no boiler bus */
    };
    for (size_t i = 0; i < sizeof FAMILIES / sizeof FAMILIES[0]; i++)
        if (FAMILIES[i].id == module)
            return FAMILIES[i].family;
    return NULL;
}

bool tado_thermostat_module_ok(uint16_t module)
{
    const char *family = tado_module_family(module);
    return family && strcmp(family, "none") != 0 && strcmp(family, "stub") != 0;
}

bool tado_zone_uri(char *out, size_t cap, const uint8_t device[8])
{
    uint8_t ll[16];
    lowpan_link_local(device, ll); /* the interface id is the EUI with the U/L bit flipped */
    int n = snprintf(out, cap, "coap://[fe80:0:0:0:%x:%x:%x:%x]/z/", ll[8] << 8 | ll[9], ll[10] << 8 | ll[11],
                     ll[12] << 8 | ll[13], ll[14] << 8 | ll[15]);
    return n > 0 && (size_t)n < cap;
}

static void tlv_uri(struct out *o, uint16_t tag, const char *base, const char *res)
{
    char s[64];
    int n = snprintf(s, sizeof s, "%s%s", base, res);
    if (n < 0 || (size_t)n >= sizeof s) {
        o->overflow = true;
        return;
    }
    tlv(o, tag, s, (size_t)n);
}

/* A device's endpoint coap://[fe80::...]/z/<res>; false when it does not fit. */
static bool endpoint(struct out *o, uint16_t tag, const uint8_t eui[8], const char *res)
{
    char base[48];
    if (!tado_zone_uri(base, sizeof base, eui))
        return false;
    tlv_uri(o, tag, base, res);
    return true;
}

size_t tado_zone_document(uint8_t *out, size_t cap, const struct tado_zone_doc *z)
{
    if (z->n_members == 0)
        return 0;
    const uint8_t *owner = z->members[0].eui;
    bool owned = z->gateway_owner && !z->hot_water && z->zone >= 1 && z->zone <= 99;
    if (z->gateway_owner && !owned)
        return 0;
    struct out o = {.p = out, .cap = cap};
    bool ok = true;
    tlv_u8(&o, 0x6020, z->hot_water ? 2 : 1);
    tlv_u8(&o, 0x63e0, 1); /* enabled */
    ok &= endpoint(&o, 0x63a0, owned ? z->gateway_owner : owner, "s");
    for (size_t i = 0; !z->hot_water && i < z->n_members; i++)
        if (z->members[i].valve)
            ok &= endpoint(&o, 0x8200, z->members[i].eui, "cpe");
    for (size_t i = 0; i < z->n_members; i++)
        ok &= endpoint(&o, 0x8400, z->members[i].eui, "p");
    if (z->hot_water)
        ok &= endpoint(&o, 0x8400, owner, "p");
    bool circuit = !z->hot_water && z->heat_source;
    bool source_is_member = false;
    for (size_t i = 0; circuit && i < z->n_members; i++)
        source_is_member |= memcmp(z->members[i].eui, z->heat_source, 8) == 0;
    if (circuit && !source_is_member)
        ok &= endpoint(&o, 0x8000, z->heat_source, "s");
    for (size_t i = 0; i < z->n_members; i++)
        ok &= endpoint(&o, 0x8000, z->members[i].eui, "s");
    if (!z->hot_water) {
        if (circuit)
            tlv_u8(&o, 0x6060, z->circuit);
        if (owned) {
            /* /z<N>, no query: the thermostat observes it and parses a path
             * of at most 4 characters, one subscription per path (freedo
             * PROTOCOL.md "z<N>"). */
            char base[48], res[8];
            if (tado_zone_uri(base, sizeof base, z->gateway_owner)) {
                base[strlen(base) - 2] = '\0'; /* .../z/ -> .../ */
                snprintf(res, sizeof res, "z%u", z->zone);
                tlv_uri(&o, 0x6040, base, res);
            } else {
                ok = false;
            }
        } else {
            ok &= endpoint(&o, 0x6040, owner, "p");
        }
        struct tado_zone_options t = tado_zone_options_served(&z->options);
        tlv_u16(&o, 0x6080, t.kp);
        tlv_u16(&o, 0x60a0, t.ki);
        tlv_u16(&o, 0x60c0, t.kd);
        tlv_u8(&o, 0x60e0, !t.window_off); /* open-window detection */
        tlv_u16(&o, 0x62c0, t.window_s);
        tlv_u16(&o, 0x6380, 900);  /* refresh, s */
    }
    return ok ? done(&o) : 0;
}


struct tado_zone_options tado_zone_options_served(const struct tado_zone_options *o)
{
    bool gains = tado_zone_options_own_gains(o);
    return (struct tado_zone_options){.kp = gains ? o->kp : TADO_KP_DEFAULT,
                                      .ki = gains ? o->ki : TADO_KI_DEFAULT,
                                      .kd = gains ? o->kd : TADO_KD_DEFAULT,
                                      .window_off = o->window_off,
                                      .window_s = o->window_s ? o->window_s : TADO_WINDOW_S_DEFAULT};
}

struct tado_zone_options tado_zone_options_stored(const struct tado_zone_options *v)
{
    bool defaults = v->kp == TADO_KP_DEFAULT && v->ki == TADO_KI_DEFAULT && v->kd == TADO_KD_DEFAULT;
    return (struct tado_zone_options){.kp = defaults ? 0 : v->kp,
                                      .ki = defaults ? 0 : v->ki,
                                      .kd = defaults ? 0 : v->kd,
                                      .window_off = v->window_off,
                                      .window_s = v->window_s == TADO_WINDOW_S_DEFAULT ? 0 : v->window_s};
}

size_t tado_zone_block(uint8_t *out, size_t cap, const struct tado_zone_block *b)
{
    struct out o = {.p = out, .cap = cap};
    tlv_u8(&o, 0x6160, b->away ? 2 : 1);
    tlv_u8(&o, 0x6180, 0);
    tlv_u8(&o, 0x6020, 1); /* heating */
    tlv_u8(&o, 0x61e0, b->on);
    if (b->on)
        tlv_u16(&o, 0x6200, b->setpoint);
    tlv_u8(&o, 0x6240, b->overlay);
    if (b->overlay) {
        tlv_u8(&o, 0x6260, b->overlay_on);
        if (b->overlay_on)
            tlv_u16(&o, 0x6280, b->overlay_setpoint);
    }
    tlv_u8(&o, 0x62e0, b->window_open);
    if (b->marker)
        tlv_u16(&o, 0x6440, 1);
    return done(&o);
}

bool tado_report_decode(const uint8_t *body, size_t len, struct tado_report *r)
{
    memset(r, 0, sizeof *r);
    size_t i = 0;
    while (i + 3 <= len) {
        unsigned tag = (unsigned)(body[i] << 8 | body[i + 1]);
        size_t n = body[i + 2];
        if (i + 3 + n > len)
            return false;
        const uint8_t *v = &body[i + 3];
        uint32_t u = get_be(v, n);
        i += 3 + n;
        if (tag == 0x01a3 && n == 4) {
            r->fault = u;
            r->fields |= TADO_FAULT;
            continue;
        }
        if (tag == 0x0460) {
            /* 1 to 4 bytes: the writer drops leading zeros; 0 or more is a fault, code unknown. */
            bool fault = true;
            uint16_t code = 0;
            if (n >= 1 && n <= 4 && u != 0) {
                if (u >> 16 == 0xffff)
                    fault = false, code = (uint16_t)u;
                else if (u >> 16 != 0xff00)
                    code = (uint16_t)(u >> 16);
            }
            if (!(r->fields & TADO_BOILER_CODE) || (fault && !r->boiler_fault)) {
                r->boiler_fault = fault;
                r->boiler_code = code;
            }
            r->fields |= TADO_BOILER_CODE;
            continue;
        }
        if (n == 0 || n > 2)
            continue; /* every other known tag is 1 or 2 bytes */
        switch (tag) {
        case 0x012d: r->temperature = (int16_t)u; r->fields |= TADO_TEMPERATURE; break;
        case 0x012e: r->temperature_raw = (int16_t)u; r->fields |= TADO_TEMPERATURE_RAW; break;
        case 0x4060: r->zone_temperature = (int16_t)u; r->fields |= TADO_ZONE_TEMPERATURE; break;
        case 0x0135: r->humidity = (uint16_t)u; r->fields |= TADO_HUMIDITY; break;
        case 0x0162: r->battery_mv = (uint16_t)u; r->fields |= TADO_BATTERY; break;
        case 0x0136: r->light = (uint8_t)u; r->fields |= TADO_LIGHT; break;
        case 0x40a0: r->demand = (uint8_t)u; r->fields |= TADO_DEMAND; break;
        case 0x6200: r->setpoint = (uint16_t)u; r->fields |= TADO_SETPOINT; break;
        case 0x6240: r->overlay = (uint8_t)u; r->fields |= TADO_OVERLAY; break;
        case 0x6260: r->overlay_on = u != 0; r->fields |= TADO_OVERLAY_ON; break;
        case 0x6280: r->overlay_setpoint = (uint16_t)u; r->fields |= TADO_OVERLAY_SETPOINT; break;
        case 0x61e0: r->on = u != 0; r->fields |= TADO_ON; break;
        case 0x01fa: r->calibration = (uint8_t)u; r->fields |= TADO_CALIBRATION; break;
        case 0x01fb: r->calibration_error = (uint8_t)u; break; /* comes with 01fa */
        case 0x015d: r->module = (uint16_t)u; r->fields |= TADO_MODULE; break;
        case 0x0457: r->flame = u != 0; r->fields |= TADO_FLAME; break;
        case 0x0452: r->modulation = (uint8_t)(u > 100 ? 100 : u); r->fields |= TADO_MODULATION; break;
        case 0x0458: r->flame_current = (uint16_t)u; r->fields |= TADO_FLAME_CURRENT; break;
        case 0x044c: r->flow = (int16_t)u; r->fields |= TADO_FLOW; break;
        case 0x044d: r->return_water = (int16_t)u; r->fields |= TADO_RETURN; break;
        case 0x044f: r->outside = (int16_t)u; r->fields |= TADO_OUTSIDE; break;
        case 0x0450: r->control_setpoint = (int16_t)u; r->fields |= TADO_CONTROL_SETPOINT; break;
        case 0x045a: r->dhw_temperature = (int16_t)u; r->fields |= TADO_DHW_TEMPERATURE; break;
        case 0x045b: r->dhw_setpoint = (int16_t)u; r->fields |= TADO_DHW_SETPOINT; break;
        case 0x2090: r->heat_active = u != 0; r->fields |= TADO_HEAT_ACTIVE; break;
        case 0x046f: r->flow_limit = (int16_t)u; r->fields |= TADO_FLOW_LIMIT; break;
        case 0x0265: r->valve_0265 = (uint16_t)u; r->fields |= TADO_VALVE_0265; break;
        case 0x0294: r->valve_0294 = (uint16_t)u; r->fields |= TADO_VALVE_0294; break;
        case 0x4080: r->circuit_demand = (uint8_t)(u > 100 ? 100 : u); r->fields |= TADO_CIRCUIT_DEMAND; break;
        default: break;
        }
    }
    return i == len;
}

static uint64_t fnv64(uint64_t h, const uint8_t *p, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 0x100000001b3u;
    }
    return h;
}

static void put64(uint64_t h, uint8_t out[TADO_ETAG_LEN])
{
    for (int i = 7; i >= 0; i--, h >>= 8)
        out[i] = (uint8_t)h;
}

void tado_etag_extend(uint8_t tag[TADO_ETAG_LEN], const uint8_t *more, size_t len)
{
    uint64_t h = 0;
    for (int i = 0; i < 8; i++)
        h = h << 8 | tag[i];
    put64(fnv64(h, more, len), tag);
}

void tado_etag(const uint8_t *doc, size_t len, uint8_t out[TADO_ETAG_LEN])
{
    put64(fnv64(0xcbf29ce484222325u, doc, len), out);
}

/* A Block2 value in its shortest form (0 is empty). */
static size_t block_value(uint32_t num, bool more, unsigned szx, uint8_t b[3])
{
    uint32_t v = num << 4 | (more ? 8u : 0u) | szx;
    if (v == 0)
        return 0;
    if (v < 0x100) {
        b[0] = (uint8_t)v;
        return 1;
    }
    if (v < 0x10000) {
        b[0] = (uint8_t)(v >> 8);
        b[1] = (uint8_t)v;
        return 2;
    }
    b[0] = (uint8_t)(v >> 16);
    b[1] = (uint8_t)(v >> 8);
    b[2] = (uint8_t)v;
    return 3;
}

/* Encodes m as a UDP datagram from the coordinator to the device: the CoAP
 * message goes straight where the datagram carries it, behind its headers. */
static size_t datagram(uint8_t *out, size_t cap, const struct coap_msg *m, uint16_t src_port, uint16_t dst_port,
                       const uint8_t coordinator[8], const uint8_t device[8])
{
    if (cap <= LOWPAN_UDP_HEADER)
        return 0;
    uint8_t *coap = &out[LOWPAN_UDP_HEADER];
    size_t n = coap_encode(m, coap, cap - LOWPAN_UDP_HEADER);
    return n ? lowpan_udp(out, cap, coordinator, device, src_port, dst_port, coap, n) : 0;
}

/* A piggybacked ACK echoing MID and token, ports swapped, with no options. */
static size_t answer(uint8_t *out, size_t cap, const struct coap_msg *request, uint8_t code, const uint8_t *body,
                     size_t body_len, const struct lowpan_datagram *from, const uint8_t coordinator[8],
                     const uint8_t device[8])
{
    struct coap_msg m = {.type = COAP_ACK, .code = code, .mid = request->mid, .tkl = request->tkl,
                         .payload = body, .payload_len = body_len};
    memcpy(m.token, request->token, request->tkl);
    return datagram(out, cap, &m, from->dst_port, from->src_port, coordinator, device);
}

/* A protobuf key and varint at out; its length. */
static size_t pb_varint(uint8_t *out, uint8_t key, uint32_t v)
{
    size_t n = 0;
    out[n++] = key;
    do {
        out[n++] = (uint8_t)((v & 0x7f) | (v > 0x7f ? 0x80 : 0));
        v >>= 7;
    } while (v);
    return n;
}

size_t tado_week_document(uint8_t *out, size_t cap, const struct tado_week_program *programs, size_t n)
{
    size_t len = 0;
    for (size_t k = 0; k < n; k++) {
        const struct tado_week_program *p = &programs[k];
        uint8_t body[255 + 16];
        size_t bn = pb_varint(body, 0x08, p->days);
        for (size_t i = 0; i < p->n; i++) {
            const struct tado_week_entry *e = &p->entries[i];
            uint8_t entry[16];
            size_t en = pb_varint(entry, 0x08, e->minute);
            en += pb_varint(&entry[en], 0x10, e->on ? e->setpoint : TADO_WEEK_OFF_SETPOINT);
            en += pb_varint(&entry[en], 0x18, e->on);
            if (bn + 2 + en > 255)
                return 0;
            bn += pb_varint(&body[bn], 0x12, (uint32_t)en);
            memcpy(&body[bn], entry, en);
            bn += en;
        }
        uint8_t head[4];
        size_t hn = pb_varint(head, 0x12, (uint32_t)bn);
        if (cap - len < hn + bn)
            return 0;
        memcpy(&out[len], head, hn);
        memcpy(&out[len + hn], body, bn);
        len += hn + bn;
    }
    return len;
}

size_t tado_circuit_document(uint8_t *out, size_t cap, uint8_t flow_limit_c)
{
    struct out o = {.p = out, .cap = cap};
    tlv_u16(&o, 0x2040, (uint16_t)(flow_limit_c * 100u));
    return o.overflow ? 0 : o.len;
}

size_t tado_block_answer(uint8_t *out, size_t cap, const struct coap_msg *request, const uint8_t *doc,
                         size_t doc_len, const uint8_t *etag, const struct lowpan_datagram *from,
                         const uint8_t coordinator[8], const uint8_t device[8])
{
    uint8_t tag[TADO_ETAG_LEN];
    if (etag)
        memcpy(tag, etag, sizeof tag);
    else
        tado_etag(doc, doc_len, tag);
    const struct coap_option *b2 = coap_find(request, COAP_OPT_BLOCK2);
    uint32_t block = b2 ? coap_uint(b2) : TADO_MAX_SZX;
    unsigned asked = block & 7, szx = asked < TADO_MAX_SZX ? asked : TADO_MAX_SZX;
    if (asked == 7)
        return 0; /* reserved block size */
    /* The sensor keeps asking with SZX 3 but numbers the blocks in the 64-byte
     * size we answer (03 13 23 33 for a 226-byte document, captured
     * 2026-11-17), so NUM is ours as it comes. Scaling it as RFC 7959 2.4
     * reads (block 1 of 128 = our block 2) made it start over. */
    uint32_t num = block >> 4;
    const struct coap_option *held = coap_find(request, COAP_OPT_ETAG);

    struct coap_msg m = {.type = COAP_ACK, .mid = request->mid, .tkl = request->tkl};
    memcpy(m.token, request->token, request->tkl);
    coap_add_option(&m, COAP_OPT_ETAG, tag, sizeof tag);
    uint8_t bv[3];
    if (num == 0 && held && held->len == sizeof tag && memcmp(held->value, tag, sizeof tag) == 0) {
        m.code = COAP_CODE(2, 3);
        coap_add_option(&m, COAP_OPT_BLOCK2, bv, block_value(0, false, szx, bv));
    } else {
        size_t size = 16u << szx;
        size_t from0 = num * size < doc_len ? num * size : doc_len;
        size_t to = from0 + size < doc_len ? from0 + size : doc_len;
        m.code = COAP_CODE(2, 5);
        coap_add_option(&m, COAP_OPT_BLOCK2, bv, block_value(num, to < doc_len, szx, bv));
        m.payload = &doc[from0];
        m.payload_len = to - from0;
    }
    return datagram(out, cap, &m, from->dst_port, from->src_port, coordinator, device);
}

size_t tado_pair_request(uint8_t *out, size_t cap, const uint8_t key[16], uint16_t mid, const uint8_t session[8],
                         const uint8_t coordinator[8], const uint8_t joiner[8])
{
    uint8_t body[18] = {PAIR_KEY_TAG, 16};
    memcpy(&body[2], key, 16);
    static const uint8_t cf = CONTENT_FORMAT_OCTETS;
    struct coap_msg m = {.type = COAP_CON, .code = COAP_POST, .mid = mid, .payload = body,
                         .payload_len = sizeof body};
    coap_add_path(&m, "d/pair");
    coap_add_option(&m, COAP_OPT_CONTENT_FORMAT, &cf, 1);
    coap_add_option(&m, COAP_OPT_SESSION, session, 8);
    return datagram(out, cap, &m, LOWPAN_COAP_PORT, LOWPAN_COAP_PORT, coordinator, joiner);
}

size_t tado_auth_token_answer(uint8_t *out, size_t cap, const struct coap_msg *request, const uint8_t *session_id,
                              size_t session_len, const struct lowpan_datagram *from,
                              const uint8_t coordinator[8], const uint8_t device[8])
{
    if (session_len < 4 || session_len > 8)
        return 0;
    /* Never TLV 0261, the permanent token: the device decrypts it with a
     * per-device key we do not hold and would store garbage. */
    uint8_t body[3 + 8 + 3 + 2];
    struct out o = {.p = body, .cap = sizeof body};
    tlv(&o, 0x025e, session_id, session_len);
    tlv_u16(&o, 0x025f, SESSION_LIFETIME_MIN);
    return answer(out, cap, request, COAP_CODE(2, 5), body, done(&o), from, coordinator, device);
}

size_t tado_time_answer(uint8_t *out, size_t cap, const struct coap_msg *request, uint32_t unix_seconds,
                        const struct lowpan_datagram *from, const uint8_t coordinator[8], const uint8_t device[8])
{
    uint8_t body[5] = {PROTOBUF_FIXED32_F1};
    put32(&body[1], unix_seconds);
    return answer(out, cap, request, COAP_CODE(2, 5), body, sizeof body, from, coordinator, device);
}

size_t tado_router_advert(uint8_t *out, size_t cap, const uint8_t coordinator[8], const uint8_t gateway_v4[4],
                          const uint8_t dns_v4[4])
{
    /* Hop limit 64, O flag, lifetime 1800 s; SLLAO, MTU 1500, and option 25
     * with the IPv4 netmask, gateway and DNS as IPv4-mapped addresses. Built
     * where the datagram carries it, behind its 4 header bytes. */
    if (cap < 4 + 80)
        return 0;
    uint8_t *m = &out[4];
    static const uint8_t head[8] = {134, 0, 0, 0, 64, 0x40, 0x07, 0x08};
    memset(m, 0, 80);
    memcpy(m, head, sizeof head);
    size_t n = 16;
    m[n++] = 1;
    m[n++] = 2;
    for (int i = 7; i >= 0; i--)
        m[n++] = coordinator[i];
    n += 6;
    static const uint8_t mtu[8] = {5, 1, 0, 0, 0, 0, 0x05, 0xdc};
    static const uint8_t opt25[8] = {25, 5, 0, 0, 0xff, 0xff, 0xff, 0xff};
    memcpy(&m[n], mtu, 8);
    n += 8;
    memcpy(&m[n], opt25, 8);
    n += 8;
    const uint8_t *v4[2] = {gateway_v4, dns_v4};
    for (int k = 0; k < 2; k++) {
        m[n + 10] = m[n + 11] = 0xff;
        memcpy(&m[n + 12], v4[k], 4);
        n += 16;
    }
    return lowpan_icmpv6_to_link_multicast(out, cap, coordinator, 1, m, n);
}

size_t tado_empty_ack(uint8_t *out, size_t cap, const struct coap_msg *con, const struct lowpan_datagram *from,
                      const uint8_t coordinator[8], const uint8_t device[8])
{
    struct coap_msg m = {.type = COAP_ACK, .code = 0, .mid = con->mid};
    return datagram(out, cap, &m, from->dst_port, from->src_port, coordinator, device);
}

size_t tado_changed_answer(uint8_t *out, size_t cap, const struct coap_msg *request,
                           const struct lowpan_datagram *from, const uint8_t coordinator[8], const uint8_t device[8])
{
    return answer(out, cap, request, COAP_CODE(2, 4), NULL, 0, from, coordinator, device);
}

size_t tado_valid_answer(uint8_t *out, size_t cap, const struct coap_msg *request,
                         const struct lowpan_datagram *from, const uint8_t coordinator[8], const uint8_t device[8])
{
    struct coap_msg m = {.type = COAP_ACK, .code = COAP_CODE(2, 3), .mid = request->mid, .tkl = request->tkl};
    memcpy(m.token, request->token, request->tkl);
    const struct coap_option *etag = coap_find(request, COAP_OPT_ETAG);
    if (etag)
        coap_add_option(&m, COAP_OPT_ETAG, etag->value, etag->len);
    const struct coap_option *b2 = coap_find(request, COAP_OPT_BLOCK2); /* echoed, as freedo's validAnswer */
    if (b2)
        coap_add_option(&m, COAP_OPT_BLOCK2, b2->value, b2->len);
    return datagram(out, cap, &m, from->dst_port, from->src_port, coordinator, device);
}

/* A request from the bridge's port to a device, as the bridge sends them:
 * CON, Uri-Port ffff, the path, Content-Format octets for a PUT, and
 * "id=<zone>" as its query when zone >= 0. */
static size_t bridge_request(uint8_t *out, size_t cap, uint8_t code, const char *path, int zone,
                             const uint8_t *payload, size_t payload_len, uint16_t mid,
                             const uint8_t coordinator[8], const uint8_t device[8])
{
    static const uint8_t port[2] = {0xff, 0xff}, cf = CONTENT_FORMAT_OCTETS;
    struct coap_msg m = {.type = COAP_CON, .code = code, .mid = mid, .payload = payload, .payload_len = payload_len};
    coap_add_option(&m, COAP_OPT_URI_PORT, port, 2);
    coap_add_path(&m, path);
    if (code == COAP_PUT)
        coap_add_option(&m, COAP_OPT_CONTENT_FORMAT, &cf, 1);
    char query[8]; /* the message points at it until it is encoded */
    if (zone >= 0) {
        int qn = snprintf(query, sizeof query, "id=%d", zone);
        coap_add_option(&m, COAP_OPT_URI_QUERY, query, (size_t)qn);
    }
    return datagram(out, cap, &m, TADO_BRIDGE_PORT, LOWPAN_COAP_PORT, coordinator, device);
}

size_t tado_config_reread(uint8_t *out, size_t cap, uint16_t mid, const uint8_t coordinator[8],
                          const uint8_t device[8])
{
    return bridge_request(out, cap, COAP_PUT, "d/config", -1, NULL, 0, mid, coordinator, device);
}

size_t tado_content_answer(uint8_t *out, size_t cap, const struct coap_msg *request,
                           const struct lowpan_datagram *from, const uint8_t coordinator[8], const uint8_t device[8])
{
    return answer(out, cap, request, COAP_CODE(2, 5), NULL, 0, from, coordinator, device);
}

size_t tado_config_write(uint8_t *out, size_t cap, const uint8_t *doc, size_t doc_len, uint16_t mid,
                         const uint8_t coordinator[8], const uint8_t device[8])
{
    uint8_t body[96], tag[TADO_ETAG_LEN];
    struct out o = {.p = body, .cap = sizeof body};
    put(&o, doc, doc_len);
    tado_etag(doc, doc_len, tag);
    tlv(&o, 0x015a, tag, sizeof tag);
    size_t n = done(&o);
    return n ? bridge_request(out, cap, COAP_PUT, "d/config", -1, body, n, mid, coordinator, device) : 0;
}

size_t tado_reboot_request(uint8_t *out, size_t cap, uint8_t zone, uint16_t mid, const uint8_t coordinator[8],
                           const uint8_t device[8])
{
    return bridge_request(out, cap, COAP_POST, "d/reboot", zone, NULL, 0, mid, coordinator, device);
}

size_t tado_sched_fetch(uint8_t *out, size_t cap, uint16_t mid, const uint8_t coordinator[8],
                        const uint8_t device[8])
{
    return bridge_request(out, cap, COAP_POST, "d/sched", -1, NULL, 0, mid, coordinator, device);
}

size_t tado_lock_write(uint8_t *out, size_t cap, bool locked, uint16_t mid, const uint8_t coordinator[8],
                       const uint8_t device[8])
{
    uint8_t body[4];
    size_t n = tado_device_lock(body, sizeof body, locked);
    return bridge_request(out, cap, COAP_PUT, "d/lock", -1, body, n, mid, coordinator, device);
}

size_t tado_zone_state_write(uint8_t *out, size_t cap, uint8_t zone, const uint8_t *state, size_t state_len,
                             uint16_t mid, const uint8_t coordinator[8], const uint8_t device[8])
{
    return bridge_request(out, cap, COAP_PUT, "z/s", zone, state, state_len, mid, coordinator, device);
}

size_t tado_measure_body(uint8_t *out, size_t cap, int16_t temp_centi, uint8_t demand, uint16_t humidity_deci)
{
    struct out o = {.p = out, .cap = cap};
    tlv_u16(&o, 0x4060, (uint16_t)temp_centi);
    tlv_u8(&o, 0x40a0, demand > 100 ? 100 : demand);
    tlv_u16(&o, 0x0135, humidity_deci > 1000 ? 1000 : humidity_deci);
    return done(&o);
}

/* Observe's value in as few bytes as it needs (0: none). */
static size_t observe_value(uint32_t seq, uint8_t b[3])
{
    seq &= 0xffffff;
    size_t n = seq > 0xffff ? 3 : seq > 0xff ? 2 : seq ? 1 : 0;
    for (size_t i = 0; i < n; i++)
        b[i] = (uint8_t)(seq >> (8 * (n - 1 - i)));
    return n;
}

static const uint8_t MEASURE_CF = CONTENT_FORMAT_OCTETS;
static const uint8_t MEASURE_AGE[2] = {TADO_MEASURE_MAX_AGE_S >> 8, TADO_MEASURE_MAX_AGE_S & 0xff};

size_t tado_measure_answer(uint8_t *out, size_t cap, const struct coap_msg *request,
                           const struct lowpan_datagram *from, const uint8_t *body, size_t body_len, bool observe,
                           uint32_t seq, const uint8_t coordinator[8], const uint8_t device[8])
{
    struct coap_msg m = {.type = COAP_ACK, .code = COAP_CODE(2, 5), .mid = request->mid, .tkl = request->tkl,
                         .payload = body, .payload_len = body_len};
    memcpy(m.token, request->token, request->tkl);
    uint8_t obs[3];
    if (observe)
        coap_add_option(&m, COAP_OPT_OBSERVE, obs, observe_value(seq, obs));
    coap_add_option(&m, COAP_OPT_CONTENT_FORMAT, &MEASURE_CF, 1);
    coap_add_option(&m, COAP_OPT_MAX_AGE, MEASURE_AGE, 2);
    return datagram(out, cap, &m, from->dst_port, from->src_port, coordinator, device);
}

size_t tado_measure_notify(uint8_t *out, size_t cap, const uint8_t *token, uint8_t tkl, uint32_t seq, uint16_t mid,
                           uint16_t dst_port, const uint8_t *body, size_t body_len, const uint8_t coordinator[8],
                           const uint8_t device[8])
{
    if (tkl > 8)
        return 0;
    struct coap_msg m = {.type = COAP_NON, .code = COAP_CODE(2, 5), .mid = mid, .tkl = tkl, .payload = body,
                         .payload_len = body_len};
    memcpy(m.token, token, tkl);
    uint8_t obs[3];
    coap_add_option(&m, COAP_OPT_OBSERVE, obs, observe_value(seq, obs));
    coap_add_option(&m, COAP_OPT_CONTENT_FORMAT, &MEASURE_CF, 1);
    coap_add_option(&m, COAP_OPT_MAX_AGE, MEASURE_AGE, 2);
    return datagram(out, cap, &m, LOWPAN_COAP_PORT, dst_port, coordinator, device);
}

size_t tado_measure_push(uint8_t *out, size_t cap, uint8_t zone, const uint8_t *body, size_t body_len, uint16_t mid,
                         const uint8_t coordinator[8], const uint8_t device[8])
{
    struct coap_msg m = {.type = COAP_CON, .code = COAP_PUT, .mid = mid, .payload = body, .payload_len = body_len};
    coap_add_path(&m, "z/p");
    coap_add_option(&m, COAP_OPT_CONTENT_FORMAT, &MEASURE_CF, 1);
    coap_add_option(&m, COAP_OPT_MAX_AGE, MEASURE_AGE, 2);
    char query[8]; /* the message points at it until it is encoded */
    int qn = snprintf(query, sizeof query, "lid=%u", zone);
    coap_add_option(&m, COAP_OPT_URI_QUERY, query, (size_t)qn);
    return datagram(out, cap, &m, LOWPAN_COAP_PORT, LOWPAN_COAP_PORT, coordinator, device);
}

size_t tado_octets_answer(uint8_t *out, size_t cap, const struct coap_msg *request,
                          const struct lowpan_datagram *from, const uint8_t *body, size_t body_len,
                          const uint8_t coordinator[8], const uint8_t device[8])
{
    struct coap_msg m = {.type = COAP_ACK, .code = COAP_CODE(2, 5), .mid = request->mid, .tkl = request->tkl,
                         .payload = body, .payload_len = body_len};
    memcpy(m.token, request->token, request->tkl);
    coap_add_option(&m, COAP_OPT_CONTENT_FORMAT, &MEASURE_CF, 1);
    return datagram(out, cap, &m, from->dst_port, from->src_port, coordinator, device);
}
