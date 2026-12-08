#include "web.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hexstr.h"
#include "out.h"
#include "schedule.h"

/* --- answers ---------------------------------------------------------------- */

static void reset(struct out *o)
{
    o->len = 0;
    o->full = false;
}

static int answer(struct out *o, int status, const char *error)
{
    if (error) {
        reset(o);
        put(o, "{\"error\":\"%s\"}", error);
    }
    if (o->full) {
        reset(o);
        put(o, "{\"error\":\"answer too long\"}");
        return 500;
    }
    return status;
}

static int ok(struct out *o)
{
    put(o, "{}");
    return answer(o, 200, NULL);
}

/* What a ha_*_state writer wrote into o, in place. */
static void wrote(struct out *o, size_t n)
{
    if (n == 0)
        o->full = true;
    o->len += n;
}

/* --- the state -------------------------------------------------------------- */

static const char *pair_state(enum gateway_pair_state s)
{
    static const char *const names[] = {
        [GATEWAY_PAIR_IDLE] = "idle",     [GATEWAY_PAIR_OPEN] = "open",     [GATEWAY_PAIR_JOINING] = "joining",
        [GATEWAY_PAIR_JOINED] = "joined", [GATEWAY_PAIR_FAILED] = "failed", [GATEWAY_PAIR_CLOSED] = "closed",
    };
    return names[s];
}

/* The schedule's next change as the page shows it, in the home's time:
 * "next_at":"22:30" today or "Tue 06:30", "next_setpoint" centi-degrees, 0
 * off. */
static void put_next(struct gateway *g, struct out *o, const struct gateway_room *r)
{
    time_t now = (time_t)g->ops.unix_time(g->ops.ctx), at = (time_t)r->sched_next_unix;
    struct tm tn, ta;
    localtime_r(&now, &tn);
    localtime_r(&at, &ta);
    char text[16];
    bool today = tn.tm_yday == ta.tm_yday && tn.tm_year == ta.tm_year;
    strftime(text, sizeof text, today ? "%H:%M" : "%a %H:%M", &ta);
    put(o, ",\"next_at\":\"%s\",\"next_setpoint\":%u", text, r->sched_next_setpoint);
}

static void put_state(struct gateway *g, struct out *o)
{
    char e[17];
    put(o, "{\"cc1312\":%s,\"clock\":%s,\"home\":%lu,\"away\":%s,\"stale_minutes\":%u,\"flow_limit\":%u,\"timezone\":\"%s\",\"timezone_name\":\"%s\",\"boost_setpoint\":%u,\"boost_minutes\":%u,\"setpoint_min\":%u,\"setpoint_max\":%u,\"room_max\":%u,\"day_blocks\":%u,",
        g->configured ? "true" : "false", g->ops.unix_time(g->ops.ctx) ? "true" : "false",
        (unsigned long)g->id.home_id, g->away ? "true" : "false", g->stale_minutes, g->flow_limit_c, g->timezone, g->timezone_name, GATEWAY_BOOST_SETPOINT, GATEWAY_BOOST_MS / 60000u, HA_SETPOINT_MIN, HA_SETPOINT_MAX, SESSION_MAX_MEMBERS, SCHEDULE_DAY_BLOCKS);
    /* The weather curve: on or off, the outdoor sensor's topic and reading,
     * and the limit served now. */
    put(o, "\"flow_curve\":%s,\"flow_served\":%u,\"outdoor_topic\":\"%s\",", g->flow_curve ? "true" : "false",
        g->served_flow_c, g->outdoor_topic);
    if (g->has_outdoor)
        put(o, "\"outdoor\":%s%d.%02d,\"outdoor_age_s\":%lu,", g->outdoor < 0 ? "-" : "",
            (g->outdoor < 0 ? -g->outdoor : g->outdoor) / 100, (g->outdoor < 0 ? -g->outdoor : g->outdoor) % 100,
            (unsigned long)((gateway_now_ms(g) - g->outdoor_ms) / 1000u));
    const struct gateway_resources *res = &g->resources;
    put(o, "\"resources\":{\"heap_free\":%lu,\"heap_min_free\":%lu,\"heap_largest\":%lu,\"stack_min_free\":%lu,"
           "\"psram_free\":%lu,\"uptime_s\":%lu,\"reset_reason\":\"%s\",\"firmware\":\"%s\"},",
        (unsigned long)res->heap_free, (unsigned long)res->heap_min_free, (unsigned long)res->heap_largest,
        (unsigned long)res->stack_min_free, (unsigned long)res->psram_free, (unsigned long)res->uptime_s,
        res->reset_reason ? res->reset_reason : "unknown", res->firmware ? res->firmware : "unknown");
    put(o, "\"pair\":{\"state\":\"%s\",\"left\":%lu", pair_state(g->pair), (unsigned long)gateway_pair_left(g));
    if (g->pair == GATEWAY_PAIR_JOINED)
        put(o, ",\"joined\":\"%s\"", eui_str(g->pair_joined, e));
    put(o, "},\"rooms\":[");
    bool first = true;
    for (size_t i = 0; i < INSTALL_MAX_ROOMS; i++) {
        const struct gateway_room *r = &g->rooms[i];
        if (!r->used)
            continue;
        const struct gateway_device *owner = gateway_owner(g, r->zone);
        char oe[17];
        put(o, "%s{\"zone\":%u,\"name\":\"%s\",\"setpoint\":%u,\"away_setpoint\":%u,\"off\":%s,\"auto\":%s,\"boost_left\":%lu,"
               "\"owner\":%s%s%s,\"state\":",
            first ? "" : ",", r->zone, r->name, r->setpoint, r->away_setpoint, r->off ? "true" : "false",
            r->auto_mode ? "true" : "false",
            (unsigned long)gateway_boost_left(g, r->zone), owner ? "\"" : "", owner ? eui_str(owner->eui, oe) : "null",
            owner ? "\"" : "");
        if (!o->full)
            wrote(o, ha_zone_state(o->buf + o->len, o->cap - o->len, &r->r, &r->target));
        if (r->auto_mode && r->sched_has_next)
            put_next(g, o, r);
        if (r->source[0])
            put(o, ",\"source\":\"%s\"", r->source);
        if (r->gateway_measures)
            put(o, ",\"measured_by\":\"gateway\"");
        if (r->gateway_drives)
            put(o, ",\"driven\":true");
        if (r->measure_topic[0])
            put(o, ",\"measure_topic\":\"%s\"", r->measure_topic);
        if (r->has_sent_temp)
            put(o, ",\"sent_temperature\":%d.%02d,\"sent_age_s\":%lu,\"sent_max_s\":%lu", r->sent_temp / 100,
                r->sent_temp % 100, (unsigned long)((gateway_now_ms(g) - r->sent_temp_ms) / 1000u),
                (unsigned long)(r->sent_max_ms / 1000u));
        if (r->ctl_source != GATEWAY_MEASURE_NONE)
            put(o, ",\"controller\":{\"demand\":%u,\"on\":\"%s\"}", r->ctl_demand,
                r->ctl_source == GATEWAY_MEASURE_SENT ? "sent" : "device");
        put(o, "}");
        first = false;
    }
    put(o, "],\"devices\":[");
    first = true;
    for (size_t i = 0; i < INSTALL_MAX_DEVICES; i++) {
        const struct gateway_device *d = &g->devices[i];
        if (!d->used)
            continue;
        put(o, "%s{\"eui\":\"%s\",\"serial\":\"%s\",\"zone\":%u,\"waiting\":%s,", first ? "" : ",",
            eui_str(d->eui, e), d->d.serial, d->zone, d->waiting ? "true" : "false");
        if (d->d.kind == HA_KIND_THERMOSTAT) /* the interface module id held, 0 for none */
            put(o, "\"module\":%u,\"module_family\":\"%s\",", d->d.module,
                d->d.module ? tado_module_family(d->d.module) : "none");
        put(o, "\"state\":");
        if (!o->full)
            wrote(o, ha_device_state(o->buf + o->len, o->cap - o->len, &d->d));
        put(o, "}");
        first = false;
    }
    put(o, "]}");
}

/* --- requests --------------------------------------------------------------- */

enum web_field web_form(const char *body, size_t len, const char *key, char *out, size_t cap)
{
    size_t klen = strlen(key);
    for (size_t at = 0; at < len;) {
        size_t end = at;
        while (end < len && body[end] != '&')
            end++;
        if (end - at > klen && memcmp(&body[at], key, klen) == 0 && body[at + klen] == '=') {
            size_t n = 0;
            for (size_t i = at + klen + 1; i < end; i++) {
                char c = body[i];
                if (c == '+') {
                    c = ' ';
                } else if (c == '%') {
                    int hi = i + 2 < end ? hex_digit(body[i + 1]) : -1, lo = hi >= 0 ? hex_digit(body[i + 2]) : -1;
                    if (lo < 0)
                        return WEB_FIELD_BAD;
                    c = (char)(hi << 4 | lo);
                    i += 2;
                }
                if (n + 1 >= cap || c == '\0')
                    return WEB_FIELD_BAD;
                out[n++] = c;
            }
            out[n] = '\0';
            return WEB_FIELD_OK;
        }
        at = end + 1;
    }
    return WEB_FIELD_MISSING;
}

/* A decimal number 0..max that is the whole string, or -1. */
static long number(const char *s, unsigned long max)
{
    char *end;
    unsigned long v = strtoul(s, &end, 10);
    return s[0] >= '0' && s[0] <= '9' && *end == '\0' && v <= max ? (long)v : -1;
}

/* A form field of 1 or 0. */
static enum web_field form_flag(const char *body, size_t len, const char *key, bool *out)
{
    char v[4];
    enum web_field f = web_form(body, len, key, v, sizeof v);
    if (f == WEB_FIELD_OK && (strcmp(v, "1") == 0 || strcmp(v, "0") == 0))
        *out = v[0] == '1';
    else if (f == WEB_FIELD_OK)
        f = WEB_FIELD_BAD;
    return f;
}

/* A form field of degrees C in the setpoint range, in centi-C; with allow_off
 * also "off" (0). */
static enum web_field form_centi(const char *body, size_t len, const char *key, bool allow_off, int32_t *out)
{
    char v[32];
    enum web_field f = web_form(body, len, key, v, sizeof v);
    if (f != WEB_FIELD_OK)
        return f;
    *out = allow_off && strcmp(v, "off") == 0 ? 0 : ha_parse_centi(v, strlen(v));
    return (*out == 0 && allow_off) || ha_setpoint_ok(*out) ? WEB_FIELD_OK : WEB_FIELD_BAD;
}

static int range_error(struct out *o, const char *key)
{
    char error[64];
    snprintf(error, sizeof error, "%s: %u-%u degrees C", key, HA_SETPOINT_MIN / 100, HA_SETPOINT_MAX / 100);
    return answer(o, 400, error);
}

/* A form field of a whole number 0..max. */
static enum web_field form_number(const char *body, size_t len, const char *key, unsigned long max, long *out)
{
    char v[12];
    enum web_field f = web_form(body, len, key, v, sizeof v);
    if (f == WEB_FIELD_OK && (*out = number(v, max)) < 0)
        f = WEB_FIELD_BAD;
    return f;
}

static int options_error(struct out *o)
{
    char error[96];
    snprintf(error, sizeof error, "kp %u-%u, ki 0-%u, kd 0-%u, window_minutes %u-%u", INSTALL_KP_MIN, INSTALL_KP_MAX,
             INSTALL_KI_MAX, INSTALL_KD_MAX, INSTALL_WINDOW_S_MIN / 60u, INSTALL_WINDOW_S_MAX / 60u);
    return answer(o, 400, error);
}

/* GET: the room's controller and open-window options as served (the
 * defaults filled in); POST kp, ki, kd (all three), window=1|0,
 * window_minutes=<n>, or defaults=1 alone. */
static int room_options(struct gateway *g, const struct gateway_room *r, bool get, const char *body, size_t len,
                        struct out *o)
{
    struct tado_zone_options t = r->options;
    if (get) {
        struct tado_zone_options v = tado_zone_options_served(&t);
        put(o, "{\"kp\":%u,\"ki\":%u,\"kd\":%u,\"window\":%s,\"window_minutes\":%u,\"default_gains\":%s,"
               "\"limits\":{\"kp\":[%u,%u],\"ki\":[0,%u],\"kd\":[0,%u],\"window_minutes\":[%u,%u]}}",
            v.kp, v.ki, v.kd, v.window_off ? "false" : "true", v.window_s / 60u, tado_zone_options_own_gains(&t) ? "false" : "true",
            INSTALL_KP_MIN, INSTALL_KP_MAX, INSTALL_KI_MAX, INSTALL_KD_MAX,
            INSTALL_WINDOW_S_MIN / 60u, INSTALL_WINDOW_S_MAX / 60u);
        return answer(o, 200, NULL);
    }
    bool defaults = false, window = false;
    long kp = 0, ki = 0, kd = 0, minutes = 0;
    enum web_field reset = form_flag(body, len, "defaults", &defaults);
    enum web_field fp = form_number(body, len, "kp", 65535, &kp), fi = form_number(body, len, "ki", 65535, &ki),
                   fd = form_number(body, len, "kd", 65535, &kd);
    enum web_field fw = form_flag(body, len, "window", &window);
    enum web_field fm = form_number(body, len, "window_minutes", 65535 / 60, &minutes);
    if (reset == WEB_FIELD_OK && defaults) {
        if (fp != WEB_FIELD_MISSING || fi != WEB_FIELD_MISSING || fd != WEB_FIELD_MISSING ||
            fw != WEB_FIELD_MISSING || fm != WEB_FIELD_MISSING)
            return answer(o, 400, "defaults=1 goes alone");
        t = (struct tado_zone_options){0};
    } else {
        if (reset != WEB_FIELD_MISSING)
            return answer(o, 400, "defaults: 1");
        if (fp == WEB_FIELD_MISSING && fw == WEB_FIELD_MISSING && fm == WEB_FIELD_MISSING)
            return answer(o, 400, "kp, ki and kd, window, window_minutes or defaults required");
        if (fp == WEB_FIELD_BAD || fi == WEB_FIELD_BAD || fd == WEB_FIELD_BAD ||
            (fp == WEB_FIELD_MISSING) != (fi == WEB_FIELD_MISSING) ||
            (fp == WEB_FIELD_MISSING) != (fd == WEB_FIELD_MISSING))
            return answer(o, 400, "kp, ki and kd: whole numbers, all three");
        if (fw == WEB_FIELD_BAD)
            return answer(o, 400, "window: 1 or 0");
        if (fm == WEB_FIELD_BAD)
            return answer(o, 400, "window_minutes: a whole number");
        struct tado_zone_options v = tado_zone_options_served(&t);
        if (fp == WEB_FIELD_OK)
            v.kp = (uint16_t)kp, v.ki = (uint16_t)ki, v.kd = (uint16_t)kd;
        if (fw == WEB_FIELD_OK)
            v.window_off = !window;
        if (fm == WEB_FIELD_OK)
            v.window_s = (uint16_t)(minutes * 60);
        /* As served, so a 0 cannot slip through as "the default". */
        if (!install_served_options_ok(&v))
            return options_error(o);
        t = tado_zone_options_stored(&v);
    }
    return gateway_set_room_options(g, r->zone, &t) ? ok(o) : options_error(o);
}

static int rooms(struct gateway *g, bool get, const char *rest, const char *body, size_t len, struct out *o)
{
    char name[INSTALL_NAME_MAX + 2];
    enum web_field named = web_form(body, len, "name", name, sizeof name);
    if (*rest == '\0') {
        if (get)
            return answer(o, 404, "not found");
        if (named != WEB_FIELD_OK)
            return answer(o, 400, "name required");
        uint8_t zone = gateway_add_room(g, name);
        if (!zone)
            return answer(o, 400, "bad name, or no room left");
        put(o, "{\"zone\":%u}", zone);
        return answer(o, 200, NULL);
    }
    if (*rest++ != '/')
        return answer(o, 404, "not found");
    char *end;
    unsigned long zone = rest[0] >= '0' && rest[0] <= '9' ? strtoul(rest, &end, 10) : 0;
    const struct gateway_room *r = zone && zone <= 255 ? gateway_room(g, (uint8_t)zone) : NULL;
    if (!r || (*end != '\0' && *end != '/'))
        return answer(o, 404, "no such room");
    rest = end;
    if (strcmp(rest, "/schedule") == 0) {
        /* GET: the room's week; POST schedule=<week>: a new one. Both in
         * schedule.h's text form. */
        char text[SCHEDULE_TEXT_MAX + 1];
        if (get) {
            if (!schedule_format(&r->schedule, text, sizeof text))
                return answer(o, 500, "schedule does not fit");
            put(o, "{\"schedule\":\"%s\"}", text);
            return answer(o, 200, NULL);
        }
        if (r->source[0])
            return answer(o, 409, "its week comes from elsewhere (source): set source=none first");
        struct schedule sched;
        if (web_form(body, len, "schedule", text, sizeof text) != WEB_FIELD_OK ||
            !schedule_parse(text, strlen(text), &sched))
            return answer(o, 400, "schedule: each day from 00:00, up to " STR(SCHEDULE_DAY_BLOCKS) " blocks of HH:MM=degrees or off, days "
                                  "separated by ;");
        gateway_set_schedule(g, (uint8_t)zone, &sched);
        return ok(o);
    }
    if (strcmp(rest, "/options") == 0)
        return room_options(g, r, get, body, len, o);
    if (strcmp(rest, "/source") == 0 && !get) {
        /* source=none: its week is edited here again (or the name of its sender). */
        char v[INSTALL_SOURCE_MAX + 1];
        if (web_form(body, len, "source", v, sizeof v) != WEB_FIELD_OK ||
            !gateway_set_room_source(g, r->zone, v, strlen(v)))
            return answer(o, 400, "source: none, or a name of up to " STR(INSTALL_SOURCE_MAX) " bytes without quotes or backslashes");
        return ok(o);
    }
    if (strcmp(rest, "/measure") == 0 && !get) {
        /* by=gateway: the temperature sent for it (zones 1-99); by=device;
         * topic=<topic>: also read from there ("" none); drive=1|0: the
         * gateway owns the room on air (measured by it only). Any of them. */
        char v[8], topic[INSTALL_TOPIC_MAX + 2], dv[4];
        enum web_field fb = web_form(body, len, "by", v, sizeof v), ft = web_form(body, len, "topic", topic, sizeof topic);
        enum web_field fd = web_form(body, len, "drive", dv, sizeof dv);
        bool by_gateway = fb == WEB_FIELD_OK && strcmp(v, "gateway") == 0;
        if (fd != WEB_FIELD_MISSING && (fd != WEB_FIELD_OK || (strcmp(dv, "1") != 0 && strcmp(dv, "0") != 0)))
            return answer(o, 400, "drive: 1 or 0");
        bool drive = fd == WEB_FIELD_OK && dv[0] == '1';
        if ((fb == WEB_FIELD_MISSING && ft == WEB_FIELD_MISSING && fd == WEB_FIELD_MISSING) ||
            (fb != WEB_FIELD_MISSING && (fb != WEB_FIELD_OK || (!by_gateway && strcmp(v, "device") != 0))))
            return answer(o, 400, "by: gateway (zones 1-" STR(INSTALL_MEASURED_ZONE_MAX) ") or device; topic; or drive");
        if (drive && !(by_gateway || (fb == WEB_FIELD_MISSING && r->gateway_measures)))
            return answer(o, 400, "drive: only for a room the gateway measures");
        if (by_gateway && r->zone > INSTALL_MEASURED_ZONE_MAX) /* before anything changes */
            return answer(o, 400, "by: gateway (zones 1-" STR(INSTALL_MEASURED_ZONE_MAX) ") or device");
        if (ft != WEB_FIELD_MISSING && (ft != WEB_FIELD_OK || !gateway_set_room_measure_topic(g, r->zone, topic)))
            return answer(o, 400, "topic: up to " STR(INSTALL_TOPIC_MAX) " bytes, no + or #, quotes or backslashes");
        if (fb == WEB_FIELD_OK && !gateway_set_room_measured(g, r->zone, by_gateway))
            return answer(o, 400, "by: gateway (zones 1-" STR(INSTALL_MEASURED_ZONE_MAX) ") or device");
        if (fd == WEB_FIELD_OK && !gateway_set_room_driven(g, r->zone, drive))
            return answer(o, 400, "drive: only for a room the gateway measures");
        return ok(o);
    }
    if (strcmp(rest, "/window") == 0 && !get) {
        /* state=open|closed (a window sensor) or reset (a person). */
        char v[8];
        enum session_window w;
        if (web_form(body, len, "state", v, sizeof v) != WEB_FIELD_OK || !gateway_window_word(v, strlen(v), &w))
            return answer(o, 400, "state: open, closed or reset");
        return gateway_window(g, r->zone, w) ? ok(o) : answer(o, 409, "the room has no device");
    }
    if (get)
        return answer(o, 404, "not found");
    if (strcmp(rest, "/delete") == 0) {
        gateway_delete_room(g, (uint8_t)zone);
    } else if (*rest == '\0') {
        /* All checked before any changes anything. */
        int32_t c = 0, a = 0;
        bool boost = false, off = false;
        enum web_field setpoint = form_centi(body, len, "setpoint", false, &c);
        enum web_field away = form_centi(body, len, "away_setpoint", true, &a);
        enum web_field boosting = form_flag(body, len, "boost", &boost);
        enum web_field switching = form_flag(body, len, "off", &off);
        char mode[8];
        enum web_field moded = web_form(body, len, "mode", mode, sizeof mode);
        bool auto_mode = moded == WEB_FIELD_OK && strcmp(mode, "auto") == 0;
        if (moded == WEB_FIELD_OK && !auto_mode && strcmp(mode, "heat") != 0)
            moded = WEB_FIELD_BAD;
        if (named == WEB_FIELD_OK && !install_name_ok(name, strlen(name)))
            named = WEB_FIELD_BAD;
        if (named == WEB_FIELD_MISSING && setpoint == WEB_FIELD_MISSING && away == WEB_FIELD_MISSING &&
            boosting == WEB_FIELD_MISSING && switching == WEB_FIELD_MISSING && moded == WEB_FIELD_MISSING)
            return answer(o, 400, "name, setpoint, away_setpoint, off, mode or boost required");
        if (moded == WEB_FIELD_BAD)
            return answer(o, 400, "mode: heat or auto");
        /* A mode turns the room on, and says what a setpoint means. */
        if (moded == WEB_FIELD_OK && (switching == WEB_FIELD_OK || boosting == WEB_FIELD_OK || setpoint == WEB_FIELD_OK))
            return answer(o, 400, "mode and off, boost or setpoint: one at a time");
        if (named == WEB_FIELD_BAD)
            return answer(o, 400, "bad name");
        if (setpoint == WEB_FIELD_BAD)
            return range_error(o, "setpoint");
        if (away == WEB_FIELD_BAD)
            return range_error(o, "away_setpoint");
        if (boosting == WEB_FIELD_BAD)
            return answer(o, 400, "boost: 1 or 0");
        if (switching == WEB_FIELD_BAD)
            return answer(o, 400, "off: 1 or 0");
        if (boosting == WEB_FIELD_OK && switching == WEB_FIELD_OK)
            return answer(o, 400, "boost and off: one at a time");
        /* A setpoint ends a boost: the two together would contradict. */
        if (boosting == WEB_FIELD_OK && setpoint == WEB_FIELD_OK)
            return answer(o, 400, "boost and setpoint: one at a time");
        /* The boost first: the only change that can still be refused. */
        if (boosting == WEB_FIELD_OK) {
            static const char *const WHY[] = {[GATEWAY_BOOST_NO_ROOM] = "boost: no such room",
                                              [GATEWAY_BOOST_OFF] = "boost: the room is off",
                                              [GATEWAY_BOOST_NO_DEVICE] = "boost: the room has no device",
                                              [GATEWAY_BOOST_NONE] = "boost: none runs"};
            enum gateway_boost b = gateway_boost(g, (uint8_t)zone, boost);
            if (b != GATEWAY_BOOST_OK)
                return answer(o, 409, WHY[b]);
        }
        if (named == WEB_FIELD_OK)
            gateway_rename_room(g, (uint8_t)zone, name);
        if (setpoint == WEB_FIELD_OK)
            gateway_set_setpoint(g, (uint8_t)zone, (uint16_t)c);
        if (away == WEB_FIELD_OK)
            gateway_set_away_setpoint(g, (uint8_t)zone, (uint16_t)a);
        if (switching == WEB_FIELD_OK)
            gateway_set_off(g, (uint8_t)zone, off);
        if (moded == WEB_FIELD_OK)
            gateway_set_auto(g, (uint8_t)zone, auto_mode);
    } else {
        return answer(o, 404, "not found");
    }
    return ok(o);
}

static int devices(struct gateway *g, const char *rest, const char *body, size_t len, struct out *o)
{
    uint8_t eui[8];
    char value[8];
    const struct gateway_device *dev =
        *rest++ == '/' && eui_parse(rest, strlen(rest), eui) ? gateway_device(g, eui) : NULL;
    if (!dev)
        return answer(o, 404, "no such device");
    bool lock = false, config = false, reboot = false;
    if (form_flag(body, len, "reboot", &reboot) == WEB_FIELD_OK && reboot)
        return gateway_reboot(g, eui) ? ok(o) : answer(o, 409, "reboot: busy");
    if (form_flag(body, len, "config", &config) == WEB_FIELD_OK && config)
        return gateway_write_config(g, eui) ? ok(o) : answer(o, 409, "config: not a valve in a room, or busy");
    enum web_field moduled = web_form(body, len, "module", value, sizeof value);
    if (moduled != WEB_FIELD_MISSING) {
        /* The boiler interface module id, with the id held as current (0:
         * none), so that a held id is never replaced by mistake. */
        long module = moduled == WEB_FIELD_OK ? number(value, 65535) : -1;
        enum web_field cur = web_form(body, len, "current", value, sizeof value);
        long current = cur == WEB_FIELD_MISSING ? 0 : cur == WEB_FIELD_OK ? number(value, 65535) : -1;
        if (module < 0 || current < 0)
            return answer(o, 400, module < 0 ? "module: an id 0-65535" : "current: an id 0-65535");
        switch (gateway_set_module(g, eui, (uint16_t)module, (uint16_t)current)) {
        case GATEWAY_MODULE_SET:
            return ok(o);
        case GATEWAY_MODULE_NO_THERMOSTAT:
            return answer(o, 409, "module: not a wall thermostat");
        case GATEWAY_MODULE_REFUSED:
            return answer(o, 400, "module: an id that drives no boiler (0, 112, 200, 202, 7fff or unknown)");
        case GATEWAY_MODULE_CONFLICT: {
            char error[64];
            snprintf(error, sizeof error, "module: current must be the id held, %u", dev->d.module);
            return answer(o, 409, error);
        }
        }
    }
    enum web_field locking = form_flag(body, len, "lock", &lock);
    enum web_field zoned = web_form(body, len, "zone", value, sizeof value);
    long zone = zoned == WEB_FIELD_OK ? number(value, 255) : -1;
    if (locking == WEB_FIELD_MISSING && zone < 0)
        return answer(o, 400, zoned == WEB_FIELD_MISSING ? "zone or lock required" : "bad zone");
    if (locking == WEB_FIELD_BAD || (zoned != WEB_FIELD_MISSING && zone < 0))
        return answer(o, 400, locking == WEB_FIELD_BAD ? "lock: 1 or 0" : "bad zone");
    if (locking == WEB_FIELD_OK && dev->d.kind != HA_KIND_VALVE)
        return answer(o, 409, "lock: not a valve");
    if (zone >= 0 && !gateway_assign(g, eui, (uint8_t)zone))
        return answer(o, 409, "no such room, or it is full");
    if (locking == WEB_FIELD_OK)
        gateway_set_lock(g, eui, lock);
    return ok(o);
}

int web_handle(struct gateway *g, const char *method, const char *path, const char *body, size_t body_len,
               char *out, size_t cap)
{
    struct out o = {out, cap, 0, false};
    out[0] = '\0';
    bool get = strcmp(method, "GET") == 0, post = strcmp(method, "POST") == 0;
    if (get && strcmp(path, "/api/state") == 0) {
        put_state(g, &o);
        return answer(&o, 200, NULL);
    }
    if (get && strcmp(path, "/api/sensors") == 0) {
        /* Zigbee2MQTT's temperature sensors, as topics to offer for a room. */
        put(&o, "{\"topics\":[");
        for (size_t i = 0; i < g->n_sensor_topics; i++)
            put(&o, "%s\"%s\"", i ? "," : "", g->sensor_topics[i]);
        put(&o, "],\"more\":%s}", g->more_sensors ? "true" : "false");
        return answer(&o, 200, NULL);
    }
    if (strncmp(path, "/api/rooms", 10) == 0 && (get || post))
        return rooms(g, get, path + 10, body, body_len, &o);
    if (!post)
        return answer(&o, get ? 404 : 405, get ? "not found" : "method not allowed");
    if (strcmp(path, "/api/pair") == 0) {
        if (!gateway_pair(g, GATEWAY_PAIR_WINDOW_S))
            return answer(&o, 409, "no pair window: the radio is not ready, a device is joining, or the device "
                                   "table is full");
        return ok(&o);
    }
    if (strcmp(path, "/api/pair/close") == 0) {
        gateway_close_pair(g);
        return ok(&o);
    }
    if (strcmp(path, "/api/settings") == 0) {
        char value[8], tz[INSTALL_TIMEZONE_MAX + 2], tz_name[INSTALL_TIMEZONE_MAX + 2];
        struct gateway_settings set = {0};
        enum web_field f = web_form(body, body_len, "stale_minutes", value, sizeof value);
        set.has_stale_minutes = f != WEB_FIELD_MISSING;
        set.stale_minutes = f == WEB_FIELD_OK ? number(value, 65535) : -1;
        f = web_form(body, body_len, "flow_limit", value, sizeof value);
        set.has_flow_limit = f != WEB_FIELD_MISSING;
        set.flow_limit_c = f == WEB_FIELD_OK ? number(value, 255) : -1;
        f = web_form(body, body_len, "timezone", tz, sizeof tz);
        set.has_timezone = f != WEB_FIELD_MISSING;
        set.timezone = f == WEB_FIELD_OK ? tz : NULL;
        f = web_form(body, body_len, "timezone_name", tz_name, sizeof tz_name);
        set.has_timezone_name = f != WEB_FIELD_MISSING;
        set.timezone_name = f == WEB_FIELD_OK ? tz_name : NULL;
        f = form_flag(body, body_len, "flow_curve", &set.flow_curve);
        if (f == WEB_FIELD_BAD)
            return answer(&o, 400, "flow_curve: 1 or 0");
        set.has_flow_curve = f == WEB_FIELD_OK;
        char outdoor[INSTALL_TOPIC_MAX + 2]; /* one more: a longer one is refused, not cut */
        f = web_form(body, body_len, "outdoor_topic", outdoor, sizeof outdoor);
        set.has_outdoor_topic = f != WEB_FIELD_MISSING;
        set.outdoor_topic = f == WEB_FIELD_OK ? outdoor : NULL;
        const char *error = gateway_apply_settings(g, &set);
        return error ? answer(&o, 400, error) : ok(&o);
    }
    if (strcmp(path, "/api/home") == 0) {
        bool away;
        if (form_flag(body, body_len, "away", &away) != WEB_FIELD_OK)
            return answer(&o, 400, "away: 1 or 0");
        gateway_set_away(g, away);
        return ok(&o);
    }
    if (strncmp(path, "/api/devices", 12) == 0)
        return devices(g, path + 12, body, body_len, &o);
    return answer(&o, 404, "not found");
}

/* --- authorization ---------------------------------------------------------- */

static size_t base64(const uint8_t *in, size_t len, char *out, size_t cap)
{
    static const char abc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t n = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < len ? (uint32_t)in[i + 1] << 8 : 0) |
                     (i + 2 < len ? in[i + 2] : 0);
        if (n + 4 >= cap)
            return 0;
        out[n++] = abc[v >> 18 & 63];
        out[n++] = abc[v >> 12 & 63];
        out[n++] = i + 1 < len ? abc[v >> 6 & 63] : '=';
        out[n++] = i + 2 < len ? abc[v & 63] : '=';
    }
    out[n] = '\0';
    return n;
}

bool web_auth_ok(const char *header, const char *user, const char *password)
{
    char plain[128], want[200];
    int n = snprintf(plain, sizeof plain, "%s:%s", user, password);
    if (!header || !*password || n < 0 || (size_t)n >= sizeof plain ||
        !base64((const uint8_t *)plain, (size_t)n, want, sizeof want) || strncmp(header, "Basic ", 6) != 0)
        return false;
    /* Compared in full whatever matches, so the time says nothing. */
    const char *got = header + 6;
    size_t wl = strlen(want), gl = strlen(got);
    unsigned diff = wl != gl;
    for (size_t i = 0; i < wl; i++)
        diff |= (unsigned)(want[i] ^ (i < gl ? got[i] : 0));
    return diff == 0;
}
