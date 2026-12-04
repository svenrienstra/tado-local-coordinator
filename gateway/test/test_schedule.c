/* The weekly program: its text form, what is in force and when it changes. */

#include <string.h>

#include "harness.h"
#include "schedule.h"
#include "tado.h"

/* A workday and a weekend, as one would set them. */
static const char WEEK[] = "00:00=17,06:30=21,08:30=18,17:00=21,22:30=17;"
                           "00:00=17,06:30=21,08:30=18,17:00=21,22:30=17;"
                           "00:00=17,06:30=21,08:30=18,17:00=21,22:30=17;"
                           "00:00=17,06:30=21,08:30=18,17:00=21,22:30=17;"
                           "00:00=17,06:30=21,08:30=18,17:00=21,23:30=17;"
                           "00:00=17,08:00=20.5,23:30=off;"
                           "00:00=off,08:00=20.5,22:00=17";

static void the_text_form_round_trips(void)
{
    struct schedule s;
    CHECK(schedule_parse(WEEK, strlen(WEEK), &s) && schedule_valid(&s));
    CHECK(s.day[0].n == 5 && s.day[0].b[1].start == 6 * 60 + 30 && s.day[0].b[1].setpoint == 2100);
    CHECK(s.day[5].b[1].setpoint == 2050 && s.day[5].b[2].setpoint == SCHEDULE_OFF);
    char out[SCHEDULE_TEXT_MAX];
    size_t n = schedule_format(&s, out, sizeof out);
    CHECK(n == strlen(WEEK) && memcmp(out, WEEK, n) == 0);

    /* The largest week fits SCHEDULE_TEXT_MAX. */
    struct schedule big;
    memset(&big, 0, sizeof big); /* the padding too, for the memcmp */
    for (size_t d = 0; d < SCHEDULE_DAYS; d++) {
        big.day[d].n = SCHEDULE_DAY_BLOCKS;
        for (size_t i = 0; i < SCHEDULE_DAY_BLOCKS; i++)
            big.day[d].b[i] = (struct schedule_block){(uint16_t)(i ? 23 * 60 + 50 - (SCHEDULE_DAY_BLOCKS - i) : 0),
                                                       2475};
    }
    CHECK(schedule_valid(&big));
    n = schedule_format(&big, out, sizeof out);
    CHECK(n > 0 && schedule_parse(out, n, &s) && memcmp(&s, &big, sizeof s) == 0);
    CHECK(schedule_format(&big, out, 40) == 0); /* too small: nothing */
}

/* Refused, and the schedule held stays as it was. */
static void a_bad_text_is_refused(void)
{
    static const char *const bad[] = {
        "",                                                     /* no days */
        "00:00=17",                                             /* one day of seven */
        "06:00=17;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17", /* not from midnight */
        "00:00=17,08:00=20,07:00=18;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17", /* backwards */
        "00:00=17,00:00=20;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17", /* the same time twice */
        "00:00=30;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17",  /* over 25 C */
        "00:00=4;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17",   /* under 5 C */
        "00:00=17;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17", /* eight days */
        "24:00=17;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17",
        "00:60=17;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17",
        "00:00=hot;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17",
        "00:00=17,;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17",
        "00:00=17,01:00=17,02:00=17,03:00=17,04:00=17,05:00=17,06:00=17,07:00=17,08:00=17,09:00=17,10:00=17,11:00=17,12:00=17;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17", /* thirteen blocks in a day */
    };
    struct schedule s;
    schedule_all_day(&s, 1900);
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(!schedule_parse(bad[i], strlen(bad[i]), &s) && s.day[0].n == 1 && s.day[0].b[0].setpoint == 1900);
}

static void what_is_in_force_and_what_comes_next(void)
{
    struct schedule s;
    CHECK(schedule_parse(WEEK, strlen(WEEK), &s));
    struct schedule_point start, at;
    uint16_t next;
    /* Monday 07:00: 21 since 06:30, 18 at 08:30. */
    CHECK(schedule_at(&s, (struct schedule_point){0, 7 * 60}, &start) == 2100 && start.day == 0 &&
          start.minute == 6 * 60 + 30);
    CHECK(schedule_next(&s, (struct schedule_point){0, 7 * 60}, &at, &next) && at.day == 0 &&
          at.minute == 8 * 60 + 30 && next == 1800);
    /* At the start of a block it is in force. */
    CHECK(schedule_at(&s, (struct schedule_point){0, 8 * 60 + 30}, NULL) == 1800);
    /* Saturday 23:45 is off; Sunday's 00:00 is off too, so the next change is
     * Sunday 08:00. */
    CHECK(schedule_at(&s, (struct schedule_point){5, 23 * 60 + 45}, NULL) == SCHEDULE_OFF);
    CHECK(schedule_next(&s, (struct schedule_point){5, 23 * 60 + 45}, &at, &next) && at.day == 6 &&
          at.minute == 8 * 60 && next == 2050);
    /* Sunday 23:00 runs into Monday: 17 until Monday 06:30. */
    CHECK(schedule_next(&s, (struct schedule_point){6, 23 * 60}, &at, &next) && at.day == 0 &&
          at.minute == 6 * 60 + 30 && next == 2100);

    /* One setpoint all week: nothing comes next. */
    schedule_all_day(&s, 1900);
    CHECK(schedule_at(&s, (struct schedule_point){3, 12 * 60}, NULL) == 1900);
    CHECK(!schedule_next(&s, (struct schedule_point){3, 12 * 60}, &at, &next));
    /* Only one change in the week, earlier today: it comes again next week. */
    s.day[2].n = 2, s.day[2].b[1] = (struct schedule_block){10 * 60, 2000};
    CHECK(schedule_next(&s, (struct schedule_point){2, 12 * 60}, &at, &next) && at.day == 3 && at.minute == 0 &&
          next == 1900);
    CHECK(schedule_next(&s, (struct schedule_point){3, 12 * 60}, &at, &next) && at.day == 2 &&
          at.minute == 10 * 60 && next == 2000);
}

/* The week as the devices read it, against freedo's encoder: same days
 * share a program, an off block is 5 C and not on. */
static void the_device_document_as_freedo_encodes_it(void)
{
    static const char week[] = "00:00=17,06:30=21,22:30=off;00:00=17,06:30=21,22:30=off;"
                               "00:00=17,06:30=21,22:30=off;00:00=17,06:30=21,22:30=off;"
                               "00:00=17,06:30=21,22:30=off;00:00=18,08:00=20.5;00:00=18,08:00=20.5";
    struct schedule s;
    CHECK(schedule_parse(week, strlen(week), &s));
    uint8_t doc[SCHEDULE_DEVICE_MAX];
    size_t n = schedule_device_document(&s, doc, sizeof doc);
    CHECK_VEC(doc, n, "sched.week");
    uint8_t tag[TADO_ETAG_LEN]; /* its ETag as freedo's */
    tado_etag(doc, n, tag);
    CHECK_VEC(tag, sizeof tag, "sched.week_etag");
    CHECK(schedule_device_document(&s, doc, n - 1) == 0);

    /* Seven different days of SCHEDULE_DAY_BLOCKS fit SCHEDULE_DEVICE_MAX,
     * each day program under the devices' 255 bytes (tado_week_document). */
    for (size_t d = 0; d < SCHEDULE_DAYS; d++) {
        s.day[d].n = SCHEDULE_DAY_BLOCKS;
        for (size_t i = 0; i < SCHEDULE_DAY_BLOCKS; i++)
            s.day[d].b[i] = (struct schedule_block){(uint16_t)(i ? 23 * 60 + 50 - (SCHEDULE_DAY_BLOCKS - i) : 0),
                                                     (uint16_t)(2400 + d)};
    }
    CHECK(schedule_valid(&s) && schedule_device_document(&s, doc, sizeof doc) > 800);
}

void run_schedule_tests(void)
{
    the_device_document_as_freedo_encodes_it();
    the_text_form_round_trips();
    a_bad_text_is_refused();
    what_is_in_force_and_what_comes_next();
}
