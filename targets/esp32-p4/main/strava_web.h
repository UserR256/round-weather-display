#pragma once

#include "device_config.h"
#include "esp_err.h"
#include "esp_http_server.h"

// Strava API for the "Strava" tab of the clock's web page (web/index.html).
//
//   GET  /api/strava             app settings, connection state, last sync, error
//   POST /api/strava             { clientId, clientSecret, goal, sport } (any subset);
//                                { refresh: true } fetches right away
//   POST /api/strava/connect     { code } or { url } (the address Strava sent the
//                                browser to); trades the code for tokens
//   POST /api/strava/disconnect  forgets the tokens
//   GET  /strava/callback        Strava's redirect back to the clock (when the
//                                app's callback domain is the clock's address)
//
// `config` is only read (for the distance unit).
esp_err_t strava_web_register(httpd_handle_t server, const device_config_t *config);
