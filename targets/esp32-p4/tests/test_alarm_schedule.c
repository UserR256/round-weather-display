/*
 * Native test for main/alarm_schedule.c (multiple alarms with weekdays).
 *   cc -std=c11 -Wall -Wextra -I../main test_alarm_schedule.c ../main/alarm_schedule.c && ./a.out
 */
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "alarm_schedule.h"

static int failures = 0;

#define CHECK(cond, ...)                                  \
  do {                                                    \
    if (!(cond)) {                                        \
      printf("FAIL %s:%d: ", __FILE__, __LINE__);         \
      printf(__VA_ARGS__);                                \
      printf("\n");                                       \
      failures++;                                         \
    }                                                     \
  } while (0)

/* tm for a given weekday (0 = Sunday, like struct tm) and time. */
static struct tm at(int wday, int hour, int minute)
{
  struct tm t;
  memset(&t, 0, sizeof(t));
  t.tm_wday = wday;
  t.tm_hour = hour;
  t.tm_min = minute;
  return t;
}

static alarm_config_t alarm(bool enabled, int hour, int minute, uint8_t days)
{
  alarm_config_t a = { enabled, (uint8_t) hour, (uint8_t) minute, days, ALARM_TYPE_BEEP };
  return a;
}

int main(void)
{
  /* Day bits: Monday is bit 0, Sunday bit 6. */
  struct tm mon = at(1, 7, 0), sun = at(0, 7, 0);
  CHECK(alarm_schedule_day_bit(&mon) == ALARM_DAY_MON, "monday bit");
  CHECK(alarm_schedule_day_bit(&sun) == ALARM_DAY_SUN, "sunday bit");

  /* Workdays alarm at 07:00 */
  alarm_config_t work = alarm(true, 7, 0, ALARM_DAYS_WORKDAYS);
  CHECK(alarm_schedule_matches(&work, &mon), "rings Monday 07:00");
  struct tm sat0700 = at(6, 7, 0);
  CHECK(!alarm_schedule_matches(&work, &sat0700), "silent Saturday");
  struct tm mon0701 = at(1, 7, 1);
  CHECK(!alarm_schedule_matches(&work, &mon0701), "silent at 07:01");
  alarm_config_t off = work;
  off.enabled = false;
  CHECK(!alarm_schedule_matches(&off, &mon), "disabled never rings");
  CHECK(alarm_schedule_minutes_until(&off, &mon) == -1, "disabled has no next");

  /* Minutes until the next ring */
  CHECK(alarm_schedule_minutes_until(&work, &mon) == 0, "this minute = 0");
  struct tm mon0600 = at(1, 6, 0);
  CHECK(alarm_schedule_minutes_until(&work, &mon0600) == 60, "one hour ahead");
  /* Friday 08:00 -> next is Monday 07:00 = 2 days 23 h */
  struct tm fri0800 = at(5, 8, 0);
  CHECK(alarm_schedule_minutes_until(&work, &fri0800) == 2 * 1440 + 23 * 60,
        "friday after the alarm -> monday, got %d", alarm_schedule_minutes_until(&work, &fri0800));
  /* Only Wednesday, asked on Wednesday after the time -> next week */
  alarm_config_t wed = alarm(true, 7, 0, ALARM_DAY_WED);
  struct tm wed0800 = at(3, 8, 0);
  CHECK(alarm_schedule_minutes_until(&wed, &wed0800) == 7 * 1440 - 60,
        "same weekday next week, got %d", alarm_schedule_minutes_until(&wed, &wed0800));
  /* Sunday -> Monday wraps around the week */
  struct tm sun2300 = at(0, 23, 0);
  CHECK(alarm_schedule_minutes_until(&work, &sun2300) == 8 * 60, "sunday night -> monday");

  /* Once: any day, next occurrence of the time */
  alarm_config_t once = alarm(true, 6, 30, ALARM_DAYS_ONCE);
  struct tm sat0630 = at(6, 6, 30);
  CHECK(alarm_schedule_matches(&once, &sat0630), "once rings on any day");
  struct tm tue2200 = at(2, 22, 0);
  CHECK(alarm_schedule_minutes_until(&once, &tue2200) == 8 * 60 + 30, "once tomorrow morning");

  /* Soonest of several */
  alarm_config_t list[ALARM_COUNT] = {
    alarm(true, 7, 0, ALARM_DAYS_WORKDAYS),
    alarm(true, 9, 0, ALARM_DAYS_WEEKEND),
    alarm(false, 5, 0, ALARM_DAYS_ALL),
    alarm(true, 6, 45, ALARM_DAY_SAT),
  };
  int minutes = 0;
  struct tm fri2200 = at(5, 22, 0);
  CHECK(alarm_schedule_next(list, ALARM_COUNT, &fri2200, &minutes) == 3 && minutes == 8 * 60 + 45,
        "friday night -> saturday 06:45 (alarm 4), got %d", minutes);
  CHECK(alarm_schedule_next(list, ALARM_COUNT, &mon0600, &minutes) == 0 && minutes == 60, "monday 06:00 -> alarm 1");
  alarm_config_t none[2] = { off, off };
  CHECK(alarm_schedule_next(none, 2, &mon, &minutes) == -1 && minutes == -1, "nothing on");

  /* Sanitize */
  alarm_config_t junk = { true, 99, 77, 0xFF, (alarm_type_t) 9 };
  alarm_schedule_sanitize(&junk);
  CHECK(junk.hour == 7 && junk.minute == 0 && junk.days == ALARM_DAYS_ALL && junk.type == ALARM_TYPE_BEEP,
        "sanitize clamps");

  if (failures) {
    printf("%d alarm schedule check(s) failed\n", failures);
    return 1;
  }
  printf("All alarm schedule checks passed.\n");
  return 0;
}
