#include "app_ui_strava.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "assets/lv_font_wind_speed_70.h"
#include "assets/round_stage_day.h"
#include "assets/round_stage_night.h"
#include "device_discovery.h"
#include "i18n.h"
#include "strava_service.h"

/* Layout on the 800 x 800 round screen, offsets from the centre. The goal ring
 * sits inside the baked ring (r 358) and the volume arc that lies on it. */
#define GOAL_RING_RADIUS 322
#define GOAL_RING_WIDTH  14
#define ROUTE_BOX_W      300
#define ROUTE_BOX_H      150
#define ROUTE_BOX_Y      72      /* centre of the route box */

typedef struct {
  lv_obj_t *view;
  lv_obj_t *stage_image;
  lv_obj_t *goal_ring;
  lv_obj_t *brand_label;
  lv_obj_t *sport_label;
  lv_obj_t *number_row;
  lv_obj_t *number_label;
  lv_obj_t *unit_label;
  lv_obj_t *goal_label;
  lv_obj_t *totals_label;
  lv_obj_t *route_line;
  lv_obj_t *recent_title;
  lv_obj_t *recent_label;
  lv_obj_t *last_name_label;
  lv_obj_t *last_detail_label;
  lv_obj_t *footer_label;
  lv_obj_t *message_label;
  lv_point_precise_t route_points[STRAVA_ROUTE_MAX_POINTS];

  bool drawn;
  bool drawn_night;
  bool drawn_imperial;
  bool drawn_configured;
  bool drawn_valid;
  bool drawn_fetching;
  time_t drawn_updated_at;
  uint32_t drawn_goal;
  strava_sport_t drawn_sport;
  char drawn_error[STRAVA_ERROR_LEN];
} strava_view_t;

static strava_view_t s_view;
static strava_snapshot_t s_snap;   /* static: ~650 bytes, kept off the UI task stack */

static const char *const MONTH_SHORT[] = {
  "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
};

/* ---- colours ---------------------------------------------------------------- */

static lv_color_t strava_orange(bool night) { return night ? lv_color_hex(0xec4700) : lv_color_hex(0xfc4c02); }
static lv_color_t text_primary(bool night)  { return night ? lv_color_hex(0xec4700) : lv_color_hex(0xf5f8ff); }
static lv_color_t text_muted(bool night)    { return night ? lv_color_hex(0xa83300) : lv_color_hex(0xa6b6cf); }
static lv_color_t text_subtle(bool night)   { return night ? lv_color_hex(0x7a2500) : lv_color_hex(0x6d819d); }
static lv_color_t ring_track(bool night)    { return night ? lv_color_hex(0x2a0c00) : lv_color_hex(0x1a2638); }

/* ---- helpers ---------------------------------------------------------------- */

static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font, int32_t y, int32_t width)
{
  lv_obj_t *label = lv_label_create(parent);
  lv_obj_set_style_text_font(label, font, 0);
  lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
  lv_label_set_text(label, "");
  if (width > 0) {
    lv_obj_set_width(label, width);
    lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_DOTS);
  }
  lv_obj_align(label, LV_ALIGN_CENTER, 0, y);
  return label;
}

static void show(lv_obj_t *obj, bool visible)
{
  if (obj == NULL) return;
  if (visible) {
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
  }
}

static double to_unit(uint32_t meters, bool imperial)
{
  return imperial ? (double) meters / 1609.344 : (double) meters / 1000.0;
}

/* "12.4" (or "12,4" in Dutch) */
static void format_decimal(char *out, size_t out_size, double value)
{
  long tenths = (long) (value * 10.0 + 0.5);
  snprintf(out, out_size, "%ld%c%ld", tenths / 10, i18n_language() == I18N_NL ? ',' : '.', tenths % 10);
}

static void format_hours(char *out, size_t out_size, uint32_t seconds)
{
  snprintf(out, out_size, tr("%uh %02um"), (unsigned) (seconds / 3600), (unsigned) ((seconds / 60) % 60));
}

static void format_duration(char *out, size_t out_size, uint32_t seconds)
{
  if (seconds >= 3600) {
    snprintf(out, out_size, "%u:%02u:%02u", (unsigned) (seconds / 3600), (unsigned) ((seconds / 60) % 60), (unsigned) (seconds % 60));
  } else {
    snprintf(out, out_size, "%u:%02u", (unsigned) (seconds / 60), (unsigned) (seconds % 60));
  }
}

static const char *sport_title(strava_sport_t sport)
{
  switch (sport) {
    case STRAVA_SPORT_RIDE: return tr("Cycling");
    case STRAVA_SPORT_SWIM: return tr("Swimming");
    case STRAVA_SPORT_RUN:
    default:                return tr("Running");
  }
}

static int activities_year(void)
{
  time_t now = time(NULL);
  struct tm local;
  localtime_r(&now, &local);
  return local.tm_year + 1900;
}

/* Fits the route (0..STRAVA_ROUTE_SPAN, aspect kept) into the route box. */
static void layout_route(void)
{
  if (s_snap.route_count < 2) {
    lv_line_set_points(s_view.route_line, s_view.route_points, 0);
    return;
  }
  int32_t min_x = s_snap.route_x[0], max_x = min_x, min_y = s_snap.route_y[0], max_y = min_y;
  for (uint16_t i = 1; i < s_snap.route_count; ++i) {
    if (s_snap.route_x[i] < min_x) min_x = s_snap.route_x[i];
    if (s_snap.route_x[i] > max_x) max_x = s_snap.route_x[i];
    if (s_snap.route_y[i] < min_y) min_y = s_snap.route_y[i];
    if (s_snap.route_y[i] > max_y) max_y = s_snap.route_y[i];
  }
  const float inner_w = ROUTE_BOX_W - 8;   /* room for the line width */
  const float inner_h = ROUTE_BOX_H - 8;
  float w = (float) (max_x - min_x);
  float h = (float) (max_y - min_y);
  float scale_x = w > 0 ? inner_w / w : 1e9f;
  float scale_y = h > 0 ? inner_h / h : 1e9f;
  float scale = scale_x < scale_y ? scale_x : scale_y;
  if (scale > 1e8f) scale = 1.0f;   /* a single spot */
  float off_x = (ROUTE_BOX_W - w * scale) * 0.5f;
  float off_y = (ROUTE_BOX_H - h * scale) * 0.5f;
  for (uint16_t i = 0; i < s_snap.route_count; ++i) {
    s_view.route_points[i].x = (lv_value_precise_t) (off_x + (float) (s_snap.route_x[i] - min_x) * scale);
    s_view.route_points[i].y = (lv_value_precise_t) (off_y + (float) (s_snap.route_y[i] - min_y) * scale);
  }
  lv_line_set_points(s_view.route_line, s_view.route_points, s_snap.route_count);
}

/* ---- build ------------------------------------------------------------------ */

lv_obj_t *strava_view_create(lv_obj_t *parent)
{
  memset(&s_view, 0, sizeof(s_view));

  lv_obj_t *view = lv_obj_create(parent);
  s_view.view = view;
  lv_obj_set_size(view, LV_PCT(100), LV_PCT(100));
  lv_obj_set_style_bg_color(view, lv_color_hex(0x07101c), 0);
  lv_obj_set_style_bg_opa(view, LV_OPA_COVER, 0);
  lv_obj_set_style_border_width(view, 0, 0);
  lv_obj_set_style_pad_all(view, 0, 0);
  lv_obj_set_scrollbar_mode(view, LV_SCROLLBAR_MODE_OFF);
  lv_obj_remove_flag(view, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_remove_flag(view, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(view, LV_OBJ_FLAG_HIDDEN);

  s_view.stage_image = lv_image_create(view);
  lv_image_set_src(s_view.stage_image, &round_stage_day);
  lv_obj_align(s_view.stage_image, LV_ALIGN_CENTER, 0, 0);

  /* Goal ring: starts at the top and fills clockwise. */
  s_view.goal_ring = lv_arc_create(view);
  lv_obj_set_size(s_view.goal_ring, 2 * GOAL_RING_RADIUS + GOAL_RING_WIDTH, 2 * GOAL_RING_RADIUS + GOAL_RING_WIDTH);
  lv_obj_align(s_view.goal_ring, LV_ALIGN_CENTER, 0, 0);
  lv_arc_set_rotation(s_view.goal_ring, 270);
  lv_arc_set_bg_angles(s_view.goal_ring, 0, 360);
  lv_arc_set_range(s_view.goal_ring, 0, 1000);
  lv_arc_set_value(s_view.goal_ring, 0);
  lv_obj_set_style_bg_opa(s_view.goal_ring, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(s_view.goal_ring, 0, 0);
  lv_obj_set_style_pad_all(s_view.goal_ring, 0, 0);
  lv_obj_set_style_arc_width(s_view.goal_ring, GOAL_RING_WIDTH, LV_PART_MAIN);
  lv_obj_set_style_arc_width(s_view.goal_ring, GOAL_RING_WIDTH, LV_PART_INDICATOR);
  lv_obj_set_style_arc_rounded(s_view.goal_ring, true, LV_PART_INDICATOR);
  lv_obj_set_style_bg_opa(s_view.goal_ring, LV_OPA_TRANSP, LV_PART_KNOB);
  lv_obj_set_style_pad_all(s_view.goal_ring, 0, LV_PART_KNOB);
  lv_obj_remove_flag(s_view.goal_ring, LV_OBJ_FLAG_CLICKABLE);

  s_view.brand_label = make_label(view, &lv_font_montserrat_18, -250, 0);
  lv_obj_set_style_text_letter_space(s_view.brand_label, 4, 0);
  lv_label_set_text(s_view.brand_label, "STRAVA");
  s_view.sport_label = make_label(view, &lv_font_montserrat_24, -216, 420);

  /* Big year total with its unit next to it */
  s_view.number_row = lv_obj_create(view);
  lv_obj_remove_style_all(s_view.number_row);
  lv_obj_set_size(s_view.number_row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
  lv_obj_set_flex_flow(s_view.number_row, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(s_view.number_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
  lv_obj_set_style_pad_column(s_view.number_row, 10, 0);
  lv_obj_remove_flag(s_view.number_row, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_align(s_view.number_row, LV_ALIGN_CENTER, 0, -140);
  s_view.number_label = lv_label_create(s_view.number_row);
  lv_obj_set_style_text_font(s_view.number_label, &lv_font_wind_speed_70, 0);
  lv_label_set_text(s_view.number_label, "0");
  s_view.unit_label = lv_label_create(s_view.number_row);
  lv_obj_set_style_text_font(s_view.unit_label, &lv_font_montserrat_32, 0);
  lv_obj_set_style_pad_bottom(s_view.unit_label, 8, 0);
  lv_label_set_text(s_view.unit_label, "km");

  s_view.goal_label = make_label(view, &lv_font_montserrat_24, -76, 480);
  s_view.totals_label = make_label(view, &lv_font_montserrat_24, -40, 500);

  /* Route of the latest activity, or the last 4 weeks when it has none */
  s_view.route_line = lv_line_create(view);
  lv_obj_set_size(s_view.route_line, ROUTE_BOX_W, ROUTE_BOX_H);
  lv_obj_align(s_view.route_line, LV_ALIGN_CENTER, 0, ROUTE_BOX_Y);
  lv_obj_set_style_line_width(s_view.route_line, 4, 0);
  lv_obj_set_style_line_rounded(s_view.route_line, true, 0);
  lv_obj_remove_flag(s_view.route_line, LV_OBJ_FLAG_CLICKABLE);
  s_view.recent_title = make_label(view, &lv_font_montserrat_18, ROUTE_BOX_Y - 22, 400);
  s_view.recent_label = make_label(view, &lv_font_montserrat_24, ROUTE_BOX_Y + 12, 460);

  s_view.last_name_label = make_label(view, &lv_font_montserrat_24, 182, 440);
  s_view.last_detail_label = make_label(view, &lv_font_montserrat_18, 216, 400);
  s_view.footer_label = make_label(view, &lv_font_montserrat_14, 250, 300);

  /* Shown instead of the figures while there is nothing to show */
  s_view.message_label = make_label(view, &lv_font_montserrat_24, 30, 480);
  lv_label_set_long_mode(s_view.message_label, LV_LABEL_LONG_MODE_WRAP);

  return view;
}

lv_obj_t *strava_view_stage_image(void)
{
  return s_view.stage_image;
}

/* ---- update ----------------------------------------------------------------- */

static void apply_colors(bool night)
{
  lv_image_set_src(s_view.stage_image, night ? &round_stage_night : &round_stage_day);
  lv_obj_set_style_arc_color(s_view.goal_ring, ring_track(night), LV_PART_MAIN);
  lv_obj_set_style_arc_color(s_view.goal_ring, strava_orange(night), LV_PART_INDICATOR);
  lv_obj_set_style_line_color(s_view.route_line, strava_orange(night), 0);
  lv_obj_set_style_text_color(s_view.brand_label, strava_orange(night), 0);
  lv_obj_set_style_text_color(s_view.sport_label, text_muted(night), 0);
  lv_obj_set_style_text_color(s_view.number_label, text_primary(night), 0);
  lv_obj_set_style_text_color(s_view.unit_label, text_muted(night), 0);
  lv_obj_set_style_text_color(s_view.goal_label, strava_orange(night), 0);
  lv_obj_set_style_text_color(s_view.totals_label, text_muted(night), 0);
  lv_obj_set_style_text_color(s_view.recent_title, text_subtle(night), 0);
  lv_obj_set_style_text_color(s_view.recent_label, text_primary(night), 0);
  lv_obj_set_style_text_color(s_view.last_name_label, text_primary(night), 0);
  lv_obj_set_style_text_color(s_view.last_detail_label, text_muted(night), 0);
  lv_obj_set_style_text_color(s_view.footer_label, text_subtle(night), 0);
  lv_obj_set_style_text_color(s_view.message_label, text_primary(night), 0);
}

static void show_figures(bool visible)
{
  lv_obj_t *const figures[] = {
    s_view.number_row, s_view.goal_label, s_view.totals_label, s_view.route_line, s_view.recent_title,
    s_view.recent_label, s_view.last_name_label, s_view.last_detail_label,
  };
  for (size_t i = 0; i < sizeof(figures) / sizeof(figures[0]); ++i) {
    show(figures[i], visible);
  }
  show(s_view.message_label, !visible);
}

static void draw_figures(bool imperial)
{
  const char *unit = imperial ? "mi" : "km";
  char text[96];
  char a[24];
  char b[24];

  const double total = to_unit(s_snap.ytd.distance_m, imperial);
  snprintf(text, sizeof(text), "%ld", (long) (total + 0.5));
  lv_label_set_text(s_view.number_label, text);
  lv_label_set_text(s_view.unit_label, unit);

  if (s_snap.goal > 0) {
    const double fraction = total / (double) s_snap.goal;
    lv_arc_set_value(s_view.goal_ring, fraction >= 1.0 ? 1000 : (int32_t) (fraction * 1000.0));
    snprintf(text, sizeof(text), tr("%d%% of %u %s"), (int) (fraction * 100.0), (unsigned) s_snap.goal, unit);
    show(s_view.goal_ring, true);
  } else {
    snprintf(text, sizeof(text), "%s", tr("No yearly goal set"));
    show(s_view.goal_ring, false);
  }
  lv_label_set_text(s_view.goal_label, text);

  format_hours(a, sizeof(a), s_snap.ytd.moving_time_s);
  snprintf(text, sizeof(text), s_snap.ytd.count == 1 ? tr("%u activity  |  %s") : tr("%u activities  |  %s"),
           (unsigned) s_snap.ytd.count, a);
  lv_label_set_text(s_view.totals_label, text);

  /* Route, or the last four weeks in its place */
  const bool has_route = s_snap.has_last && s_snap.route_count >= 2;
  layout_route();
  show(s_view.route_line, has_route);
  show(s_view.recent_title, !has_route);
  show(s_view.recent_label, !has_route);
  lv_label_set_text(s_view.recent_title, tr("LAST 4 WEEKS"));
  format_decimal(a, sizeof(a), to_unit(s_snap.recent.distance_m, imperial));
  snprintf(text, sizeof(text), s_snap.recent.count == 1 ? tr("%s %s  |  %u activity") : tr("%s %s  |  %u activities"),
           a, unit, (unsigned) s_snap.recent.count);
  lv_label_set_text(s_view.recent_label, text);

  if (s_snap.has_last) {
    lv_label_set_text(s_view.last_name_label, s_snap.last_name[0] != '\0' ? s_snap.last_name : s_snap.last_type);
    format_decimal(a, sizeof(a), to_unit(s_snap.last_distance_m, imperial));
    format_duration(b, sizeof(b), s_snap.last_moving_time_s);
    if (s_snap.last_month >= 1 && s_snap.last_month <= 12) {
      snprintf(text, sizeof(text), "%s %s  |  %s  |  %d %s", a, unit, b, s_snap.last_day, tr(MONTH_SHORT[s_snap.last_month - 1]));
    } else {
      snprintf(text, sizeof(text), "%s %s  |  %s", a, unit, b);
    }
    lv_label_set_text(s_view.last_detail_label, text);
  } else {
    lv_label_set_text(s_view.last_name_label, "");
    lv_label_set_text(s_view.last_detail_label, "");
  }
}

void strava_view_refresh(const device_config_t *config, bool night)
{
  if (s_view.view == NULL) return;

  strava_service_get_snapshot(&s_snap);
  const bool imperial = config != NULL && strcmp(config->units, "imperial") == 0;

  if (s_view.drawn
      && s_view.drawn_night == night
      && s_view.drawn_imperial == imperial
      && s_view.drawn_configured == s_snap.configured
      && s_view.drawn_valid == s_snap.valid
      && s_view.drawn_fetching == s_snap.fetching
      && s_view.drawn_updated_at == s_snap.updated_at
      && s_view.drawn_goal == s_snap.goal
      && s_view.drawn_sport == s_snap.sport
      && strcmp(s_view.drawn_error, s_snap.error) == 0) {
    return;
  }
  s_view.drawn = true;
  s_view.drawn_night = night;
  s_view.drawn_imperial = imperial;
  s_view.drawn_configured = s_snap.configured;
  s_view.drawn_valid = s_snap.valid;
  s_view.drawn_fetching = s_snap.fetching;
  s_view.drawn_updated_at = s_snap.updated_at;
  s_view.drawn_goal = s_snap.goal;
  s_view.drawn_sport = s_snap.sport;
  memcpy(s_view.drawn_error, s_snap.error, sizeof(s_view.drawn_error));

  apply_colors(night);

  char text[160];
  snprintf(text, sizeof(text), "%s %d", sport_title(s_snap.sport), activities_year());
  lv_label_set_text(s_view.sport_label, text);

  if (!s_snap.configured) {
    char url[96];
    discovery_local_url(url, sizeof(url));
    snprintf(text, sizeof(text), "%s\n\n%s#strava", tr("Connect Strava on the clock's web page:"), url);
    lv_label_set_text(s_view.message_label, text);
    lv_arc_set_value(s_view.goal_ring, 0);
    show(s_view.goal_ring, true);
    show_figures(false);
    lv_label_set_text(s_view.footer_label, "");
    return;
  }

  if (!s_snap.valid) {
    lv_label_set_text(s_view.message_label,
                      s_snap.error[0] != '\0' ? s_snap.error : tr("Loading your Strava totals..."));
    lv_arc_set_value(s_view.goal_ring, 0);
    show(s_view.goal_ring, true);
    show_figures(false);
    lv_label_set_text(s_view.footer_label, "");
    return;
  }

  show_figures(true);
  draw_figures(imperial);

  if (s_snap.error[0] != '\0') {
    lv_label_set_text(s_view.footer_label, s_snap.error);
  } else {
    struct tm local;
    localtime_r(&s_snap.updated_at, &local);
    snprintf(text, sizeof(text), tr("Updated %02d:%02d"), local.tm_hour, local.tm_min);
    lv_label_set_text(s_view.footer_label, text);
  }
}
