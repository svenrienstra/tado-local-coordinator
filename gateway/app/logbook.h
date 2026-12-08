#ifndef LOGBOOK_H
#define LOGBOOK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The gateway's recent log lines, kept for the page and a diagnostics file
 * (docs/DEBUGGING.md): a ring of whole lines in a buffer the caller gives,
 * the oldest dropped first. Each byte has a position counted from the start
 * (written), so a reader can ask for what came before a position it saw and
 * page back through it without gaps or repeats while lines keep coming. */
struct logbook {
    char *buf;
    size_t cap;
    size_t len;      /* bytes held, the newest at the end */
    size_t start;    /* where the oldest held byte is in buf */
    uint64_t written; /* bytes ever added: the position after the newest */
};

void logbook_init(struct logbook *l, char *buf, size_t cap);

/* A line, with a stamp before it ("12-08 10:15:03", or "" for none); a
 * newline is added, and newlines inside it become spaces. */
void logbook_add(struct logbook *l, const char *stamp, const char *line);

/* The held lines that end at position `before` (or the newest, for
 * UINT64_MAX), as many whole lines as fit (the end of one, when not even
 * one does), as JSON:
 * {"from":<position>,"to":<position>,"more":true|false,"text":"..."}; "more"
 * when older lines are held. The length written, 0 when cap is too small. */
size_t logbook_json(const struct logbook *l, uint64_t before, char *out, size_t cap);

#endif
