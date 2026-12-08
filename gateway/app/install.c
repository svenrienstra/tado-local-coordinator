#include "install.h"

#include <string.h>

#include "bytes.h"
#include "ha.h"

/* The length of the UTF-8 character at s (n bytes left), 0 for none valid:
 * no overlong forms, surrogates, or code points past U+10FFFF. */
static size_t utf8_char(const unsigned char *s, size_t n)
{
    if (s[0] < 0x80)
        return 1;
    size_t k = s[0] >= 0xc2 && s[0] <= 0xdf ? 2 : s[0] >= 0xe0 && s[0] <= 0xef ? 3 : s[0] >= 0xf0 && s[0] <= 0xf4 ? 4 : 0;
    if (k == 0 || k > n)
        return 0;
    unsigned char lo = s[0] == 0xe0 ? 0xa0 : s[0] == 0xf0 ? 0x90 : 0x80;
    unsigned char hi = s[0] == 0xed ? 0x9f : s[0] == 0xf4 ? 0x8f : 0xbf;
    if (s[1] < lo || s[1] > hi)
        return 0;
    for (size_t i = 2; i < k; i++)
        if (s[i] < 0x80 || s[i] > 0xbf)
            return 0;
    return k;
}

/* 1 to max bytes of UTF-8 that go into JSON and MQTT payloads as they are. */
static bool text_ok(const char *text, size_t len, size_t max)
{
    if (len < 1 || len > max)
        return false;
    const unsigned char *s = (const unsigned char *)text;
    for (size_t i = 0; i < len;) {
        if (s[i] < 0x20 || s[i] == 0x7f || s[i] == '"' || s[i] == '\\')
            return false;
        size_t k = utf8_char(s + i, len - i);
        if (k == 0)
            return false;
        i += k;
    }
    return true;
}

bool install_name_ok(const char *name, size_t len)
{
    return text_ok(name, len, INSTALL_NAME_MAX);
}

bool install_source_ok(const char *source, size_t len)
{
    return text_ok(source, len, INSTALL_SOURCE_MAX);
}

bool install_topic_ok(const char *topic, size_t len)
{
    return text_ok(topic, len, INSTALL_TOPIC_MAX) && !memchr(topic, '+', len) && !memchr(topic, '#', len) &&
           !(len >= 5 && memcmp(topic, "tado/", 5) == 0); /* the gateway's own commands and states */
}

/* A record: tag, length, value. */
struct w {
    uint8_t *out;
    size_t cap, n;
    bool full;
};

static void w_byte(struct w *w, uint8_t b)
{
    if (w->n >= w->cap)
        w->full = true;
    else
        w->out[w->n++] = b;
}

static void w_u16(struct w *w, uint16_t v)
{
    w_byte(w, (uint8_t)v);
    w_byte(w, (uint8_t)(v >> 8));
}

static void w_bytes(struct w *w, const void *b, size_t len)
{
    for (size_t i = 0; i < len; i++)
        w_byte(w, ((const uint8_t *)b)[i]);
}

/* Starts a record; record_end fills in its length. */
static size_t record(struct w *w, uint8_t tag)
{
    w_byte(w, tag);
    w_byte(w, 0);
    return w->n;
}

static void record_end(struct w *w, size_t start)
{
    if (!w->full)
        w->out[start - 1] = (uint8_t)(w->n - start);
}

size_t install_encode(const struct install *in, uint8_t *out, size_t cap)
{
    struct w w = {out, cap, 0, false};
    w_byte(&w, INSTALL_VERSION);
    size_t r = record(&w, INSTALL_TAG_SETTINGS);
    w_byte(&w, in->away ? INSTALL_FLAG_AWAY : 0);
    w_byte(&w, in->next_zone);
    w_u16(&w, in->stale_minutes);
    w_byte(&w, in->flow_limit_c);
    size_t tz = strlen(in->timezone);
    w_byte(&w, (uint8_t)tz);
    w_bytes(&w, in->timezone, tz);
    size_t name = strlen(in->timezone_name);
    w_byte(&w, (uint8_t)name);
    w_bytes(&w, in->timezone_name, name);
    w_byte(&w, in->flow_curve ? INSTALL_FLAG_FLOW_CURVE : 0);
    size_t outdoor = strlen(in->outdoor_topic);
    w_byte(&w, (uint8_t)outdoor);
    w_bytes(&w, in->outdoor_topic, outdoor);
    record_end(&w, r);
    for (size_t i = 0; i < in->n_rooms; i++) {
        const struct install_room *room = &in->rooms[i];
        size_t len = strlen(room->name);
        r = record(&w, INSTALL_TAG_ROOM);
        w_byte(&w, room->zone);
        w_u16(&w, room->setpoint);
        w_u16(&w, room->away_setpoint);
        w_byte(&w, (uint8_t)len);
        w_bytes(&w, room->name, len);
        w_byte(&w, (room->off ? INSTALL_ROOM_OFF : 0) | (room->auto_mode ? INSTALL_ROOM_AUTO : 0) |
                       (room->options.window_off ? INSTALL_ROOM_NO_WINDOW : 0) |
                       (room->gateway_measures ? INSTALL_ROOM_GATEWAY_MEASURES : 0) |
                       (room->gateway_measures && room->gateway_drives ? INSTALL_ROOM_GATEWAY_DRIVES : 0));
        w_u16(&w, room->options.kp);
        w_u16(&w, room->options.ki);
        w_u16(&w, room->options.kd);
        w_u16(&w, room->options.window_s);
        size_t src = strlen(room->source);
        w_byte(&w, (uint8_t)src);
        w_bytes(&w, room->source, src);
        size_t topic = strlen(room->measure_topic);
        w_byte(&w, (uint8_t)topic);
        w_bytes(&w, room->measure_topic, topic);
        record_end(&w, r);
    }
    for (size_t i = 0; i < in->n_devices; i++) {
        const struct install_device *d = &in->devices[i];
        size_t len = strlen(d->serial);
        r = record(&w, INSTALL_TAG_DEVICE);
        w_bytes(&w, d->eui, 8);
        w_byte(&w, d->zone);
        w_byte(&w, (uint8_t)len);
        w_bytes(&w, d->serial, len);
        w_byte(&w, d->locked ? INSTALL_DEVICE_LOCKED : 0);
        w_u16(&w, d->module);
        record_end(&w, r);
    }
    record(&w, INSTALL_TAG_END);
    return w.full ? 0 : w.n;
}

size_t install_encode_schedules(const struct install *in, uint8_t *out, size_t cap)
{
    struct w w = {out, cap, 0, false};
    w_byte(&w, INSTALL_VERSION);
    for (size_t i = 0; i < in->n_rooms; i++) {
        const struct install_room *room = &in->rooms[i];
        for (size_t d = 0; d < SCHEDULE_DAYS; d++) {
            const struct schedule_day *day = &room->schedule.day[d];
            size_t r = record(&w, INSTALL_TAG_DAY);
            w_byte(&w, room->zone);
            w_byte(&w, (uint8_t)d);
            w_byte(&w, day->n);
            for (size_t b = 0; b < day->n && b < SCHEDULE_DAY_BLOCKS; b++) {
                w_u16(&w, day->b[b].start);
                w_u16(&w, day->b[b].setpoint);
            }
            record_end(&w, r);
        }
    }
    record(&w, INSTALL_TAG_END);
    return w.full ? 0 : w.n;
}

/* A length-prefixed string of at most max bytes at v[*at], within len. */
static bool take_string(const uint8_t *v, size_t len, size_t *at, char *out, size_t max)
{
    if (*at >= len || v[*at] > max || len - *at - 1 < v[*at])
        return false;
    size_t n = v[(*at)++];
    memcpy(out, &v[*at], n);
    out[n] = '\0';
    *at += n;
    return true;
}

/* Each known record reads what it knows; bytes after that are a later
 * version's and are skipped, as are records of an unknown tag. */
/* need_settings: the installation's blob, which must hold them; the
 * schedules' holds only day records. */
static bool decode(const uint8_t *blob, size_t len, struct install *in, bool need_settings)
{
    if (len < 1 || blob[0] != INSTALL_VERSION)
        return false;
    bool settings = !need_settings;
    for (size_t at = 1; at + 2 <= len;) {
        uint8_t tag = blob[at], n = blob[at + 1];
        const uint8_t *v = &blob[at + 2];
        if (len - at - 2 < n)
            return false;
        at += 2 + n;
        size_t k = 0;
        switch (tag) {
        case INSTALL_TAG_END:
            return settings && at == len;
        case INSTALL_TAG_SETTINGS:
            if (n < 4 || get16(&v[2]) > INSTALL_STALE_MINUTES_MAX)
                return false;
            in->away = v[0] & INSTALL_FLAG_AWAY; /* other bits: a later version's */
            in->next_zone = v[1];
            in->stale_minutes = get16(&v[2]);
            in->flow_limit_c = n >= 5 && install_flow_limit_ok(v[4]) ? v[4] : 0;
            k = 5;
            if (!take_string(v, n, &k, in->timezone, INSTALL_TIMEZONE_MAX) ||
                !install_timezone_ok(in->timezone, strlen(in->timezone)))
                in->timezone[0] = '\0'; /* none saved, or a bad one: UTC */
            if (!take_string(v, n, &k, in->timezone_name, INSTALL_TIMEZONE_MAX) ||
                !install_timezone_ok(in->timezone_name, strlen(in->timezone_name)))
                in->timezone_name[0] = '\0'; /* none saved: the page shows the rule */
            in->flow_curve = k < n && (v[k] & INSTALL_FLAG_FLOW_CURVE);
            k++;
            if (!take_string(v, n, &k, in->outdoor_topic, INSTALL_TOPIC_MAX) ||
                !install_topic_ok(in->outdoor_topic, strlen(in->outdoor_topic)))
                in->outdoor_topic[0] = '\0'; /* none saved (an older version), or a bad one */
            settings = true;
            break;
        case INSTALL_TAG_ROOM: {
            if (n < 5 || in->n_rooms == INSTALL_MAX_ROOMS)
                return false;
            struct install_room *r = &in->rooms[in->n_rooms++];
            r->zone = v[0];
            r->setpoint = get16(&v[1]);
            r->away_setpoint = get16(&v[3]);
            k = 5;
            if (r->zone == 0 || !take_string(v, n, &k, r->name, INSTALL_NAME_MAX) ||
                !install_name_ok(r->name, strlen(r->name)))
                return false;
            r->off = k < n && (v[k] & INSTALL_ROOM_OFF); /* other bits: a later version's */
            r->auto_mode = k < n && (v[k] & INSTALL_ROOM_AUTO);
            r->options.window_off = k < n && (v[k] & INSTALL_ROOM_NO_WINDOW);
            r->gateway_measures = k < n && (v[k] & INSTALL_ROOM_GATEWAY_MEASURES) && r->zone <= INSTALL_MEASURED_ZONE_MAX;
            r->gateway_drives = r->gateway_measures && (v[k] & INSTALL_ROOM_GATEWAY_DRIVES);
            k++;
            if (k + 8 <= n)
                r->options = (struct tado_zone_options){.kp = get16(&v[k]), .ki = get16(&v[k + 2]),
                                                        .kd = get16(&v[k + 4]), .window_off = r->options.window_off,
                                                        .window_s = get16(&v[k + 6])};
            if (!install_options_ok(&r->options)) /* the defaults, but detection as it was */
                r->options = (struct tado_zone_options){.window_off = r->options.window_off};
            k += 8;
            if (!take_string(v, n, &k, r->source, INSTALL_SOURCE_MAX) || !install_source_ok(r->source, strlen(r->source)))
                r->source[0] = '\0'; /* none saved, or a bad one: edited here */
            if (!take_string(v, n, &k, r->measure_topic, INSTALL_TOPIC_MAX) ||
                !install_topic_ok(r->measure_topic, strlen(r->measure_topic)))
                r->measure_topic[0] = '\0';
            break;
        }
        case INSTALL_TAG_DAY: {
            /* Its room's, read before it; one that fits no room or is short is
             * left out, and the room then gets the all-week default. */
            if (n < 3 || v[1] >= SCHEDULE_DAYS || v[2] > SCHEDULE_DAY_BLOCKS || n < 3 + 4 * (size_t)v[2])
                break;
            for (size_t i = 0; i < in->n_rooms; i++) {
                if (in->rooms[i].zone != v[0])
                    continue;
                struct schedule_day *day = &in->rooms[i].schedule.day[v[1]];
                day->n = v[2];
                for (size_t b = 0; b < day->n; b++)
                    day->b[b] = (struct schedule_block){get16(&v[3 + 4 * b]), get16(&v[5 + 4 * b])};
            }
            break;
        }
        case INSTALL_TAG_DEVICE: {
            if (n < 9 || in->n_devices == INSTALL_MAX_DEVICES)
                return false;
            struct install_device *d = &in->devices[in->n_devices++];
            memcpy(d->eui, v, 8);
            d->zone = v[8];
            k = 9;
            if (!take_string(v, n, &k, d->serial, INSTALL_SERIAL_MAX) ||
                (d->serial[0] && !ha_serial_ok(d->serial, strlen(d->serial))))
                return false;
            d->locked = k < n && (v[k] & INSTALL_DEVICE_LOCKED); /* other bits: a later version's */
            k++;
            d->module = k + 2 <= n ? get16(&v[k]) : 0;
            break;
        }
        default:
            break; /* a later version's record */
        }
    }
    return false; /* no end record: cut short */
}

bool install_timezone_ok(const char *tz, size_t len)
{
    if (len > INSTALL_TIMEZONE_MAX)
        return false;
    for (size_t i = 0; i < len; i++)
        if (tz[i] <= ' ' || tz[i] > '~' || strchr("\"\\&=", tz[i]))
            return false;
    return true;
}

bool install_served_options_ok(const struct tado_zone_options *v)
{
    return v->kp >= INSTALL_KP_MIN && v->kp <= INSTALL_KP_MAX && v->ki <= INSTALL_KI_MAX && v->kd <= INSTALL_KD_MAX &&
           v->window_s >= INSTALL_WINDOW_S_MIN && v->window_s <= INSTALL_WINDOW_S_MAX && v->window_s % 60 == 0;
}

bool install_options_ok(const struct tado_zone_options *o)
{
    /* A Kd alone, with no Kp or Ki, is no stored form: the defaults have all three zero. */
    struct tado_zone_options v = tado_zone_options_served(o);
    return (tado_zone_options_own_gains(o) || !o->kd) && install_served_options_ok(&v);
}

bool install_flow_limit_ok(uint8_t c)
{
    return c == 0 || (c >= TADO_FLOW_LIMIT_MIN_C && c <= TADO_FLOW_LIMIT_MAX_C);
}

void install_empty(struct install *in)
{
    memset(in, 0, sizeof *in);
    in->stale_minutes = INSTALL_STALE_MINUTES_DEFAULT;
}

/* A room without a whole valid week heats to its setpoint all week. */
static void default_schedules(struct install *in)
{
    for (size_t i = 0; i < in->n_rooms; i++)
        if (!schedule_valid(&in->rooms[i].schedule))
            schedule_all_day(&in->rooms[i].schedule, in->rooms[i].setpoint);
}

bool install_decode(const uint8_t *blob, size_t len, struct install *in)
{
    memset(in, 0, sizeof *in);
    if (decode(blob, len, in, true)) {
        default_schedules(in);
        return true;
    }
    install_empty(in);
    return false;
}

bool install_decode_schedules(const uint8_t *blob, size_t len, struct install *in)
{
    bool whole = decode(blob, len, in, false);
    default_schedules(in);
    return whole;
}
