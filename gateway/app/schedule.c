#include "schedule.h"

#include <stdio.h>
#include <string.h>

#include "ha.h"
#include "tado.h"

static bool setpoint_ok(uint16_t s) { return s == SCHEDULE_OFF || ha_setpoint_ok(s); }

bool schedule_valid(const struct schedule *s)
{
    for (size_t d = 0; d < SCHEDULE_DAYS; d++) {
        const struct schedule_day *day = &s->day[d];
        if (day->n < 1 || day->n > SCHEDULE_DAY_BLOCKS || day->b[0].start != 0)
            return false;
        for (size_t i = 0; i < day->n; i++) {
            if (day->b[i].start >= 24 * 60 || !setpoint_ok(day->b[i].setpoint))
                return false;
            if (i && day->b[i].start <= day->b[i - 1].start)
                return false;
        }
    }
    return true;
}

void schedule_all_day(struct schedule *s, uint16_t setpoint)
{
    memset(s, 0, sizeof *s);
    for (size_t d = 0; d < SCHEDULE_DAYS; d++)
        s->day[d] = (struct schedule_day){.n = 1, .b = {{0, setpoint}}};
}

static int digit(char c) { return c >= '0' && c <= '9' ? c - '0' : -1; }

/* HH:MM=T at text[*at], up to end. */
static bool parse_block(const char *t, size_t end, size_t *at, struct schedule_block *b)
{
    size_t i = *at;
    if (end - i < 7 || t[i + 2] != ':' || t[i + 5] != '=')
        return false;
    int h1 = digit(t[i]), h2 = digit(t[i + 1]), m1 = digit(t[i + 3]), m2 = digit(t[i + 4]);
    if (h1 < 0 || h2 < 0 || m1 < 0 || m2 < 0 || h1 * 10 + h2 > 23 || m1 > 5)
        return false;
    b->start = (uint16_t)((h1 * 10 + h2) * 60 + m1 * 10 + m2);
    i += 6;
    size_t v = i;
    while (i < end && t[i] != ',' && t[i] != ';')
        i++;
    if (i - v == 3 && memcmp(&t[v], "off", 3) == 0) {
        b->setpoint = SCHEDULE_OFF;
    } else {
        int32_t c = ha_parse_centi(&t[v], i - v);
        if (c < 0 || !ha_setpoint_ok(c))
            return false;
        b->setpoint = (uint16_t)c;
    }
    *at = i;
    return true;
}

bool schedule_parse(const char *text, size_t len, struct schedule *out)
{
    struct schedule s;
    memset(&s, 0, sizeof s);
    size_t at = 0;
    for (size_t d = 0; d < SCHEDULE_DAYS; d++) {
        if (d) {
            if (at >= len || text[at] != ';')
                return false;
            at++;
        }
        for (;;) {
            if (s.day[d].n == SCHEDULE_DAY_BLOCKS || !parse_block(text, len, &at, &s.day[d].b[s.day[d].n]))
                return false;
            s.day[d].n++;
            if (at < len && text[at] == ',') {
                at++;
                continue;
            }
            break;
        }
    }
    if (at != len || !schedule_valid(&s))
        return false;
    *out = s;
    return true;
}

void schedule_degrees(char out[8], uint16_t setpoint)
{
    if (setpoint == SCHEDULE_OFF)
        snprintf(out, 8, "off");
    else if (setpoint % 10)
        snprintf(out, 8, "%u.%02u", setpoint / 100u, setpoint % 100u);
    else if (setpoint % 100)
        snprintf(out, 8, "%u.%u", setpoint / 100u, setpoint % 100u / 10u);
    else
        snprintf(out, 8, "%u", setpoint / 100u);
}

size_t schedule_format(const struct schedule *s, char *out, size_t cap)
{
    size_t n = 0;
    for (size_t d = 0; d < SCHEDULE_DAYS; d++) {
        for (size_t i = 0; i < s->day[d].n; i++) {
            const struct schedule_block *b = &s->day[d].b[i];
            char t[8];
            schedule_degrees(t, b->setpoint);
            int w = snprintf(out + n, cap - n, "%s%02u:%02u=%s", i ? "," : (d ? ";" : ""), b->start / 60u,
                             b->start % 60u, t);
            if (w < 0 || (size_t)w >= cap - n)
                return 0;
            n += (size_t)w;
        }
    }
    return n;
}

uint16_t schedule_at(const struct schedule *s, struct schedule_point p, struct schedule_point *start)
{
    const struct schedule_day *day = &s->day[p.day % SCHEDULE_DAYS];
    size_t i = 0;
    while (i + 1 < day->n && day->b[i + 1].start <= p.minute)
        i++;
    if (start)
        *start = (struct schedule_point){p.day % SCHEDULE_DAYS, day->b[i].start};
    return day->b[i].setpoint;
}

bool schedule_next(const struct schedule *s, struct schedule_point p, struct schedule_point *at, uint16_t *setpoint)
{
    uint16_t now = schedule_at(s, p, NULL);
    /* Every block start of the coming seven days, the rest of today first. */
    for (size_t k = 0; k <= SCHEDULE_DAYS; k++) {
        uint8_t d = (uint8_t)((p.day + k) % SCHEDULE_DAYS);
        const struct schedule_day *day = &s->day[d];
        for (size_t i = 0; i < day->n; i++) {
            if (k == 0 && day->b[i].start <= p.minute)
                continue;
            if (k == SCHEDULE_DAYS && day->b[i].start > p.minute)
                break;
            if (day->b[i].setpoint != now) {
                *at = (struct schedule_point){d, day->b[i].start};
                *setpoint = day->b[i].setpoint;
                return true;
            }
        }
    }
    return false;
}

static bool same_day(const struct schedule_day *a, const struct schedule_day *b)
{
    if (a->n != b->n)
        return false;
    for (size_t i = 0; i < a->n; i++)
        if (a->b[i].start != b->b[i].start || a->b[i].setpoint != b->b[i].setpoint)
            return false;
    return true;
}

bool schedule_equal(const struct schedule *a, const struct schedule *b)
{
    for (size_t d = 0; d < SCHEDULE_DAYS; d++)
        if (!same_day(&a->day[d], &b->day[d]))
            return false;
    return true;
}

size_t schedule_device_document(const struct schedule *s, uint8_t *out, size_t cap)
{
    struct tado_week_entry entries[SCHEDULE_DAYS][SCHEDULE_DAY_BLOCKS];
    struct tado_week_program programs[SCHEDULE_DAYS];
    size_t n = 0;
    uint8_t done = 0;
    for (size_t d = 0; d < SCHEDULE_DAYS; d++) {
        if (done & (1u << d))
            continue;
        struct tado_week_program *p = &programs[n];
        *p = (struct tado_week_program){.n = s->day[d].n, .entries = entries[n]};
        for (size_t o = d; o < SCHEDULE_DAYS; o++)
            if (same_day(&s->day[d], &s->day[o]))
                p->days |= (uint8_t)(1u << o);
        done |= p->days;
        for (size_t i = 0; i < s->day[d].n; i++) {
            const struct schedule_block *b = &s->day[d].b[i];
            entries[n][i] = (struct tado_week_entry){b->start, b->setpoint, b->setpoint != SCHEDULE_OFF};
        }
        n++;
    }
    return tado_week_document(out, cap, programs, n);
}
