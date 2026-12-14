#pragma once

// Strava year totals for the clock's Strava page (swipe up from home).
//
// The clock talks to the Strava API itself with the owner's own API app
// (client id + secret from strava.com/settings/api). The web page's Strava tab
// sends the user through Strava's authorization once; the clock then keeps a
// refresh token in NVS (namespace "strava") and fetches, every 30 minutes:
//
//   POST /oauth/token                    new access token (and maybe a new refresh token)
//   GET  /api/v3/athletes/{id}/stats     year-to-date and last-4-weeks totals
//   GET  /api/v3/athlete/activities      the latest activity, with its route
//
// Strava's stats endpoint only counts activities visible to "Everyone".
// A factory reset erases the stored keys together with the other settings.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "esp_err.h"

#define STRAVA_ROUTE_MAX_POINTS 96
#define STRAVA_ROUTE_SPAN 1000          /* route points are 0..STRAVA_ROUTE_SPAN on both axes */
#define STRAVA_NAME_LEN 64
#define STRAVA_ERROR_LEN 96
#define STRAVA_CLIENT_ID_LEN 16
#define STRAVA_SECRET_LEN 64

typedef enum {
  STRAVA_SPORT_RUN = 0,
  STRAVA_SPORT_RIDE,
  STRAVA_SPORT_SWIM,
} strava_sport_t;

typedef struct {
  uint32_t count;
  uint32_t distance_m;
  uint32_t moving_time_s;
  uint32_t elevation_m;
} strava_totals_t;

typedef struct {
  bool configured;      /* client id, secret and a refresh token are stored */
  bool valid;           /* the figures below come from a successful fetch */
  bool fetching;
  time_t updated_at;    /* last successful fetch */
  strava_sport_t sport; /* which totals the page shows */
  uint32_t goal;        /* yearly goal in the clock's distance unit (km or mi), 0 = none */
  strava_totals_t ytd;
  strava_totals_t recent;   /* last 4 weeks */

  bool has_last;
  char last_name[STRAVA_NAME_LEN];
  char last_type[24];       /* Strava sport_type, e.g. "Run", "Ride", "TrailRun" */
  uint32_t last_distance_m;
  uint32_t last_moving_time_s;
  int last_year, last_month, last_day;   /* local start date, month 1..12 */
  uint16_t route_count;     /* 0 = no route (indoor, or no GPS) */
  int16_t route_x[STRAVA_ROUTE_MAX_POINTS];
  int16_t route_y[STRAVA_ROUTE_MAX_POINTS];

  char athlete_name[STRAVA_NAME_LEN];
  char error[STRAVA_ERROR_LEN];   /* last problem, "" when fine */
} strava_snapshot_t;

typedef struct {
  char client_id[STRAVA_CLIENT_ID_LEN];
  bool has_secret;
  bool connected;           /* a refresh token is stored */
  strava_sport_t sport;
  uint32_t goal;
  char athlete_name[STRAVA_NAME_LEN];
} strava_settings_t;

// Loads the stored settings. Call once at start, before the other functions.
esp_err_t strava_service_init(void);

// Starts the background task (waits for Wi-Fi and network time by itself).
esp_err_t strava_service_start(void);

// Linux --demo: fills the page with made-up figures and never goes online.
void strava_service_use_demo_data(void);

void strava_service_get_snapshot(strava_snapshot_t *out);

// Fetch as soon as possible (after a settings change, or from the web page).
void strava_service_request_refresh(void);

void strava_settings_get(strava_settings_t *out);

// NULL / negative leaves a field as it is. An empty secret is ignored, so the
// web page never has to send the stored secret back.
esp_err_t strava_settings_update(const char *client_id, const char *client_secret,
                                 int32_t goal, const char *sport);

// Trades an authorization code (from Strava's redirect) for tokens and stores
// them. The HTTPS request runs on the Strava task (stack in PSRAM); this call
// waits for it, up to 25 s. On failure `error` says why.
esp_err_t strava_connect_with_code(const char *code, char *error, size_t error_size);

// Forgets the tokens and the athlete (client id and secret stay).
esp_err_t strava_disconnect(void);

const char *strava_sport_name(strava_sport_t sport);   /* "run", "ride", "swim" */
