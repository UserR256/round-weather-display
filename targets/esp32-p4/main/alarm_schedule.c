#include "alarm_schedule.h"

#include <stddef.h>

#define MINUTES_PER_DAY  (24 * 60)
#define MINUTES_PER_WEEK (7 * MINUTES_PER_DAY)

uint8_t alarm_schedule_day_bit(const struct tm *tm)
{
  const int monday_based = (tm->tm_wday + 6) % 7;   /* Monday 0 .. Sunday 6 */
  return (uint8_t) (1u << monday_based);
}

bool alarm_schedule_matches(const alarm_config_t *alarm, const struct tm *tm)
{
  if (alarm == NULL || tm == NULL || !alarm->enabled) {
    return false;
  }
  if (tm->tm_hour != alarm->hour || tm->tm_min != alarm->minute) {
    return false;
  }
  return alarm->days == ALARM_DAYS_ONCE || (alarm->days & alarm_schedule_day_bit(tm)) != 0;
}

int alarm_schedule_minutes_until(const alarm_config_t *alarm, const struct tm *tm)
{
  if (alarm == NULL || tm == NULL || !alarm->enabled) {
    return -1;
  }
  const int now_of_day = tm->tm_hour * 60 + tm->tm_min;
  const int ring_of_day = alarm->hour * 60 + alarm->minute;

  if (alarm->days == ALARM_DAYS_ONCE) {
    int delta = ring_of_day - now_of_day;
    return delta >= 0 ? delta : delta + MINUTES_PER_DAY;
  }

  const int today = (tm->tm_wday + 6) % 7;   /* Monday 0 .. Sunday 6 */
  for (int offset = 0; offset <= 7; ++offset) {
    const int day = (today + offset) % 7;
    if ((alarm->days & (1u << day)) == 0) {
      continue;
    }
    const int delta = offset * MINUTES_PER_DAY + ring_of_day - now_of_day;
    if (delta >= 0) {
      return delta;
    }
    /* Today, but already past: the same weekday next week is offset 7. */
  }
  return -1;   /* no day bits within 0x7F: cannot happen after sanitize */
}

int alarm_schedule_next(const alarm_config_t *alarms, int count, const struct tm *tm, int *minutes_out)
{
  int best = -1;
  int best_minutes = MINUTES_PER_WEEK + 1;
  for (int i = 0; alarms != NULL && i < count; ++i) {
    const int minutes = alarm_schedule_minutes_until(&alarms[i], tm);
    if (minutes >= 0 && minutes < best_minutes) {
      best = i;
      best_minutes = minutes;
    }
  }
  if (minutes_out != NULL) {
    *minutes_out = best >= 0 ? best_minutes : -1;
  }
  return best;
}

void alarm_schedule_sanitize(alarm_config_t *alarm)
{
  if (alarm == NULL) {
    return;
  }
  if (alarm->hour > 23) alarm->hour = 7;
  if (alarm->minute > 59) alarm->minute = 0;
  alarm->days &= ALARM_DAYS_ALL;
  if (alarm->type != ALARM_TYPE_RADIO) alarm->type = ALARM_TYPE_BEEP;
}
