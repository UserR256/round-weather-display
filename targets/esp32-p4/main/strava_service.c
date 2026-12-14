#include "strava_service.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "cJSON.h"
#include "connectivity.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "i18n.h"
#include "nvs.h"

static const char *TAG = "rwd_strava";

#define STRAVA_NVS_NAMESPACE "strava"
#define STRAVA_TOKEN_LEN 64
#define STRAVA_HTTP_TIMEOUT_MS 15000
#define STRAVA_MAX_RESPONSE (64 * 1024)
#define STRAVA_REFRESH_INTERVAL_US (30LL * 60 * 1000000)
#define STRAVA_RETRY_INTERVAL_US (2LL * 60 * 1000000)
#define STRAVA_LOCK_MS 250
#define STRAVA_MAX_DECODED_POINTS 4000
/* The task stack lives in PSRAM: internal RAM (and its DMA-capable part) is
 * needed by the I2S audio buffers of the radio and the alarm. */
#define STRAVA_STACK_SIZE 10240
#define STRAVA_CODE_MAX 128
#define STRAVA_EXCHANGE_WAIT_MS 25000

typedef struct {
  char client_id[STRAVA_CLIENT_ID_LEN];
  char client_secret[STRAVA_SECRET_LEN];
  char refresh_token[STRAVA_TOKEN_LEN];
  char athlete_name[STRAVA_NAME_LEN];
  int64_t athlete_id;
  strava_sport_t sport;
  uint32_t goal;
} strava_store_t;

static SemaphoreHandle_t s_lock;
static strava_store_t s_store;
static strava_snapshot_t s_snapshot;
static char s_access_token[STRAVA_TOKEN_LEN];
static time_t s_access_expires_at;
static volatile bool s_refresh_requested;
static bool s_task_started;
static bool s_demo;
static StackType_t *s_task_stack;
static StaticTask_t s_task_tcb;

/* A code from the web page, traded for tokens on the Strava task so the TLS
 * request never runs on the (internal RAM) web server stack. */
static struct {
  bool pending;
  bool done;
  esp_err_t result;
  char code[STRAVA_CODE_MAX];
  char error[160];
} s_exchange;

/* ---- small helpers -------------------------------------------------------- */

static bool lock(void)
{
  return s_lock != NULL && xSemaphoreTake(s_lock, pdMS_TO_TICKS(STRAVA_LOCK_MS)) == pdTRUE;
}

static void unlock(void)
{
  xSemaphoreGive(s_lock);
}

static bool store_configured(const strava_store_t *store)
{
  return store->client_id[0] != '\0' && store->client_secret[0] != '\0' && store->refresh_token[0] != '\0';
}

const char *strava_sport_name(strava_sport_t sport)
{
  switch (sport) {
    case STRAVA_SPORT_RIDE: return "ride";
    case STRAVA_SPORT_SWIM: return "swim";
    case STRAVA_SPORT_RUN:
    default:                return "run";
  }
}

static bool sport_from_name(const char *name, strava_sport_t *out)
{
  if (name == NULL) return false;
  if (strcmp(name, "run") == 0)  { *out = STRAVA_SPORT_RUN;  return true; }
  if (strcmp(name, "ride") == 0) { *out = STRAVA_SPORT_RIDE; return true; }
  if (strcmp(name, "swim") == 0) { *out = STRAVA_SPORT_SWIM; return true; }
  return false;
}

static void set_error(const char *text)
{
  if (!lock()) return;
  snprintf(s_snapshot.error, sizeof(s_snapshot.error), "%s", text != NULL ? text : "");
  unlock();
}

static void url_encode(const char *in, char *out, size_t out_size)
{
  static const char HEX[] = "0123456789ABCDEF";
  size_t o = 0;
  for (size_t i = 0; in != NULL && in[i] != '\0' && o + 1 < out_size; ++i) {
    unsigned char ch = (unsigned char) in[i];
    if (isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
      out[o++] = (char) ch;
    } else {
      if (o + 3 >= out_size) break;
      out[o++] = '%';
      out[o++] = HEX[ch >> 4];
      out[o++] = HEX[ch & 0x0F];
    }
  }
  out[o] = '\0';
}

/* ---- NVS ------------------------------------------------------------------ */

static void nvs_read_str(nvs_handle_t handle, const char *key, char *out, size_t out_size)
{
  size_t len = out_size;
  if (nvs_get_str(handle, key, out, &len) != ESP_OK) {
    out[0] = '\0';
  }
}

static void store_load(strava_store_t *store)
{
  memset(store, 0, sizeof(*store));
  store->sport = STRAVA_SPORT_RUN;

  nvs_handle_t handle;
  if (nvs_open(STRAVA_NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
    return;   /* nothing saved yet */
  }
  nvs_read_str(handle, "client_id", store->client_id, sizeof(store->client_id));
  nvs_read_str(handle, "secret", store->client_secret, sizeof(store->client_secret));
  nvs_read_str(handle, "refresh", store->refresh_token, sizeof(store->refresh_token));
  nvs_read_str(handle, "athlete", store->athlete_name, sizeof(store->athlete_name));
  char id_text[24] = "";
  nvs_read_str(handle, "athlete_id", id_text, sizeof(id_text));
  store->athlete_id = strtoll(id_text, NULL, 10);
  uint8_t sport = 0;
  if (nvs_get_u8(handle, "sport", &sport) == ESP_OK && sport <= STRAVA_SPORT_SWIM) {
    store->sport = (strava_sport_t) sport;
  }
  uint32_t goal = 0;
  if (nvs_get_u32(handle, "goal", &goal) == ESP_OK) {
    store->goal = goal;
  }
  nvs_close(handle);
}

static esp_err_t store_save(const strava_store_t *store)
{
  nvs_handle_t handle;
  esp_err_t err = nvs_open(STRAVA_NVS_NAMESPACE, NVS_READWRITE, &handle);
  if (err != ESP_OK) {
    return err;
  }
  char id_text[24];
  snprintf(id_text, sizeof(id_text), "%lld", (long long) store->athlete_id);
  esp_err_t results[] = {
    nvs_set_str(handle, "client_id", store->client_id),
    nvs_set_str(handle, "secret", store->client_secret),
    nvs_set_str(handle, "refresh", store->refresh_token),
    nvs_set_str(handle, "athlete", store->athlete_name),
    nvs_set_str(handle, "athlete_id", id_text),
    nvs_set_u8(handle, "sport", (uint8_t) store->sport),
    nvs_set_u32(handle, "goal", store->goal),
  };
  for (size_t i = 0; i < sizeof(results) / sizeof(results[0]); ++i) {
    if (results[i] != ESP_OK) {
      err = results[i];
    }
  }
  if (err == ESP_OK) {
    err = nvs_commit(handle);
  }
  nvs_close(handle);
  return err;
}

/* Saves the running store; call with the lock held. */
static esp_err_t store_save_locked(void)
{
  strava_store_t copy = s_store;
  s_snapshot.configured = store_configured(&s_store);
  s_snapshot.sport = s_store.sport;
  s_snapshot.goal = s_store.goal;
  snprintf(s_snapshot.athlete_name, sizeof(s_snapshot.athlete_name), "%s", s_store.athlete_name);
  return store_save(&copy);
}

/* ---- HTTP ----------------------------------------------------------------- */

typedef struct {
  char *data;
  size_t length;
  bool overflow;
} response_t;

static esp_err_t http_event(esp_http_client_event_t *event)
{
  response_t *response = (response_t *) event->user_data;
  if (event->event_id != HTTP_EVENT_ON_DATA || response == NULL || event->data_len <= 0) {
    return ESP_OK;
  }
  if (response->length + (size_t) event->data_len > STRAVA_MAX_RESPONSE) {
    response->overflow = true;
    return ESP_OK;
  }
  /* PSRAM: small blocks would otherwise land in internal RAM */
  char *grown = heap_caps_realloc(response->data, response->length + (size_t) event->data_len + 1,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (grown == NULL) {
    response->overflow = true;
    return ESP_ERR_NO_MEM;
  }
  response->data = grown;
  memcpy(response->data + response->length, event->data, (size_t) event->data_len);
  response->length += (size_t) event->data_len;
  response->data[response->length] = '\0';
  return ESP_OK;
}

/* GET with a bearer token, or POST of a form body when `form` is not NULL.
 * Returns the parsed JSON (caller deletes) or NULL; *status gets the HTTP code. */
static cJSON *strava_request(const char *url, const char *access_token, const char *form, int *status)
{
  *status = 0;
  response_t response = {0};
  esp_http_client_config_t config = {
    .url = url,
    .event_handler = http_event,
    .user_data = &response,
    .timeout_ms = STRAVA_HTTP_TIMEOUT_MS,
    .buffer_size = 1024,
    .buffer_size_tx = 1024,
    .crt_bundle_attach = esp_crt_bundle_attach,
    .method = form != NULL ? HTTP_METHOD_POST : HTTP_METHOD_GET,
  };
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (client == NULL) {
    return NULL;
  }

  char auth[STRAVA_TOKEN_LEN + 16];
  if (access_token != NULL) {
    snprintf(auth, sizeof(auth), "Bearer %s", access_token);
    esp_http_client_set_header(client, "Authorization", auth);
  }
  if (form != NULL) {
    esp_http_client_set_method(client, HTTP_METHOD_POST);
    esp_http_client_set_header(client, "Content-Type", "application/x-www-form-urlencoded");
    esp_http_client_set_post_field(client, form, (int) strlen(form));
  }

  esp_err_t err = esp_http_client_perform(client);
  *status = esp_http_client_get_status_code(client);
  esp_http_client_cleanup(client);

  if (err != ESP_OK || response.overflow) {
    ESP_LOGW(TAG, "Request failed: %s%s", esp_err_to_name(err), response.overflow ? " (response too large)" : "");
    free(response.data);
    *status = 0;
    return NULL;
  }
  cJSON *json = response.data != NULL ? cJSON_Parse(response.data) : NULL;
  if (*status < 200 || *status >= 300) {
    ESP_LOGW(TAG, "Strava answered HTTP %d: %.160s", *status, response.data != NULL ? response.data : "");
  }
  free(response.data);
  return json;
}

static uint32_t json_u32(const cJSON *object, const char *key)
{
  const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
  if (!cJSON_IsNumber(item) || item->valuedouble < 0) return 0;
  return (uint32_t) (item->valuedouble + 0.5);
}

static const char *json_str(const cJSON *object, const char *key)
{
  const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
  return cJSON_IsString(item) ? item->valuestring : NULL;
}

/* ---- tokens --------------------------------------------------------------- */

/* Stores tokens (and athlete, when present) from an /oauth/token answer. */
static esp_err_t apply_token_response(const cJSON *json)
{
  const char *access = json_str(json, "access_token");
  const char *refresh = json_str(json, "refresh_token");
  if (access == NULL || refresh == NULL) {
    return ESP_FAIL;
  }
  if (!lock()) return ESP_ERR_TIMEOUT;
  snprintf(s_access_token, sizeof(s_access_token), "%s", access);
  s_access_expires_at = (time_t) json_u32(json, "expires_at");

  bool changed = strcmp(s_store.refresh_token, refresh) != 0;
  snprintf(s_store.refresh_token, sizeof(s_store.refresh_token), "%s", refresh);

  const cJSON *athlete = cJSON_GetObjectItemCaseSensitive(json, "athlete");
  if (cJSON_IsObject(athlete)) {
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(athlete, "id");
    if (cJSON_IsNumber(id)) {
      s_store.athlete_id = (int64_t) id->valuedouble;
    }
    const char *first = json_str(athlete, "firstname");
    const char *last = json_str(athlete, "lastname");
    snprintf(s_store.athlete_name, sizeof(s_store.athlete_name), "%s%s%s",
             first != NULL ? first : "", (first != NULL && last != NULL) ? " " : "", last != NULL ? last : "");
    changed = true;
  }
  esp_err_t err = changed ? store_save_locked() : ESP_OK;   /* Strava may rotate the refresh token */
  unlock();
  return err;
}

static esp_err_t refresh_access_token(const strava_store_t *store)
{
  char secret[STRAVA_SECRET_LEN * 3];
  char refresh[STRAVA_TOKEN_LEN * 3];
  char id[STRAVA_CLIENT_ID_LEN * 3];
  url_encode(store->client_secret, secret, sizeof(secret));
  url_encode(store->refresh_token, refresh, sizeof(refresh));
  url_encode(store->client_id, id, sizeof(id));
  char form[768];
  snprintf(form, sizeof(form), "client_id=%s&client_secret=%s&grant_type=refresh_token&refresh_token=%s",
           id, secret, refresh);

  int status = 0;
  cJSON *json = strava_request("https://www.strava.com/oauth/token", NULL, form, &status);
  esp_err_t err = (status == 200 && json != NULL) ? apply_token_response(json) : ESP_FAIL;
  cJSON_Delete(json);
  if (err != ESP_OK) {
    set_error(status == 400 || status == 401
      ? tr("Strava access was revoked. Connect again on the web page.")
      : tr("Strava is unreachable. Retrying..."));
  }
  return err;
}

static esp_err_t exchange_code(const char *code, char *error, size_t error_size)
{
  if (error != NULL && error_size > 0) error[0] = '\0';
  strava_store_t store;
  if (!lock()) return ESP_ERR_TIMEOUT;
  store = s_store;
  unlock();

  if (store.client_id[0] == '\0' || store.client_secret[0] == '\0') {
    snprintf(error, error_size, "Save the Client ID and Client Secret first.");
    return ESP_ERR_INVALID_STATE;
  }
  if (code == NULL || code[0] == '\0') {
    snprintf(error, error_size, "No authorization code found.");
    return ESP_ERR_INVALID_ARG;
  }

  char secret[STRAVA_SECRET_LEN * 3];
  char code_enc[256];
  char id[STRAVA_CLIENT_ID_LEN * 3];
  url_encode(store.client_secret, secret, sizeof(secret));
  url_encode(code, code_enc, sizeof(code_enc));
  url_encode(store.client_id, id, sizeof(id));
  char form[768];
  snprintf(form, sizeof(form), "client_id=%s&client_secret=%s&code=%s&grant_type=authorization_code",
           id, secret, code_enc);

  int status = 0;
  cJSON *json = strava_request("https://www.strava.com/oauth/token", NULL, form, &status);
  esp_err_t err = ESP_FAIL;
  if (status == 200 && json != NULL) {
    err = apply_token_response(json);
  } else if (status == 400 || status == 401) {
    snprintf(error, error_size, "Strava refused the code. Check the Client ID and Secret, and try connecting again (a code works only once).");
  } else {
    snprintf(error, error_size, "Could not reach Strava.");
  }
  cJSON_Delete(json);

  if (err == ESP_OK) {
    ESP_LOGI(TAG, "Connected to Strava");
    set_error("");
    strava_service_request_refresh();
  } else if (error != NULL && error[0] == '\0') {
    snprintf(error, error_size, "Saving the Strava keys failed.");
  }
  return err;
}

esp_err_t strava_connect_with_code(const char *code, char *error, size_t error_size)
{
  if (error != NULL && error_size > 0) error[0] = '\0';
  if (code == NULL || code[0] == '\0' || strlen(code) >= STRAVA_CODE_MAX) {
    snprintf(error, error_size, "No authorization code found.");
    return ESP_ERR_INVALID_ARG;
  }
  if (!s_task_started) {
    return exchange_code(code, error, error_size);   /* no task (Linux --demo): do it here */
  }

  if (!lock()) return ESP_ERR_TIMEOUT;
  if (s_exchange.pending) {
    unlock();
    snprintf(error, error_size, "Already connecting, try again in a moment.");
    return ESP_ERR_INVALID_STATE;
  }
  snprintf(s_exchange.code, sizeof(s_exchange.code), "%s", code);
  s_exchange.error[0] = '\0';
  s_exchange.done = false;
  s_exchange.pending = true;
  unlock();

  for (int waited = 0; waited < STRAVA_EXCHANGE_WAIT_MS; waited += 100) {
    vTaskDelay(pdMS_TO_TICKS(100));
    if (!lock()) continue;
    if (s_exchange.done) {
      esp_err_t result = s_exchange.result;
      snprintf(error, error_size, "%s", s_exchange.error);
      s_exchange.pending = false;
      s_exchange.done = false;
      unlock();
      return result;
    }
    unlock();
  }
  if (lock()) {
    s_exchange.pending = false;   /* a late answer is dropped */
    unlock();
  }
  snprintf(error, error_size, "Strava did not answer in time. Try connecting again.");
  return ESP_ERR_TIMEOUT;
}

/* Runs a queued code exchange; called on the Strava task. */
static void run_pending_exchange(void)
{
  char code[STRAVA_CODE_MAX];
  if (!lock()) return;
  bool todo = s_exchange.pending && !s_exchange.done;
  snprintf(code, sizeof(code), "%s", s_exchange.code);
  unlock();
  if (!todo) return;

  char error[sizeof(s_exchange.error)] = "";
  esp_err_t result;
  if (!connectivity_is_wifi_connected()) {
    snprintf(error, sizeof(error), "The clock has no internet connection.");
    result = ESP_ERR_INVALID_STATE;
  } else {
    result = exchange_code(code, error, sizeof(error));
  }
  if (lock()) {
    if (s_exchange.pending) {
      s_exchange.result = result;
      snprintf(s_exchange.error, sizeof(s_exchange.error), "%s", error);
      s_exchange.done = true;
    }
    unlock();
  }
}

esp_err_t strava_disconnect(void)
{
  if (!lock()) return ESP_ERR_TIMEOUT;
  s_store.refresh_token[0] = '\0';
  s_store.athlete_name[0] = '\0';
  s_store.athlete_id = 0;
  s_access_token[0] = '\0';
  s_access_expires_at = 0;
  s_snapshot.valid = false;
  s_snapshot.has_last = false;
  s_snapshot.route_count = 0;
  s_snapshot.error[0] = '\0';
  esp_err_t err = store_save_locked();
  unlock();
  return err;
}

/* ---- route ---------------------------------------------------------------- */

/* Google's encoded polyline -> points scaled into a 0..STRAVA_ROUTE_SPAN box
 * (aspect kept, centred), thinned to at most STRAVA_ROUTE_MAX_POINTS. */
static void decode_route(const char *encoded, strava_snapshot_t *out)
{
  out->route_count = 0;
  if (encoded == NULL || encoded[0] == '\0') return;

  float *lat = malloc(sizeof(float) * STRAVA_MAX_DECODED_POINTS);
  float *lon = malloc(sizeof(float) * STRAVA_MAX_DECODED_POINTS);
  if (lat == NULL || lon == NULL) {
    free(lat);
    free(lon);
    return;
  }

  size_t count = 0;
  int32_t v_lat = 0;
  int32_t v_lon = 0;
  const char *p = encoded;
  while (*p != '\0' && count < STRAVA_MAX_DECODED_POINTS) {
    int32_t values[2];
    bool ok = true;
    for (int axis = 0; axis < 2; ++axis) {
      int32_t result = 0;
      int shift = 0;
      int b;
      do {
        if (*p == '\0') { ok = false; break; }
        b = *p++ - 63;
        result |= (b & 0x1f) << shift;
        shift += 5;
      } while (b >= 0x20 && shift < 32);
      if (!ok) break;
      values[axis] = (result & 1) ? ~(result >> 1) : (result >> 1);
    }
    if (!ok) break;
    v_lat += values[0];
    v_lon += values[1];
    lat[count] = (float) v_lat * 1e-5f;
    lon[count] = (float) v_lon * 1e-5f;
    count++;
  }

  if (count >= 2) {
    float min_lat = lat[0], max_lat = lat[0], min_lon = lon[0], max_lon = lon[0];
    for (size_t i = 1; i < count; ++i) {
      if (lat[i] < min_lat) min_lat = lat[i];
      if (lat[i] > max_lat) max_lat = lat[i];
      if (lon[i] < min_lon) min_lon = lon[i];
      if (lon[i] > max_lon) max_lon = lon[i];
    }
    const float lon_scale = cosf((min_lat + max_lat) * 0.5f * 3.14159265f / 180.0f);
    const float width = (max_lon - min_lon) * lon_scale;
    const float height = max_lat - min_lat;
    const float span = width > height ? width : height;
    if (span > 1e-6f) {
      const float scale = (float) STRAVA_ROUTE_SPAN / span;
      const float off_x = ((float) STRAVA_ROUTE_SPAN - width * scale) * 0.5f;
      const float off_y = ((float) STRAVA_ROUTE_SPAN - height * scale) * 0.5f;
      const size_t keep = count < STRAVA_ROUTE_MAX_POINTS ? count : STRAVA_ROUTE_MAX_POINTS;
      for (size_t k = 0; k < keep; ++k) {
        size_t i = keep == 1 ? 0 : (k * (count - 1)) / (keep - 1);   /* first and last point kept */
        out->route_x[k] = (int16_t) (off_x + (lon[i] - min_lon) * lon_scale * scale);
        out->route_y[k] = (int16_t) (off_y + (max_lat - lat[i]) * scale);   /* north up */
      }
      out->route_count = (uint16_t) keep;
    }
  }
  free(lat);
  free(lon);
}

/* ---- fetching ------------------------------------------------------------- */

static void read_totals(const cJSON *stats, const char *key, strava_totals_t *out)
{
  const cJSON *totals = cJSON_GetObjectItemCaseSensitive(stats, key);
  memset(out, 0, sizeof(*out));
  if (!cJSON_IsObject(totals)) return;
  out->count = json_u32(totals, "count");
  out->distance_m = json_u32(totals, "distance");
  out->moving_time_s = json_u32(totals, "moving_time");
  out->elevation_m = json_u32(totals, "elevation_gain");
}

static esp_err_t fetch_athlete_id(const char *token, int64_t *out_id)
{
  int status = 0;
  cJSON *json = strava_request("https://www.strava.com/api/v3/athlete", token, NULL, &status);
  esp_err_t err = ESP_FAIL;
  if (status == 200 && json != NULL) {
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(json, "id");
    if (cJSON_IsNumber(id)) {
      *out_id = (int64_t) id->valuedouble;
      err = ESP_OK;
      if (lock()) {
        s_store.athlete_id = *out_id;
        const char *first = json_str(json, "firstname");
        const char *last = json_str(json, "lastname");
        snprintf(s_store.athlete_name, sizeof(s_store.athlete_name), "%s%s%s",
                 first != NULL ? first : "", (first != NULL && last != NULL) ? " " : "", last != NULL ? last : "");
        store_save_locked();
        unlock();
      }
    }
  }
  cJSON_Delete(json);
  return err;
}

static esp_err_t fetch_all(void)
{
  strava_store_t store;
  char token[STRAVA_TOKEN_LEN];
  time_t expires_at;
  if (!lock()) return ESP_ERR_TIMEOUT;
  store = s_store;
  snprintf(token, sizeof(token), "%s", s_access_token);
  expires_at = s_access_expires_at;
  s_snapshot.fetching = true;
  unlock();

  esp_err_t err = ESP_OK;
  if (token[0] == '\0' || time(NULL) + 300 >= expires_at) {
    err = refresh_access_token(&store);
    if (err != ESP_OK) return err;
    if (!lock()) return ESP_ERR_TIMEOUT;
    store = s_store;
    snprintf(token, sizeof(token), "%s", s_access_token);
    unlock();
  }

  if (store.athlete_id <= 0 && fetch_athlete_id(token, &store.athlete_id) != ESP_OK) {
    set_error(tr("Could not read your Strava profile."));
    return ESP_FAIL;
  }

  /* Totals */
  char url[160];
  snprintf(url, sizeof(url), "https://www.strava.com/api/v3/athletes/%lld/stats", (long long) store.athlete_id);
  int status = 0;
  cJSON *stats = strava_request(url, token, NULL, &status);
  if (status != 200 || stats == NULL) {
    cJSON_Delete(stats);
    if (status == 401) {
      if (lock()) { s_access_token[0] = '\0'; unlock(); }   /* fresh token on the next try */
    }
    set_error(status == 429 ? tr("Strava limit reached. Trying again later.") : tr("Could not read Strava totals."));
    return ESP_FAIL;
  }

  static const char *const YTD_KEYS[] = { "ytd_run_totals", "ytd_ride_totals", "ytd_swim_totals" };
  static const char *const RECENT_KEYS[] = { "recent_run_totals", "recent_ride_totals", "recent_swim_totals" };
  strava_totals_t ytd;
  strava_totals_t recent;
  read_totals(stats, YTD_KEYS[store.sport], &ytd);
  read_totals(stats, RECENT_KEYS[store.sport], &recent);
  cJSON_Delete(stats);

  /* Latest activity (any sport; its route is the nicest picture on the page) */
  strava_snapshot_t *last = calloc(1, sizeof(*last));
  if (last == NULL) return ESP_ERR_NO_MEM;
  cJSON *list = strava_request("https://www.strava.com/api/v3/athlete/activities?per_page=1", token, NULL, &status);
  const cJSON *activity = (status == 200 && cJSON_IsArray(list)) ? cJSON_GetArrayItem(list, 0) : NULL;
  if (cJSON_IsObject(activity)) {
    last->has_last = true;
    const char *name = json_str(activity, "name");
    const char *type = json_str(activity, "sport_type");
    if (type == NULL) type = json_str(activity, "type");
    snprintf(last->last_name, sizeof(last->last_name), "%s", name != NULL ? name : "");
    snprintf(last->last_type, sizeof(last->last_type), "%s", type != NULL ? type : "");
    last->last_distance_m = json_u32(activity, "distance");
    last->last_moving_time_s = json_u32(activity, "moving_time");
    const char *start = json_str(activity, "start_date_local");   /* "2026-12-13T08:12:44Z", local time */
    if (start == NULL || sscanf(start, "%d-%d-%d", &last->last_year, &last->last_month, &last->last_day) != 3) {
      last->last_year = last->last_month = last->last_day = 0;
    }
    const cJSON *map = cJSON_GetObjectItemCaseSensitive(activity, "map");
    decode_route(cJSON_IsObject(map) ? json_str(map, "summary_polyline") : NULL, last);
  }
  cJSON_Delete(list);

  if (lock()) {
    s_snapshot.valid = true;
    s_snapshot.updated_at = time(NULL);
    s_snapshot.ytd = ytd;
    s_snapshot.recent = recent;
    if (last->has_last || status == 200) {   /* keep the old one when only this request failed */
      s_snapshot.has_last = last->has_last;
      memcpy(s_snapshot.last_name, last->last_name, sizeof(s_snapshot.last_name));
      memcpy(s_snapshot.last_type, last->last_type, sizeof(s_snapshot.last_type));
      s_snapshot.last_distance_m = last->last_distance_m;
      s_snapshot.last_moving_time_s = last->last_moving_time_s;
      s_snapshot.last_year = last->last_year;
      s_snapshot.last_month = last->last_month;
      s_snapshot.last_day = last->last_day;
      s_snapshot.route_count = last->route_count;
      memcpy(s_snapshot.route_x, last->route_x, sizeof(s_snapshot.route_x));
      memcpy(s_snapshot.route_y, last->route_y, sizeof(s_snapshot.route_y));
    }
    s_snapshot.error[0] = '\0';
    unlock();
  }
  free(last);
  ESP_LOGI(TAG, "Strava updated: %u %s activities, %u m this year",
           (unsigned) ytd.count, strava_sport_name(store.sport), (unsigned) ytd.distance_m);
  return err;
}

static void strava_task(void *arg)
{
  (void) arg;
  int64_t last_ok_us = 0;
  int64_t last_try_us = 0;
  bool ever_ok = false;
  bool last_failed = false;

  int tick = 0;
  while (true) {
    vTaskDelay(pdMS_TO_TICKS(250));
    run_pending_exchange();   /* answered within a quarter second */
    if (++tick % 4 != 0) {
      continue;   /* the rest once a second */
    }

    bool configured = false;
    if (lock()) {
      configured = store_configured(&s_store);
      unlock();
    }
    if (!configured || !connectivity_is_wifi_connected() || !connectivity_is_time_valid()) {
      continue;
    }

    const int64_t now_us = esp_timer_get_time();
    bool due = s_refresh_requested
      || !ever_ok
      || now_us - last_ok_us >= STRAVA_REFRESH_INTERVAL_US;
    if (last_failed && !s_refresh_requested && now_us - last_try_us < STRAVA_RETRY_INTERVAL_US) {
      due = false;   /* don't hammer Strava (100 requests per 15 minutes) */
    }
    if (!due) {
      continue;
    }

    s_refresh_requested = false;
    last_try_us = now_us;
    esp_err_t err = fetch_all();
    if (lock()) {
      s_snapshot.fetching = false;
      unlock();
    }
    last_failed = err != ESP_OK;
    if (!last_failed) {
      ever_ok = true;
      last_ok_us = now_us;
    }
  }
}

/* ---- public --------------------------------------------------------------- */

esp_err_t strava_service_init(void)
{
  if (s_lock == NULL) {
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) return ESP_ERR_NO_MEM;
  }
  strava_store_t loaded;
  store_load(&loaded);
  if (!lock()) return ESP_ERR_TIMEOUT;
  s_store = loaded;
  memset(&s_snapshot, 0, sizeof(s_snapshot));
  s_snapshot.configured = store_configured(&s_store);
  s_snapshot.sport = s_store.sport;
  s_snapshot.goal = s_store.goal;
  snprintf(s_snapshot.athlete_name, sizeof(s_snapshot.athlete_name), "%s", s_store.athlete_name);
  unlock();
  return ESP_OK;
}

esp_err_t strava_service_start(void)
{
  if (s_task_started || s_demo) return ESP_OK;
  if (s_task_stack == NULL) {
    s_task_stack = heap_caps_malloc(STRAVA_STACK_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  }
  if (s_task_stack == NULL
      || xTaskCreateStatic(strava_task, "rwd_strava", STRAVA_STACK_SIZE, NULL, 3, s_task_stack, &s_task_tcb) == NULL) {
    return ESP_ERR_NO_MEM;
  }
  s_task_started = true;
  return ESP_OK;
}

void strava_service_use_demo_data(void)
{
  s_demo = true;
  if (!lock()) return;
  s_snapshot.configured = true;
  s_snapshot.valid = true;
  s_snapshot.updated_at = time(NULL);
  if (s_snapshot.goal == 0) s_snapshot.goal = 1500;
  s_snapshot.ytd = (strava_totals_t) { .count = 142, .distance_m = 1287400, .moving_time_s = 446520, .elevation_m = 8120 };
  s_snapshot.recent = (strava_totals_t) { .count = 11, .distance_m = 98300, .moving_time_s = 33780, .elevation_m = 540 };
  s_snapshot.has_last = true;
  snprintf(s_snapshot.last_name, sizeof(s_snapshot.last_name), "Morning Run");
  snprintf(s_snapshot.last_type, sizeof(s_snapshot.last_type), "Run");
  s_snapshot.last_distance_m = 12430;
  s_snapshot.last_moving_time_s = 3733;
  s_snapshot.last_year = 2026;
  s_snapshot.last_month = 12;
  s_snapshot.last_day = 13;
  snprintf(s_snapshot.athlete_name, sizeof(s_snapshot.athlete_name), "Demo Runner");

  /* A made-up wobbly loop, wider than tall like a park run. */
  const int n = STRAVA_ROUTE_MAX_POINTS;
  for (int i = 0; i < n; ++i) {
    float t = (float) i / (float) (n - 1) * 6.2831853f;
    float r = 0.78f + 0.14f * sinf(3.0f * t) + 0.06f * cosf(5.0f * t + 1.0f);
    s_snapshot.route_x[i] = (int16_t) (500.0f + 480.0f * r * cosf(t) * 0.98f);
    s_snapshot.route_y[i] = (int16_t) (500.0f + 330.0f * r * sinf(t));
  }
  s_snapshot.route_count = (uint16_t) n;
  unlock();
}

void strava_service_get_snapshot(strava_snapshot_t *out)
{
  if (out == NULL) return;
  if (!lock()) {
    memset(out, 0, sizeof(*out));
    return;
  }
  *out = s_snapshot;
  unlock();
}

void strava_service_request_refresh(void)
{
  s_refresh_requested = true;
}

void strava_settings_get(strava_settings_t *out)
{
  if (out == NULL) return;
  memset(out, 0, sizeof(*out));
  if (!lock()) return;
  snprintf(out->client_id, sizeof(out->client_id), "%s", s_store.client_id);
  out->has_secret = s_store.client_secret[0] != '\0';
  out->connected = s_store.refresh_token[0] != '\0';
  out->sport = s_store.sport;
  out->goal = s_store.goal;
  snprintf(out->athlete_name, sizeof(out->athlete_name), "%s", s_store.athlete_name);
  unlock();
}

esp_err_t strava_settings_update(const char *client_id, const char *client_secret,
                                 int32_t goal, const char *sport)
{
  strava_sport_t new_sport = STRAVA_SPORT_RUN;
  if (sport != NULL && !sport_from_name(sport, &new_sport)) {
    return ESP_ERR_INVALID_ARG;
  }
  if (client_id != NULL) {
    for (const char *c = client_id; *c != '\0'; ++c) {
      if (!isdigit((unsigned char) *c)) return ESP_ERR_INVALID_ARG;   /* Strava client ids are numbers */
    }
    if (strlen(client_id) >= STRAVA_CLIENT_ID_LEN) return ESP_ERR_INVALID_ARG;
  }
  if (client_secret != NULL && strlen(client_secret) >= STRAVA_SECRET_LEN) {
    return ESP_ERR_INVALID_ARG;
  }
  if (goal > 100000) {
    return ESP_ERR_INVALID_ARG;
  }

  if (!lock()) return ESP_ERR_TIMEOUT;
  bool app_changed = false;
  if (client_id != NULL && strcmp(client_id, s_store.client_id) != 0) {
    snprintf(s_store.client_id, sizeof(s_store.client_id), "%s", client_id);
    app_changed = true;
  }
  if (client_secret != NULL && client_secret[0] != '\0' && strcmp(client_secret, s_store.client_secret) != 0) {
    snprintf(s_store.client_secret, sizeof(s_store.client_secret), "%s", client_secret);
    app_changed = true;
  }
  if (app_changed) {
    /* Tokens belong to the old app: connect again. */
    s_store.refresh_token[0] = '\0';
    s_store.athlete_id = 0;
    s_store.athlete_name[0] = '\0';
    s_access_token[0] = '\0';
    s_access_expires_at = 0;
    s_snapshot.valid = false;
  }
  bool sport_changed = sport != NULL && new_sport != s_store.sport;
  if (sport != NULL) s_store.sport = new_sport;
  if (goal >= 0) s_store.goal = (uint32_t) goal;
  esp_err_t err = store_save_locked();
  unlock();

  if (sport_changed) {
    strava_service_request_refresh();
  }
  return err;
}
