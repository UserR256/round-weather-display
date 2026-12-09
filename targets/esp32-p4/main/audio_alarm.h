#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "radio_stations.h"

#include "alarm_schedule.h"   // alarm_config_t, ALARM_COUNT, day bits

// ALARM_COUNT independent alarms, each with its own time, days and sound.
esp_err_t audio_alarm_init(void);
// index 0..ALARM_COUNT-1. set() saves to NVS and applies at once.
esp_err_t audio_alarm_set(size_t index, const alarm_config_t *config);
esp_err_t audio_alarm_get(size_t index, alarm_config_t *config);
// Index of the alarm that rings next, or -1 if none is on (or the clock has no
// time yet). minutes_out: whole minutes until then (0 = this minute).
int audio_alarm_next(int *minutes_out);

// Snooze length in minutes (ALARM_SNOOZE_MIN_MINUTES..ALARM_SNOOZE_MAX_MINUTES), saved in NVS.
esp_err_t audio_alarm_set_snooze_minutes(uint8_t minutes);
uint8_t audio_alarm_get_snooze_minutes(void);

void audio_alarm_check(void);   // once a second from the main loop
void audio_alarm_stop(void);
void audio_alarm_snooze(void);
bool audio_alarm_is_ringing(void);
bool audio_alarm_is_snoozing(void);
int audio_alarm_ringing_index(void);   // -1 when not ringing (or snoozing)

// Radio on demand, independent of the alarm (used by the radio page in the UI).
typedef enum {
  RADIO_STATE_OFF = 0,
  RADIO_STATE_CONNECTING,
  RADIO_STATE_PLAYING,
  RADIO_STATE_FAILED,   // gave up after the retries; stays until the next start
  RADIO_STATE_AUDIO_FAILED,   // stream is fine but the audio output could not be set up (memory)
} radio_state_t;

// Stations come from radio_stations.c (editable from the local web page).
size_t audio_radio_station_count(void);
// Copies station `index` into `out`; false if out of range.
bool audio_radio_station(size_t index, radio_station_t *out);
size_t audio_radio_get_station(void);
// Selects the station (also used by the radio alarm), saves it, and switches
// the running stream if the radio is playing.
esp_err_t audio_radio_set_station(size_t index);
// Call after the station list was replaced. Keeps the selection on the same
// stream URL if it is still in the list (otherwise station 0), reconnects a
// playing radio only if the stream actually changed, and stops it if the list
// is now empty.
void audio_radio_stations_changed(const char *previous_url);

esp_err_t audio_radio_start(void);   // ESP_ERR_INVALID_STATE if still shutting down: try again,
                                     // ESP_ERR_NOT_FOUND if there are no stations
void audio_radio_stop(void);
radio_state_t audio_radio_get_state(void);

// Sleep timer: stops the radio after `minutes` (fading out over the last 30 s).
// 0 cancels it. Only while the radio is on (ESP_ERR_INVALID_STATE otherwise);
// stopping the radio or an alarm taking over cancels it too. Not saved.
esp_err_t audio_radio_set_sleep_timer(uint16_t minutes);
uint32_t audio_radio_sleep_remaining_s(void);   // 0 = no timer

// Volume 0-100 for alarm sounds. Applies immediately; persist=true also writes
// it to NVS (do that on slider release, not while dragging).
void audio_alarm_set_volume(uint8_t volume, bool persist);
uint8_t audio_alarm_get_volume(void);
void audio_alarm_preview_volume(void);   // short confirmation beep, only when idle
