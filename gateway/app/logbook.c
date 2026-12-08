#include "logbook.h"

#include <stdio.h>
#include <string.h>

void logbook_init(struct logbook *l, char *buf, size_t cap)
{
    memset(l, 0, sizeof *l);
    l->buf = buf;
    l->cap = cap;
}

/* The held byte i, 0 the oldest. */
static char at(const struct logbook *l, size_t i) { return l->buf[(l->start + i) % l->cap]; }

/* Drops the oldest whole line. */
static void drop_line(struct logbook *l)
{
    size_t n = 0;
    while (n < l->len && at(l, n) != '\n')
        n++;
    n = n < l->len ? n + 1 : l->len;
    l->start = (l->start + n) % l->cap;
    l->len -= n;
}

static void put(struct logbook *l, char c)
{
    l->buf[(l->start + l->len) % l->cap] = c;
    l->len++;
    l->written++;
}

void logbook_add(struct logbook *l, const char *stamp, const char *line)
{
    if (!l->buf || !l->cap)
        return;
    size_t sl = strlen(stamp), ll = strlen(line);
    size_t need = sl + (sl ? 1 : 0) + ll + 1;
    if (need > l->cap) { /* longer than all of it: no stamp, and the line's end */
        sl = 0;
        if (ll + 1 > l->cap)
            line += ll + 1 - l->cap, ll = l->cap - 1;
        need = ll + 1;
    }
    while (l->len + need > l->cap)
        drop_line(l);
    for (size_t i = 0; i < sl; i++)
        put(l, stamp[i]);
    if (sl)
        put(l, ' ');
    for (size_t i = 0; i < ll; i++)
        put(l, line[i] == '\n' || line[i] == '\r' ? ' ' : line[i]);
    put(l, '\n');
}

/* The bytes a character takes in a JSON string. */
static size_t json_size(char c)
{
    if (c == '"' || c == '\\' || c == '\n' || c == '\t')
        return 2;
    return (unsigned char)c < 0x20 ? 6 : 1;
}

static size_t json_put(char *out, char c)
{
    switch (c) {
    case '"': memcpy(out, "\\\"", 2); return 2;
    case '\\': memcpy(out, "\\\\", 2); return 2;
    case '\n': memcpy(out, "\\n", 2); return 2;
    case '\t': memcpy(out, "\\t", 2); return 2;
    default:
        if ((unsigned char)c < 0x20) {
            char u[7];
            snprintf(u, sizeof u, "\\u%04x", (unsigned char)c);
            memcpy(out, u, 6);
            return 6;
        }
        *out = c;
        return 1;
    }
}

size_t logbook_json(const struct logbook *l, uint64_t before, char *out, size_t cap)
{
    uint64_t oldest = l->written - l->len;
    uint64_t end = before > l->written ? l->written : before < oldest ? oldest : before;
    char head[96];
    /* Room for the head with the largest positions, and the tail. */
    size_t frame = (size_t)snprintf(head, sizeof head, "{\"from\":%llu,\"to\":%llu,\"more\":false,\"text\":\"",
                                    (unsigned long long)l->written, (unsigned long long)l->written) +
                   2 + 1;
    if (cap < frame + 1)
        return 0;
    size_t room = cap - frame - 1;
    /* Back from end, a whole line at a time, while the escaped text fits. */
    size_t e = (size_t)(end - oldest), s = e, used = 0;
    while (s > 0) {
        size_t b = s - 1; /* the newline that ends the line before s, or the oldest byte */
        size_t line_used = 0;
        while (b > 0 && at(l, b - 1) != '\n')
            b--;
        for (size_t i = b; i < s; i++)
            line_used += json_size(at(l, i));
        if (used + line_used > room) {
            if (used == 0) /* the newest alone does not fit: its end, so paging moves on */
                while (s > b && used + json_size(at(l, s - 1)) <= room)
                    used += json_size(at(l, --s));
            break;
        }
        used += line_used;
        s = b;
    }
    size_t n = (size_t)snprintf(out, cap, "{\"from\":%llu,\"to\":%llu,\"more\":%s,\"text\":\"",
                                (unsigned long long)(oldest + s), (unsigned long long)(oldest + e), s > 0 ? "true" : "false");
    for (size_t i = s; i < e; i++)
        n += json_put(out + n, at(l, i));
    memcpy(out + n, "\"}", 3);
    return n + 2;
}
