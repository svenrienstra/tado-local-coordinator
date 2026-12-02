#include "schedule.h"

#include <stdio.h>
#include <string.h>

#include "ha.h"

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

size_t schedule_format(const struct schedule *s, char *out, size_t cap)
{
    size_t n = 0;
    for (size_t d = 0; d < SCHEDULE_DAYS; d++) {
        for (size_t i = 0; i < s->day[d].n; i++) {
            const struct schedule_block *b = &s->day[d].b[i];
            char t[8];
            if (b->setpoint == SCHEDULE_OFF)
                snprintf(t, sizeof t, "off");
            else if (b->setpoint % 100)
                snprintf(t, sizeof t, "%u.%02u", b->setpoint / 100u, b->setpoint % 100u);
            else
                snprintf(t, sizeof t, "%u", b->setpoint / 100u);
            if (t[0] != 'o' && b->setpoint % 10 == 0 && b->setpoint % 100) /* 20.50 -> 20.5 */
                t[strlen(t) - 1] = '\0';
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
