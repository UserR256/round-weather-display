#include "strava_web.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_log.h"
#include "strava_service.h"

static const char *TAG = "strava_web";

#define STRAVA_MAX_HTTP_BODY 2048
#define STRAVA_CODE_MAX 128

static const device_config_t *s_config;

static esp_err_t send_json(httpd_req_t *req, const char *status, cJSON *json)
{
  if (json == NULL) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "JSON allocate failed");
  char *body = cJSON_PrintUnformatted(json);
  cJSON_Delete(json);
  if (body == NULL) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "JSON encode failed");
  httpd_resp_set_status(req, status);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  esp_err_t err = httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
  free(body);
  return err;
}

static esp_err_t send_error(httpd_req_t *req, const char *status, const char *message)
{
  cJSON *json = cJSON_CreateObject();
  if (json != NULL) cJSON_AddStringToObject(json, "error", message);
  return send_json(req, status, json);
}

static cJSON *read_json_body(httpd_req_t *req)
{
  if (req->content_len <= 0) { send_error(req, "400 Bad Request", "Empty request"); return NULL; }
  if (req->content_len > STRAVA_MAX_HTTP_BODY) { send_error(req, "400 Bad Request", "Request too large"); return NULL; }
  char *buf = calloc(req->content_len + 1, 1);
  if (buf == NULL) { send_error(req, "500 Internal Server Error", "Out of memory"); return NULL; }
  size_t received = 0;
  while (received < req->content_len) {
    int ret = httpd_req_recv(req, buf + received, req->content_len - received);
    if (ret == HTTPD_SOCK_ERR_TIMEOUT) continue;
    if (ret <= 0) { free(buf); send_error(req, "400 Bad Request", "Read failed"); return NULL; }
    received += (size_t) ret;
  }
  cJSON *json = cJSON_Parse(buf);
  free(buf);
  if (json == NULL) send_error(req, "400 Bad Request", "Invalid JSON");
  return json;
}

static const char *distance_unit(void)
{
  return (s_config != NULL && strcmp(s_config->units, "imperial") == 0) ? "mi" : "km";
}

static cJSON *state_json(void)
{
  strava_settings_t settings;
  strava_snapshot_t *snapshot = malloc(sizeof(*snapshot));
  cJSON *json = cJSON_CreateObject();
  if (snapshot == NULL || json == NULL) {
    free(snapshot);
    cJSON_Delete(json);
    return NULL;
  }
  strava_settings_get(&settings);
  strava_service_get_snapshot(snapshot);

  cJSON_AddStringToObject(json, "clientId", settings.client_id);
  cJSON_AddBoolToObject(json, "hasSecret", settings.has_secret);
  cJSON_AddBoolToObject(json, "connected", settings.connected);
  cJSON_AddStringToObject(json, "athlete", settings.athlete_name);
  cJSON_AddStringToObject(json, "sport", strava_sport_name(settings.sport));
  cJSON_AddNumberToObject(json, "goal", (double) settings.goal);
  cJSON_AddStringToObject(json, "unit", distance_unit());
  cJSON_AddBoolToObject(json, "fetching", snapshot->fetching);
  cJSON_AddNumberToObject(json, "updatedAt", snapshot->valid ? (double) snapshot->updated_at : 0);
  /* Not "error": the page treats that key as a failed request. */
  cJSON_AddStringToObject(json, "lastError", snapshot->error);
  if (snapshot->valid) {
    cJSON_AddNumberToObject(json, "ytdCount", snapshot->ytd.count);
    cJSON_AddNumberToObject(json, "ytdMeters", snapshot->ytd.distance_m);
  }
  free(snapshot);
  return json;
}

static esp_err_t strava_get_handler(httpd_req_t *req)
{
  return send_json(req, "200 OK", state_json());
}

static esp_err_t strava_post_handler(httpd_req_t *req)
{
  cJSON *body = read_json_body(req);
  if (body == NULL) return ESP_OK;

  const cJSON *id = cJSON_GetObjectItemCaseSensitive(body, "clientId");
  const cJSON *secret = cJSON_GetObjectItemCaseSensitive(body, "clientSecret");
  const cJSON *goal = cJSON_GetObjectItemCaseSensitive(body, "goal");
  const cJSON *sport = cJSON_GetObjectItemCaseSensitive(body, "sport");
  if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(body, "refresh"))) {
    strava_service_request_refresh();   /* "Update now" on the web page */
  }

  int32_t goal_value = -1;
  if (goal != NULL) {
    if (!cJSON_IsNumber(goal) || goal->valuedouble < 0 || goal->valuedouble > 100000) {
      cJSON_Delete(body);
      return send_error(req, "400 Bad Request", "The goal must be a number from 0 to 100000");
    }
    goal_value = (int32_t) (goal->valuedouble + 0.5);
  }

  esp_err_t err = strava_settings_update(
    cJSON_IsString(id) ? id->valuestring : NULL,
    cJSON_IsString(secret) ? secret->valuestring : NULL,
    goal_value,
    cJSON_IsString(sport) ? sport->valuestring : NULL
  );
  cJSON_Delete(body);
  if (err == ESP_ERR_INVALID_ARG) {
    return send_error(req, "400 Bad Request", "Check the Client ID (digits only) and the Client Secret");
  }
  if (err != ESP_OK) {
    return send_error(req, "500 Internal Server Error", "Saving to flash failed");
  }
  return send_json(req, "200 OK", state_json());
}

/* Finds code=... in a query string or a whole URL. */
static bool extract_code(const char *text, char *out, size_t out_size)
{
  out[0] = '\0';
  if (text == NULL) return false;
  const char *p = text;
  while ((p = strstr(p, "code=")) != NULL) {
    if (p == text || p[-1] == '?' || p[-1] == '&') {
      p += 5;
      size_t n = 0;
      while (p[n] != '\0' && p[n] != '&' && p[n] != '#' && n + 1 < out_size) {
        char c = p[n];
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_';
        if (!ok) return false;
        out[n] = c;
        n++;
      }
      out[n] = '\0';
      return n > 0;
    }
    p += 5;
  }
  /* A bare code pasted on its own */
  size_t len = strlen(text);
  if (len > 0 && len < out_size && strspn(text, "0123456789abcdefABCDEF") == len) {
    memcpy(out, text, len + 1);
    return true;
  }
  return false;
}

static esp_err_t strava_connect_handler(httpd_req_t *req)
{
  cJSON *body = read_json_body(req);
  if (body == NULL) return ESP_OK;
  const cJSON *code = cJSON_GetObjectItemCaseSensitive(body, "code");
  const cJSON *url = cJSON_GetObjectItemCaseSensitive(body, "url");
  const char *text = cJSON_IsString(code) ? code->valuestring : (cJSON_IsString(url) ? url->valuestring : NULL);

  if (text != NULL && strstr(text, "error=access_denied") != NULL) {
    cJSON_Delete(body);
    return send_error(req, "400 Bad Request", "Access was not granted on Strava. Try again and click Authorize.");
  }
  char found[STRAVA_CODE_MAX];
  bool ok = extract_code(text, found, sizeof(found));
  cJSON_Delete(body);
  if (!ok) {
    return send_error(req, "400 Bad Request", "No code found. Paste the full address from the browser's address bar.");
  }

  char error[160];
  if (strava_connect_with_code(found, error, sizeof(error)) != ESP_OK) {
    return send_error(req, "400 Bad Request", error);
  }
  return send_json(req, "200 OK", state_json());
}

static esp_err_t strava_disconnect_handler(httpd_req_t *req)
{
  if (strava_disconnect() != ESP_OK) {
    return send_error(req, "500 Internal Server Error", "Saving to flash failed");
  }
  return send_json(req, "200 OK", state_json());
}

/* Strava sends the browser here: http://<clock>/strava/callback?state=&code=...&scope=... */
static esp_err_t strava_callback_handler(httpd_req_t *req)
{
  char query[512] = "";
  char code[STRAVA_CODE_MAX] = "";
  char error[160] = "";
  bool ok = false;

  size_t query_len = httpd_req_get_url_query_len(req);
  if (query_len > 0 && query_len < sizeof(query)
      && httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    if (strstr(query, "error=access_denied") != NULL) {
      snprintf(error, sizeof(error), "Access was not granted on Strava.");
    } else if (!extract_code(query, code, sizeof(code))) {
      snprintf(error, sizeof(error), "Strava did not send a code.");
    } else {
      ok = strava_connect_with_code(code, error, sizeof(error)) == ESP_OK;
    }
  } else {
    snprintf(error, sizeof(error), "Strava did not send a code.");
  }

  char page[1024];
  snprintf(page, sizeof(page),
    "<!doctype html><html><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "%s<title>Strava</title>"
    "<style>body{font-family:system-ui,sans-serif;background:#0e1420;color:#e6effa;"
    "display:grid;place-items:center;min-height:100vh;margin:0;text-align:center}"
    "a{color:#fc4c02}</style></head><body><div><h1>%s</h1><p>%s</p>"
    "<p><a href=\"/#strava\">Back to the clock</a></p></div></body></html>",
    ok ? "<meta http-equiv=\"refresh\" content=\"2;url=/#strava\">" : "",
    ok ? "Connected to Strava" : "Not connected",
    ok ? "The clock fetches your totals now." : error);
  httpd_resp_set_type(req, "text/html");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, page, HTTPD_RESP_USE_STRLEN);
}

esp_err_t strava_web_register(httpd_handle_t server, const device_config_t *config)
{
  if (server == NULL) return ESP_ERR_INVALID_STATE;
  s_config = config;

  const httpd_uri_t handlers[] = {
    { .uri = "/api/strava/connect",    .method = HTTP_POST, .handler = strava_connect_handler },
    { .uri = "/api/strava/disconnect", .method = HTTP_POST, .handler = strava_disconnect_handler },
    { .uri = "/api/strava",            .method = HTTP_GET,  .handler = strava_get_handler },
    { .uri = "/api/strava",            .method = HTTP_POST, .handler = strava_post_handler },
    { .uri = "/strava/callback",       .method = HTTP_GET,  .handler = strava_callback_handler },
  };
  for (size_t i = 0; i < sizeof(handlers) / sizeof(handlers[0]); i++) {
    esp_err_t err = httpd_register_uri_handler(server, &handlers[i]);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "Registering %s failed: %s", handlers[i].uri, esp_err_to_name(err));
      return err;
    }
  }
  ESP_LOGI(TAG, "Strava API ready");
  return ESP_OK;
}
