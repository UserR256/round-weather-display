#pragma once

/* Alarm data and the pure "does it ring now / when does it ring next" logic.
 * Free of ESP-IDF on purpose, so tests/test_alarm_schedule.c compiles with
 * plain cc. */

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#define ALARM_COUNT 4

/* Day bits: bit 0 = Monday ... bit 6 = Sunday. */
#define ALARM_DAY_MON   (1u << 0)
#define ALARM_DAY_TUE   (1u << 1)
#define ALARM_DAY_WED   (1u << 2)
#define ALARM_DAY_THU   (1u << 3)
#define ALARM_DAY_FRI   (1u << 4)
#define ALARM_DAY_SAT   (1u << 5)
#define ALARM_DAY_SUN   (1u << 6)
#define ALARM_DAYS_WORKDAYS (ALARM_DAY_MON | ALARM_DAY_TUE | ALARM_DAY_WED | ALARM_DAY_THU | ALARM_DAY_FRI)
#define ALARM_DAYS_WEEKEND  (ALARM_DAY_SAT | ALARM_DAY_SUN)
#define ALARM_DAYS_ALL      0x7Fu
/* No day bits = "once": rings at the next matching time, then switches itself off. */
#define ALARM_DAYS_ONCE     0u

#define ALARM_SNOOZE_MIN_MINUTES     1
#define ALARM_SNOOZE_MAX_MINUTES     30
#define ALARM_SNOOZE_DEFAULT_MINUTES 10

typedef enum {
  ALARM_TYPE_BEEP = 0,
  ALARM_TYPE_RADIO,
} alarm_type_t;

typedef struct {
  bool enabled;
  uint8_t hour;     /* 0..23 */
  uint8_t minute;   /* 0..59 */
  uint8_t days;     /* ALARM_DAY_* bits, ALARM_DAYS_ONCE = once */
  alarm_type_t type;
} alarm_config_t;

/* The day bit for a struct tm (tm_wday 0 = Sunday). */
uint8_t alarm_schedule_day_bit(const struct tm *tm);

/* True if the alarm should start ringing in the minute `tm` is in. */
bool alarm_schedule_matches(const alarm_config_t *alarm, const struct tm *tm);

/* Whole minutes from `tm` (seconds ignored) to the next ring, 0 = this minute.
 * -1 if the alarm is off or has no day to ring on. Wall-clock arithmetic: a
 * daylight saving change in between is not accounted for (display only). */
int alarm_schedule_minutes_until(const alarm_config_t *alarm, const struct tm *tm);

/* The enabled alarm that rings soonest; -1 if none. `minutes_out` may be NULL. */
int alarm_schedule_next(const alarm_config_t *alarms, int count, const struct tm *tm, int *minutes_out);

/* Clamps fields to valid ranges (used for values loaded from flash). */
void alarm_schedule_sanitize(alarm_config_t *alarm);
