#pragma once

#include <stdbool.h>

#include "device_config.h"
#include "lvgl.h"

// Strava page: swipe up from the clock face, swipe down to return.
// Year total for the chosen sport with a goal ring, and the latest activity
// with its route. Data comes from strava_service.

// Builds the (hidden) page. Build it before the gesture layer: the page has
// no controls, so every touch goes to the gesture layer.
lv_obj_t *strava_view_create(lv_obj_t *parent);

// The round backdrop, so app_ui can add its night twin.
lv_obj_t *strava_view_stage_image(void);

// Updates the page from the latest Strava snapshot. Cheap when nothing
// changed; call when the page is shown and once a second while it is visible.
void strava_view_refresh(const device_config_t *config, bool night);
