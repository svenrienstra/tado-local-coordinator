/* The gateway's log for the page and diagnostics (logbook.h). */

#include <stdio.h>
#include <string.h>

#include "harness.h"
#include "logbook.h"

/* The text of a logbook_json answer, unescaped enough for these lines. */
static void text_of(const char *json, char *out, size_t cap)
{
    const char *t = strstr(json, "\"text\":\"") + 8;
    size_t n = 0;
    for (; *t && !(t[0] == '"' && t[1] == '}') && n + 1 < cap; t++) {
        if (t[0] == '\\' && t[1] == 'n')
            out[n++] = '\n', t++;
        else if (t[0] == '\\' && t[1] == '"')
            out[n++] = '"', t++;
        else
            out[n++] = *t;
    }
    out[n] = '\0';
}

static unsigned long long field(const char *json, const char *key)
{
    char k[16];
    snprintf(k, sizeof k, "\"%s\":", key);
    unsigned long long v = 0;
    sscanf(strstr(json, k) + strlen(k), "%llu", &v);
    return v;
}

static void keeps_the_newest_whole_lines(void)
{
    static char buf[64];
    struct logbook l;
    logbook_init(&l, buf, sizeof buf);
    char line[16], json[512], text[256];
    for (int i = 0; i < 10; i++) {
        snprintf(line, sizeof line, "line %d", i);
        logbook_add(&l, "10:00", line); /* 13 bytes each with stamp, space and newline */
    }
    CHECK(l.len <= sizeof buf && l.written == 130);
    CHECK(logbook_json(&l, UINT64_MAX, json, sizeof json) > 0);
    text_of(json, text, sizeof text);
    CHECK(strcmp(text, "10:00 line 6\n10:00 line 7\n10:00 line 8\n10:00 line 9\n") == 0); /* whole lines only */
    CHECK(field(json, "from") == 78 && field(json, "to") == 130 && strstr(json, "\"more\":false"));
}

/* Paging back from the newest, while lines keep coming, gives every held line
 * once; a page too small for all of them says there is more. */
static void pages_back_without_gaps(void)
{
    static char buf[4096];
    struct logbook l;
    logbook_init(&l, buf, sizeof buf);
    char line[32];
    for (int i = 0; i < 40; i++) {
        snprintf(line, sizeof line, "event %02d", i);
        logbook_add(&l, "", line);
    }
    char json[200], text[200], all[2048] = "";
    uint64_t before = UINT64_MAX;
    int pages = 0;
    for (;;) {
        logbook_json(&l, before, json, sizeof json);
        text_of(json, text, sizeof text);
        memmove(all + strlen(text), all, strlen(all) + 1); /* older in front */
        memcpy(all, text, strlen(text));
        pages++;
        if (pages == 1)
            logbook_add(&l, "", "event 40"); /* a new line meanwhile: not in this walk */
        if (!strstr(json, "\"more\":true") || field(json, "from") == field(json, "to"))
            break;
        before = field(json, "from");
    }
    CHECK(pages > 1);
    char want[2048] = "";
    for (int i = 0; i < 40; i++)
        snprintf(want + strlen(want), sizeof want - strlen(want), "event %02d\n", i);
    CHECK(strcmp(all, want) == 0);
}

static void escapes_and_flattens(void)
{
    static char buf[256];
    struct logbook l;
    logbook_init(&l, buf, sizeof buf);
    logbook_add(&l, "", "payload {\"temperature\":21}\nsecond");
    char json[256];
    logbook_json(&l, UINT64_MAX, json, sizeof json);
    CHECK(strstr(json, "\"text\":\"payload {\\\"temperature\\\":21} second\\n\"}")); /* one line */
    /* Asked for lines before what was dropped: none, from = to. */
    logbook_init(&l, buf, 32);
    for (int i = 0; i < 5; i++)
        logbook_add(&l, "", "0123456789");
    logbook_json(&l, 3, json, sizeof json);
    CHECK(field(json, "from") == field(json, "to") && strstr(json, "\"more\":false"));
    /* A line longer than all of it keeps its end. */
    logbook_add(&l, "stamp", "abcdefghijklmnopqrstuvwxyz0123456789ABCDEF");
    logbook_json(&l, UINT64_MAX, json, sizeof json);
    CHECK(strstr(json, "\"text\":\"lmnopqrstuvwxyz0123456789ABCDEF\\n\"}"));
}

/* A line too long for a page still moves paging on: its end comes, and the
 * next page holds the lines before it. */
static void a_line_too_long_for_a_page(void)
{
    static char buf[512];
    struct logbook l;
    logbook_init(&l, buf, sizeof buf);
    logbook_add(&l, "", "older");
    char big[200];
    memset(big, 'x', sizeof big - 1);
    big[sizeof big - 1] = '\0';
    logbook_add(&l, "", big);
    char json[120], text[120], all[400] = "";
    CHECK(logbook_json(&l, UINT64_MAX, json, sizeof json) > 0);
    text_of(json, text, sizeof text);
    CHECK(strlen(text) > 10 && text[strlen(text) - 1] == '\n' && field(json, "from") < field(json, "to"));
    int pages = 0;
    for (;;) { /* every page, older in front: the whole log, once */
        text_of(json, text, sizeof text);
        memmove(all + strlen(text), all, strlen(all) + 1);
        memcpy(all, text, strlen(text));
        if (!strstr(json, "\"more\":true") || ++pages > 10)
            break;
        logbook_json(&l, field(json, "from"), json, sizeof json);
    }
    char want[400];
    snprintf(want, sizeof want, "older\n%s\n", big);
    CHECK(pages > 1 && strcmp(all, want) == 0 && field(json, "from") == 0);
}

void run_logbook_tests(void)
{
    keeps_the_newest_whole_lines();
    pages_back_without_gaps();
    escapes_and_flattens();
    a_line_too_long_for_a_page();
}
