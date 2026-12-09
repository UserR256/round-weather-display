#include "audio_alarm.h"
#include "audio_beep.h"
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "heap_diag.h"

#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"

#define RADIO_STACK_SIZE 24576
#define RADIO_MAX_RETRIES     5
#define RADIO_RETRY_DELAY_MS  2000
#define MP3_BUF_SIZE     8192
#define MP3_REFILL_AT    4096
#define STREAM_RATE      44100   // must match SAMPLE_RATE in audio_beep.c

static StaticTask_t s_radio_tcb;
static StackType_t *s_radio_stack = NULL;

static const char *TAG = "audio_alarm";
static const char *NVS_NAMESPACE = "alarm";

// The station list lives in radio_stations.c (editable from the web page).
// Only the selected index is kept here (NVS key "station" in "alarm").

static volatile uint8_t s_station = 0;
static volatile uint32_t s_station_gen = 0;   // bumped on every change; the radio task reconnects

// All alarms. Read by the main loop, written from the UI and the web server:
// copies in and out go through s_alarm_lock.
static alarm_config_t s_alarms[ALARM_COUNT];
static portMUX_TYPE s_alarm_lock = portMUX_INITIALIZER_UNLOCKED;
static uint8_t s_snooze_minutes = ALARM_SNOOZE_DEFAULT_MINUTES;
static volatile bool s_ringing = false;
static volatile int s_ring_index = -1;          // alarm that rang (kept while snoozing)
static volatile alarm_type_t s_ring_type = ALARM_TYPE_BEEP;
static time_t s_snooze_until = 0;
static int64_t s_last_trigger_minute = -1;    // epoch minute of the last trigger: one ring per minute
static TaskHandle_t s_radio_task = NULL;
static TaskHandle_t s_beep_task = NULL;
static uint8_t s_volume = 70;
static TaskHandle_t s_preview_task = NULL;

// Sleep timer for the manually started radio (esp_timer time, so it also works
// without NTP). 0 = off.
#define SLEEP_FADE_S 30
static volatile int64_t s_sleep_deadline_us = 0;
static bool s_sleep_fading = false;

// Radio started from the UI (not by the alarm).
static volatile bool s_radio_manual = false;
static volatile radio_state_t s_radio_state = RADIO_STATE_OFF;
static TickType_t s_radio_exit_tick = 0;
static bool s_radio_exited_once = false;

// The radio task runs while the user wants it, or while a radio alarm rings.
// A beep alarm ringing does not keep it alive.
static bool radio_active(void) {
  return s_radio_manual || (s_ringing && s_ring_type == ALARM_TYPE_RADIO);
}

// NVS layout ("alarm" namespace):
//   "alarms"  blob, version byte + ALARM_COUNT x {enabled, hour, minute, days, type}
//   "snooze"  u8 minutes
//   "station", "volume"  u8 (radio selection and volume)
// Firmware before multiple alarms stored one alarm as u8 keys "enabled",
// "hour", "minute", "type". That alarm rang every day; it becomes alarm 1.
#define ALARM_BLOB_VERSION 1

typedef struct __attribute__((packed)) {
  uint8_t enabled, hour, minute, days, type;
} alarm_blob_entry_t;

typedef struct __attribute__((packed)) {
  uint8_t version;
  alarm_blob_entry_t alarms[ALARM_COUNT];
} alarm_blob_t;

static void set_alarm_defaults(void) {
  for (size_t i = 0; i < ALARM_COUNT; i++) {
    s_alarms[i] = (alarm_config_t) {
      .enabled = false,
      .hour = 7,
      .minute = 0,
      .days = ALARM_DAYS_WORKDAYS,
      .type = ALARM_TYPE_BEEP,
    };
  }
}

static esp_err_t load_from_nvs(void) {
  set_alarm_defaults();
  nvs_handle_t nvs;
  esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs);
  if (err != ESP_OK) return err;   // first boot / after a factory reset: defaults

  alarm_blob_t blob;
  size_t blob_size = sizeof(blob);
  if (nvs_get_blob(nvs, "alarms", &blob, &blob_size) == ESP_OK
      && blob_size == sizeof(blob) && blob.version == ALARM_BLOB_VERSION) {
    for (size_t i = 0; i < ALARM_COUNT; i++) {
      s_alarms[i].enabled = blob.alarms[i].enabled != 0;
      s_alarms[i].hour = blob.alarms[i].hour;
      s_alarms[i].minute = blob.alarms[i].minute;
      s_alarms[i].days = blob.alarms[i].days;
      s_alarms[i].type = (alarm_type_t) blob.alarms[i].type;
      alarm_schedule_sanitize(&s_alarms[i]);
    }
  } else {
    uint8_t enabled = 0, hour = 7, minute = 0, type = 0;
    if (nvs_get_u8(nvs, "hour", &hour) == ESP_OK) {   // older firmware: one daily alarm
      nvs_get_u8(nvs, "enabled", &enabled);
      nvs_get_u8(nvs, "minute", &minute);
      nvs_get_u8(nvs, "type", &type);
      s_alarms[0].enabled = enabled != 0;
      s_alarms[0].hour = hour;
      s_alarms[0].minute = minute;
      s_alarms[0].days = ALARM_DAYS_ALL;
      s_alarms[0].type = (alarm_type_t) type;
      alarm_schedule_sanitize(&s_alarms[0]);
      ESP_LOGI(TAG, "Migrated the single alarm to alarm 1 (every day)");
    }
  }

  uint8_t snooze = s_snooze_minutes;
  nvs_get_u8(nvs, "snooze", &snooze);
  uint8_t station = 0;
  nvs_get_u8(nvs, "station", &station);
  uint8_t volume = s_volume;
  nvs_get_u8(nvs, "volume", &volume);
  nvs_close(nvs);

  s_snooze_minutes = (snooze < ALARM_SNOOZE_MIN_MINUTES || snooze > ALARM_SNOOZE_MAX_MINUTES)
    ? ALARM_SNOOZE_DEFAULT_MINUTES : snooze;
  s_station = station < radio_stations_count() ? station : 0;
  s_volume = volume > 100 ? 100 : volume;
  return ESP_OK;
}

static esp_err_t save_alarms_to_nvs(void) {
  alarm_blob_t blob = { .version = ALARM_BLOB_VERSION };
  taskENTER_CRITICAL(&s_alarm_lock);
  for (size_t i = 0; i < ALARM_COUNT; i++) {
    blob.alarms[i] = (alarm_blob_entry_t) {
      .enabled = s_alarms[i].enabled,
      .hour = s_alarms[i].hour,
      .minute = s_alarms[i].minute,
      .days = s_alarms[i].days,
      .type = (uint8_t) s_alarms[i].type,
    };
  }
  taskEXIT_CRITICAL(&s_alarm_lock);

  nvs_handle_t nvs;
  esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
  if (err != ESP_OK) return err;
  err = nvs_set_blob(nvs, "alarms", &blob, sizeof(blob));
  if (err == ESP_OK) {
    // The old single-alarm keys would be read again if the blob ever went missing.
    nvs_erase_key(nvs, "enabled");
    nvs_erase_key(nvs, "hour");
    nvs_erase_key(nvs, "minute");
    nvs_erase_key(nvs, "type");
    err = nvs_commit(nvs);
  }
  nvs_close(nvs);
  if (err != ESP_OK) ESP_LOGE(TAG, "Saving alarms failed: %s", esp_err_to_name(err));
  return err;
}

void audio_alarm_set_volume(uint8_t volume, bool persist) {
  s_volume = volume > 100 ? 100 : volume;
  s_sleep_fading = false;   // a volume change during the sleep fade wins
  audio_beep_set_volume(s_volume);
  if (!persist) return;
  nvs_handle_t nvs;
  if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) == ESP_OK) {   // not fatal if it fails
    if (nvs_set_u8(nvs, "volume", s_volume) == ESP_OK) nvs_commit(nvs);
    nvs_close(nvs);
  }
}

uint8_t audio_alarm_get_volume(void) {
  return s_volume;
}

static void preview_task(void *arg) {
  (void)arg;
  if (audio_beep_init() == ESP_OK) {
    audio_beep_play(880, 200);
    if (!s_ringing) audio_beep_deinit();   // the alarm may have started meanwhile
  }
  s_preview_task = NULL;
  vTaskDelete(NULL);
}

void audio_alarm_preview_volume(void) {
  if (s_ringing || s_beep_task || s_radio_task || s_preview_task) return;
  xTaskCreate(preview_task, "vol_preview", 4096, NULL, 4, &s_preview_task);
}

static void beep_task(void *arg) {
  (void)arg;
  // A manual radio session must release the codec first (it exits on its own).
  for (int i = 0; i < 100 && s_radio_task; i++) vTaskDelay(pdMS_TO_TICKS(20));
  audio_beep_init();
  audio_beep_set_volume(s_volume);
  while (s_ringing) {
    audio_beep_play(1000, 250);
    vTaskDelay(pdMS_TO_TICKS(150));
    if (!s_ringing) break;
    audio_beep_play(1200, 250);
    vTaskDelay(pdMS_TO_TICKS(400));
  }
  audio_beep_deinit();
  s_beep_task = NULL;
  vTaskDelete(NULL);
}

// A fresh HTTP client per connection: a station can switch between http and
// https, and a new handle avoids any stale transport state.
static esp_http_client_handle_t radio_connect(const char *url) {
  esp_http_client_config_t config = {
    .url = url,
    .timeout_ms = 5000,
    .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (!client) {
    ESP_LOGE(TAG, "HTTP client init failed");
    return NULL;
  }
  for (int attempt = 0; attempt < 5; attempt++) {
    if (esp_http_client_open(client, 0) != ESP_OK) {
      ESP_LOGE(TAG, "Failed to open radio stream");
      break;
    }
    esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status == 200) return client;
    if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
      esp_http_client_set_redirection(client);
      esp_http_client_close(client);
      continue;
    }
    ESP_LOGE(TAG, "Unexpected HTTP status %d", status);
    break;
  }
  esp_http_client_close(client);
  esp_http_client_cleanup(client);
  return NULL;
}

static void *psram_alloc(size_t size) {
  void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p != NULL ? p : malloc(size);
}

static void radio_task(void *arg) {
  (void)arg;

  // Decoder state and buffers go to PSRAM: ~19 KB that would otherwise come out
  // of the internal RAM the I2S DMA buffers and TLS need (the task stack is
  // already in PSRAM). Falls back to the normal heap if PSRAM is unavailable.
  mp3dec_t *dec = psram_alloc(sizeof(mp3dec_t));
  uint8_t *mp3_buf = psram_alloc(MP3_BUF_SIZE);
  int16_t *pcm = psram_alloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t));
  if (!dec || !mp3_buf || !pcm) {
    ESP_LOGE(TAG, "Failed to allocate radio resources");
    s_radio_manual = false;
    s_radio_state = RADIO_STATE_FAILED;
    s_radio_exit_tick = xTaskGetTickCount();
    s_radio_exited_once = true;
    free(dec); free(mp3_buf); free(pcm);
    s_radio_task = NULL;
    vTaskDelete(NULL);
    return;
  }

  int cur_rate = STREAM_RATE;
  int failures = 0;
  bool gave_up = false;
  bool audio_failed = false;

  while (radio_active()) {
    s_radio_state = RADIO_STATE_CONNECTING;
    const uint32_t gen = s_station_gen;                       // read before the index (see audio_radio_set_station)
    // A copy: the list can be replaced from the web page while we play.
    radio_station_t station;
    if (!radio_stations_get(s_station, &station)) {
      ESP_LOGE(TAG, "No radio station configured");
      gave_up = true;   // a radio alarm falls back to the beep
      break;
    }
    ESP_LOGI(TAG, "Station: %s", station.name);

    // Audio output first, then the stream. The I2S DMA buffers need ~16 KB of
    // internal RAM; once the stream is connected, the station's initial burst
    // lands in Wi-Fi/lwIP receive buffers in that same RAM before we read it,
    // and the I2S allocation then fails (seen: DMA free 28 KB -> 4 KB within
    // the allocation). Already open on a reconnect, then this returns at once.
    if (audio_beep_init() != ESP_OK) {
      // Without this check the radio "played" into a closed codec: silent, but
      // reported as playing.
      ESP_LOGE(TAG, "Audio output unavailable");
      heap_diag("radio audio init failed");
      audio_failed = true;
      if (++failures >= RADIO_MAX_RETRIES) { gave_up = true; break; }
      vTaskDelay(pdMS_TO_TICKS(RADIO_RETRY_DELAY_MS));
      continue;
    }
    heap_diag("radio audio up");

    esp_http_client_handle_t client = radio_connect(station.url);
    if (!client) {
      if (++failures >= RADIO_MAX_RETRIES) { gave_up = true; break; }
      ESP_LOGW(TAG, "Retry %d/%d", failures, RADIO_MAX_RETRIES);
      vTaskDelay(pdMS_TO_TICKS(RADIO_RETRY_DELAY_MS));
      continue;
    }
    audio_beep_set_volume(s_volume);
    mp3dec_init(dec);
    int mp3_buf_len = 0;
    bool got_audio = false;

    while (radio_active() && gen == s_station_gen) {
      if (mp3_buf_len < MP3_REFILL_AT) {
        int n = esp_http_client_read(client, (char *)(mp3_buf + mp3_buf_len),
                                     MP3_BUF_SIZE - mp3_buf_len);
        if (n <= 0) { ESP_LOGW(TAG, "stream read returned %d", n); break; }
        mp3_buf_len += n;
      }

      mp3dec_frame_info_t info;
      int samples = mp3dec_decode_frame(dec, mp3_buf, mp3_buf_len, pcm, &info);
      int consumed = info.frame_bytes;

      if (samples > 0) {
        got_audio = true;
        if (radio_active()) s_radio_state = RADIO_STATE_PLAYING;
        if (info.hz != cur_rate) {
          if (audio_beep_set_format(info.hz, 2) == ESP_OK) cur_rate = info.hz;
        }
        int ch = info.channels;
        if (ch == 1) {
          for (int i = samples - 1; i >= 0; i--) {
            pcm[2 * i] = pcm[2 * i + 1] = pcm[i];
          }
          ch = 2;
        }
        audio_beep_write_pcm(pcm, (size_t)samples * ch * sizeof(int16_t));
      }

      if (consumed > 0 && consumed <= mp3_buf_len) {
        memmove(mp3_buf, mp3_buf + consumed, mp3_buf_len - consumed);
        mp3_buf_len -= consumed;
      } else if (consumed == 0 && mp3_buf_len >= MP3_REFILL_AT) {
        ESP_LOGW(TAG, "no MP3 frame in %d bytes, resyncing", mp3_buf_len);
        mp3_buf_len = 0;
      }

      vTaskDelay(1);
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    if (!radio_active()) break;
    if (gen != s_station_gen) {   // user picked another station: reconnect, no failure counted
      failures = 0;
      continue;
    }

    failures = got_audio ? 1 : failures + 1;
    if (failures >= RADIO_MAX_RETRIES) { gave_up = true; break; }
    ESP_LOGW(TAG, "Stream lost, reconnecting (%d/%d)", failures, RADIO_MAX_RETRIES);
    vTaskDelay(pdMS_TO_TICKS(RADIO_RETRY_DELAY_MS));
  }

  if (gave_up) ESP_LOGE(TAG, "Radio failed");
  if (gave_up && s_ringing && s_ring_type == ALARM_TYPE_RADIO) {
    ESP_LOGE(TAG, "Falling back to beep");
    if (audio_beep_init() == ESP_OK) {
      audio_beep_set_volume(s_volume);
      if (cur_rate != STREAM_RATE && audio_beep_set_format(STREAM_RATE, 2) == ESP_OK) {
        cur_rate = STREAM_RATE;
      }
      while (s_ringing) {
        audio_beep_play(1000, 250);
        vTaskDelay(pdMS_TO_TICKS(150));
        if (!s_ringing) break;
        audio_beep_play(1200, 250);
        vTaskDelay(pdMS_TO_TICKS(400));
      }
    }
  }

  free(dec);
  free(mp3_buf);
  free(pcm);
  audio_beep_deinit();
  if (gave_up) s_radio_manual = false;   // the UI shows "failed", not "playing"
  s_radio_state = !gave_up ? RADIO_STATE_OFF
                : (audio_failed ? RADIO_STATE_AUDIO_FAILED : RADIO_STATE_FAILED);
  s_radio_exit_tick = xTaskGetTickCount();
  s_radio_exited_once = true;
  s_radio_task = NULL;
  vTaskDelete(NULL);
}

// Creates the radio task (stack in PSRAM, reused). The task control block is
// static, so it must not be reused before the idle task has freed the previous
// task; wait out a short guard time after the last exit.
static bool launch_radio_task(bool may_wait) {
  if (s_radio_task) return true;   // already running (e.g. radio alarm taking over a manual session)

  if (s_radio_exited_once) {
    TickType_t since = xTaskGetTickCount() - s_radio_exit_tick;
    if (since < pdMS_TO_TICKS(300)) {
      if (!may_wait) return false;
      vTaskDelay(pdMS_TO_TICKS(300) - since);
    }
  }
  if (!s_radio_stack) {
    s_radio_stack = heap_caps_malloc(RADIO_STACK_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  }
  if (!s_radio_stack) {
    ESP_LOGE(TAG, "No PSRAM for radio stack");
    return false;
  }
  s_radio_task = xTaskCreateStatic(radio_task, "radio", RADIO_STACK_SIZE,
                                   NULL, 5, s_radio_stack, &s_radio_tcb);
  return s_radio_task != NULL;
}

size_t audio_radio_station_count(void) {
  return radio_stations_count();
}

bool audio_radio_station(size_t index, radio_station_t *out) {
  return radio_stations_get(index, out);
}

static void save_station_index(uint8_t index) {
  nvs_handle_t nvs;   // best effort; a failed save must not break playback
  if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) == ESP_OK) {
    if (nvs_set_u8(nvs, "station", index) == ESP_OK) nvs_commit(nvs);
    nvs_close(nvs);
  }
}

size_t audio_radio_get_station(void) {
  return s_station;
}

esp_err_t audio_radio_set_station(size_t index) {
  if (index >= radio_stations_count()) return ESP_ERR_INVALID_ARG;
  if (index == s_station) return ESP_OK;
  s_station = (uint8_t) index;   // index first, then the generation: the task reads them in the other order
  s_station_gen++;
  save_station_index((uint8_t) index);
  return ESP_OK;
}

void audio_radio_stations_changed(const char *previous_url) {
  if (radio_stations_count() == 0) {
    s_station = 0;
    s_station_gen++;
    audio_radio_stop();   // nothing left to play; a ringing radio alarm gives up and beeps
    return;
  }
  int found = radio_stations_find_url(previous_url);
  uint8_t index = found >= 0 ? (uint8_t) found : 0;
  bool same_stream = found >= 0;
  s_station = index;
  if (!same_stream) s_station_gen++;   // the playing stream is gone: reconnect to the new selection
  save_station_index(index);
}

esp_err_t audio_radio_start(void) {
  if (radio_stations_count() == 0) return ESP_ERR_NOT_FOUND;
  if (s_radio_task || s_ringing) return ESP_ERR_INVALID_STATE;   // busy or the alarm owns the audio
  s_radio_manual = true;
  s_radio_state = RADIO_STATE_CONNECTING;
  if (!launch_radio_task(false)) {
    s_radio_manual = false;
    s_radio_state = RADIO_STATE_OFF;
    return ESP_ERR_INVALID_STATE;   // still shutting down: the caller can simply retry
  }
  return ESP_OK;
}

static void cancel_sleep_timer(void) {
  s_sleep_deadline_us = 0;
  if (s_sleep_fading) {
    s_sleep_fading = false;
    audio_beep_set_volume(s_volume);
  }
}

void audio_radio_stop(void) {
  s_radio_manual = false;   // the task notices within one frame and shuts down
  cancel_sleep_timer();
  if (!s_ringing) s_radio_state = RADIO_STATE_OFF;
}

esp_err_t audio_radio_set_sleep_timer(uint16_t minutes) {
  if (minutes == 0) {
    cancel_sleep_timer();
    ESP_LOGI(TAG, "Sleep timer off");
    return ESP_OK;
  }
  if (!s_radio_manual || s_ringing) return ESP_ERR_INVALID_STATE;
  if (minutes > 24 * 60) minutes = 24 * 60;
  cancel_sleep_timer();
  s_sleep_deadline_us = esp_timer_get_time() + (int64_t) minutes * 60 * 1000000;
  ESP_LOGI(TAG, "Sleep timer: radio stops in %u min", (unsigned) minutes);
  return ESP_OK;
}

uint32_t audio_radio_sleep_remaining_s(void) {
  const int64_t deadline = s_sleep_deadline_us;
  if (deadline == 0) return 0;
  const int64_t left_us = deadline - esp_timer_get_time();
  return left_us <= 0 ? 1 : (uint32_t) ((left_us + 999999) / 1000000);   // stays >0 until it has fired
}

// From audio_alarm_check(), once a second.
static void sleep_timer_tick(void) {
  const int64_t deadline = s_sleep_deadline_us;
  if (deadline == 0) return;
  if (!s_radio_manual) {   // radio stopped some other way
    cancel_sleep_timer();
    return;
  }
  const int64_t left_us = deadline - esp_timer_get_time();
  if (left_us <= 0) {
    ESP_LOGI(TAG, "Sleep timer: stopping the radio");
    audio_radio_stop();   // also restores the volume for next time
    return;
  }
  const int64_t left_s = left_us / 1000000;
  if (left_s < SLEEP_FADE_S) {
    s_sleep_fading = true;
    audio_beep_set_volume((uint8_t) ((s_volume * left_s) / SLEEP_FADE_S));
  }
}

radio_state_t audio_radio_get_state(void) {
  return s_radio_state;
}

static void start_alarm_sound(int index, alarm_type_t type) {
  cancel_sleep_timer();   // the alarm plays at full volume and owns the audio now
  s_ring_index = index;
  s_ring_type = type;
  s_ringing = true;
  // The alarm takes over the audio from a manually started radio. For a radio
  // alarm the running task simply continues; for a beep alarm it shuts down and
  // beep_task waits for it.
  s_radio_manual = false;
  if (type == ALARM_TYPE_RADIO) {
    ESP_LOGI(TAG, "Radio start requested by: alarm %d", index + 1);
    if (!launch_radio_task(true)) {
      ESP_LOGE(TAG, "Radio task failed to start");
    }
  } else {
    if (!s_beep_task) {
      xTaskCreate(beep_task, "beep", 4096, NULL, 5, &s_beep_task);
    }
  }
}

static void stop_alarm_sound(void) {
  s_ringing = false;
}

esp_err_t audio_alarm_init(void) {
  load_from_nvs();
  audio_beep_set_volume(s_volume);
  for (size_t i = 0; i < ALARM_COUNT; i++) {
    ESP_LOGI(TAG, "Alarm %u: %02u:%02u days 0x%02x %s %s", (unsigned) (i + 1),
             s_alarms[i].hour, s_alarms[i].minute, s_alarms[i].days,
             s_alarms[i].enabled ? "ON" : "OFF",
             s_alarms[i].type == ALARM_TYPE_RADIO ? "RADIO" : "BEEP");
  }
  ESP_LOGI(TAG, "Snooze: %u min", s_snooze_minutes);
  return ESP_OK;
}

esp_err_t audio_alarm_set(size_t index, const alarm_config_t *config) {
  if (!config || index >= ALARM_COUNT) return ESP_ERR_INVALID_ARG;
  alarm_config_t clean = *config;
  alarm_schedule_sanitize(&clean);
  taskENTER_CRITICAL(&s_alarm_lock);
  s_alarms[index] = clean;
  taskEXIT_CRITICAL(&s_alarm_lock);
  // Editing the alarm that is snoozed ends the snooze; a new time should not
  // be shadowed by an old snooze.
  if (s_snooze_until > 0 && s_ring_index == (int) index) {
    s_snooze_until = 0;
    s_ring_index = -1;
  }
  return save_alarms_to_nvs();
}

esp_err_t audio_alarm_get(size_t index, alarm_config_t *config) {
  if (!config || index >= ALARM_COUNT) return ESP_ERR_INVALID_ARG;
  taskENTER_CRITICAL(&s_alarm_lock);
  *config = s_alarms[index];
  taskEXIT_CRITICAL(&s_alarm_lock);
  return ESP_OK;
}

static bool clock_is_set(time_t now) {
  return now >= 1704067200;   // 2024-01-01: before NTP the clock starts at 1970
}

int audio_alarm_next(int *minutes_out) {
  if (minutes_out) *minutes_out = -1;
  time_t now = time(NULL);
  if (!clock_is_set(now)) return -1;
  struct tm tm;
  localtime_r(&now, &tm);
  alarm_config_t copy[ALARM_COUNT];
  taskENTER_CRITICAL(&s_alarm_lock);
  memcpy(copy, s_alarms, sizeof(copy));
  taskEXIT_CRITICAL(&s_alarm_lock);
  return alarm_schedule_next(copy, ALARM_COUNT, &tm, minutes_out);
}

esp_err_t audio_alarm_set_snooze_minutes(uint8_t minutes) {
  if (minutes < ALARM_SNOOZE_MIN_MINUTES || minutes > ALARM_SNOOZE_MAX_MINUTES) return ESP_ERR_INVALID_ARG;
  s_snooze_minutes = minutes;
  nvs_handle_t nvs;
  esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
  if (err != ESP_OK) return err;
  err = nvs_set_u8(nvs, "snooze", minutes);
  if (err == ESP_OK) err = nvs_commit(nvs);
  nvs_close(nvs);
  return err;
}

uint8_t audio_alarm_get_snooze_minutes(void) {
  return s_snooze_minutes;
}

void audio_alarm_check(void) {
  sleep_timer_tick();

  time_t now = time(NULL);
  if (!clock_is_set(now)) return;
  if (s_ringing) return;

  struct tm tm;
  localtime_r(&now, &tm);
  const int64_t epoch_minute = (int64_t) now / 60;

  // A snoozed alarm rings again when the snooze is over.
  if (s_snooze_until > 0 && now >= s_snooze_until) {
    s_snooze_until = 0;
    s_last_trigger_minute = epoch_minute;
    ESP_LOGI(TAG, "Snooze ended, alarm %d rings again", s_ring_index + 1);
    start_alarm_sound(s_ring_index, s_ring_type);
    return;
  }

  if (s_last_trigger_minute == epoch_minute) return;   // already handled this minute

  for (int i = 0; i < ALARM_COUNT; i++) {
    alarm_config_t alarm;
    audio_alarm_get((size_t) i, &alarm);
    if (!alarm_schedule_matches(&alarm, &tm)) continue;

    s_last_trigger_minute = epoch_minute;
    s_snooze_until = 0;   // a new alarm replaces a running snooze
    ESP_LOGI(TAG, "Alarm %d triggered (%02u:%02u)", i + 1, alarm.hour, alarm.minute);
    if (alarm.days == ALARM_DAYS_ONCE) {   // one-off: switch it off now it has rung
      alarm.enabled = false;
      taskENTER_CRITICAL(&s_alarm_lock);
      s_alarms[i] = alarm;
      taskEXIT_CRITICAL(&s_alarm_lock);
      save_alarms_to_nvs();
    }
    start_alarm_sound(i, alarm.type);
    return;   // two alarms at the same minute: the first one rings
  }
}

void audio_alarm_stop(void) {
  ESP_LOGI(TAG, "Alarm stopped");
  s_snooze_until = 0;
  s_ring_index = -1;
  stop_alarm_sound();
}

void audio_alarm_snooze(void) {
  if (!s_ringing) return;
  ESP_LOGI(TAG, "Snoozed for %u minutes", s_snooze_minutes);
  s_snooze_until = time(NULL) + (time_t) s_snooze_minutes * 60;
  stop_alarm_sound();
}

bool audio_alarm_is_ringing(void) {
  return s_ringing;
}

bool audio_alarm_is_snoozing(void) {
  return !s_ringing && s_snooze_until > 0;
}

int audio_alarm_ringing_index(void) {
  return s_ringing ? s_ring_index : -1;
}
