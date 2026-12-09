#include "app_ui_alarm.h"
#include "audio_alarm.h"
#include "i18n.h"
#include "lvgl.h"
#include "esp_log.h"
#include <stdio.h>

static const char *TAG = "ui_alarm";

/* Alarm panel (opened from Settings): pick one of the ALARM_COUNT alarms with
 * the number buttons, set its time, days and sound. "Save" stores all of them
 * plus the snooze length; "Close" throws the edits away. */
#define PANEL_W 560
#define PANEL_H 500

static const uint8_t SNOOZE_CHOICES[] = { 5, 10, 15, 20, 30 };

static lv_obj_t *s_alarm_panel = NULL;
static lv_obj_t *s_ring_popup = NULL;
static lv_obj_t *s_ring_title = NULL;
static lv_obj_t *s_ring_sub = NULL;
static lv_obj_t *s_ring_snooze_label = NULL;
static lv_obj_t *s_select_btns[ALARM_COUNT];
static lv_obj_t *s_day_btns[7];
static lv_obj_t *s_days_hint = NULL;
static lv_obj_t *s_hour_roller = NULL;
static lv_obj_t *s_minute_roller = NULL;
static lv_obj_t *s_enable_btn = NULL;
static lv_obj_t *s_type_btn = NULL;
static lv_obj_t *s_snooze_btn = NULL;

static alarm_config_t s_edit[ALARM_COUNT];
static size_t s_sel = 0;
static uint8_t s_edit_snooze = ALARM_SNOOZE_DEFAULT_MINUTES;

static lv_color_t col_on(void)   { return lv_color_hex(0x2e7d32); }
static lv_color_t col_off(void)  { return lv_color_hex(0x2a3347); }
static lv_color_t col_sel(void)  { return lv_color_hex(0x1f6fb5); }

static void set_btn_text(lv_obj_t *btn, const char *text) {
  if (btn == NULL) return;
  lv_obj_t *label = lv_obj_get_child(btn, 0);
  if (label) lv_label_set_text(label, text);
}

/* Short day names, Monday first (bit 0). */
static const char *day_short(int day) {
  static const char *const EN[] = { "Mo", "Tu", "We", "Th", "Fr", "Sa", "Su" };
  return tr(EN[day]);
}

static const char *days_summary(uint8_t days) {
  if (days == ALARM_DAYS_ONCE) return tr("Rings once, then switches off");
  if (days == ALARM_DAYS_ALL) return tr("Every day");
  if (days == ALARM_DAYS_WORKDAYS) return tr("Weekdays");
  if (days == ALARM_DAYS_WEEKEND) return tr("Weekend");
  return tr("On the selected days");
}

static void read_rollers(void) {
  if (s_hour_roller) s_edit[s_sel].hour = (uint8_t) lv_roller_get_selected(s_hour_roller);
  if (s_minute_roller) s_edit[s_sel].minute = (uint8_t) lv_roller_get_selected(s_minute_roller);
}

static void refresh_alarm_panel(void) {
  const alarm_config_t *a = &s_edit[s_sel];
  char text[48];

  for (size_t i = 0; i < ALARM_COUNT; i++) {
    if (!s_select_btns[i]) continue;
    lv_obj_set_style_bg_color(s_select_btns[i], i == s_sel ? col_sel() : col_off(), 0);
    lv_obj_t *label = lv_obj_get_child(s_select_btns[i], 0);
    if (label) {
      /* Enabled alarms show their number in green when not selected. */
      lv_obj_set_style_text_color(label,
        (i != s_sel && s_edit[i].enabled) ? lv_color_hex(0x7ee787) : lv_color_white(), 0);
    }
  }
  if (s_hour_roller) lv_roller_set_selected(s_hour_roller, a->hour, LV_ANIM_OFF);
  if (s_minute_roller) lv_roller_set_selected(s_minute_roller, a->minute, LV_ANIM_OFF);
  for (int d = 0; d < 7; d++) {
    if (s_day_btns[d]) {
      lv_obj_set_style_bg_color(s_day_btns[d], (a->days & (1u << d)) ? col_sel() : col_off(), 0);
    }
  }
  if (s_days_hint) lv_label_set_text(s_days_hint, days_summary(a->days));

  set_btn_text(s_enable_btn, a->enabled ? tr("Alarm: ON") : tr("Alarm: OFF"));
  if (s_enable_btn) lv_obj_set_style_bg_color(s_enable_btn, a->enabled ? col_on() : col_off(), 0);
  set_btn_text(s_type_btn, a->type == ALARM_TYPE_RADIO ? tr("Type: Radio") : tr("Type: Beep"));
  snprintf(text, sizeof(text), tr("Snooze: %u min"), (unsigned) s_edit_snooze);
  set_btn_text(s_snooze_btn, text);
}

static void select_event_cb(lv_event_t *e) {
  size_t index = (size_t) (uintptr_t) lv_event_get_user_data(e);
  if (index >= ALARM_COUNT || index == s_sel) return;
  read_rollers();
  s_sel = index;
  refresh_alarm_panel();
}

static void day_event_cb(lv_event_t *e) {
  int day = (int) (intptr_t) lv_event_get_user_data(e);
  read_rollers();
  s_edit[s_sel].days ^= (uint8_t) (1u << day);
  refresh_alarm_panel();
}

static void enable_event_cb(lv_event_t *e) {
  (void)e;
  read_rollers();
  s_edit[s_sel].enabled = !s_edit[s_sel].enabled;
  refresh_alarm_panel();
}

static void type_event_cb(lv_event_t *e) {
  (void)e;
  read_rollers();
  s_edit[s_sel].type = (s_edit[s_sel].type == ALARM_TYPE_BEEP) ? ALARM_TYPE_RADIO : ALARM_TYPE_BEEP;
  refresh_alarm_panel();
}

static void snooze_len_event_cb(lv_event_t *e) {
  (void)e;
  read_rollers();
  size_t n = sizeof(SNOOZE_CHOICES) / sizeof(SNOOZE_CHOICES[0]);
  size_t next = 0;
  for (size_t i = 0; i < n; i++) {
    if (SNOOZE_CHOICES[i] > s_edit_snooze) { next = i; break; }   /* past the last one: back to the first */
  }
  s_edit_snooze = SNOOZE_CHOICES[next];
  refresh_alarm_panel();
}

static void save_event_cb(lv_event_t *e) {
  (void)e;
  read_rollers();
  for (size_t i = 0; i < ALARM_COUNT; i++) {
    alarm_config_t current;
    audio_alarm_get(i, &current);
    if (current.enabled == s_edit[i].enabled && current.hour == s_edit[i].hour
        && current.minute == s_edit[i].minute && current.days == s_edit[i].days
        && current.type == s_edit[i].type) {
      continue;   /* unchanged: leave a running snooze of this alarm alone */
    }
    audio_alarm_set(i, &s_edit[i]);
    ESP_LOGI(TAG, "Alarm %u saved: %02u:%02u days 0x%02x %s %s", (unsigned) (i + 1),
             s_edit[i].hour, s_edit[i].minute, s_edit[i].days,
             s_edit[i].enabled ? "ON" : "OFF",
             s_edit[i].type == ALARM_TYPE_RADIO ? "RADIO" : "BEEP");
  }
  if (s_edit_snooze != audio_alarm_get_snooze_minutes()) {
    audio_alarm_set_snooze_minutes(s_edit_snooze);
  }

  if (s_alarm_panel) {
    lv_obj_add_flag(s_alarm_panel, LV_OBJ_FLAG_HIDDEN);
  }
}

static void close_event_cb(lv_event_t *e) {
  (void)e;
  if (s_alarm_panel) {
    lv_obj_add_flag(s_alarm_panel, LV_OBJ_FLAG_HIDDEN);
  }
}

static void stop_event_cb(lv_event_t *e) {
  (void)e;
  audio_alarm_stop();
}

static void snooze_event_cb(lv_event_t *e) {
  (void)e;
  audio_alarm_snooze();
}

static lv_obj_t *make_button(lv_obj_t *parent, int w, int h, lv_event_cb_t cb, void *user_data) {
  lv_obj_t *btn = lv_btn_create(parent);
  lv_obj_set_size(btn, w, h);
  lv_obj_set_style_shadow_width(btn, 0, 0);
  lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, user_data);
  lv_obj_t *label = lv_label_create(btn);
  lv_obj_center(label);
  return btn;
}

static lv_obj_t *create_ring_popup(void) {
  lv_obj_t *scr = lv_scr_act();
  s_ring_popup = lv_obj_create(scr);
  lv_obj_set_size(s_ring_popup, 440, 260);
  lv_obj_center(s_ring_popup);
  lv_obj_set_style_bg_color(s_ring_popup, lv_color_hex(0x1a1a2e), 0);
  lv_obj_set_style_radius(s_ring_popup, 24, 0);
  lv_obj_set_style_border_width(s_ring_popup, 2, 0);
  lv_obj_set_style_border_color(s_ring_popup, lv_color_hex(0xff6b6b), 0);
  lv_obj_add_flag(s_ring_popup, LV_OBJ_FLAG_HIDDEN);

  s_ring_title = lv_label_create(s_ring_popup);
  lv_label_set_text(s_ring_title, tr("Alarm!"));
  lv_obj_align(s_ring_title, LV_ALIGN_TOP_MID, 0, 30);
  lv_obj_set_style_text_color(s_ring_title, lv_color_white(), 0);
  lv_obj_set_style_text_font(s_ring_title, &lv_font_montserrat_24, 0);

  s_ring_sub = lv_label_create(s_ring_popup);
  lv_label_set_text(s_ring_sub, tr("Time to wake up"));
  lv_obj_align(s_ring_sub, LV_ALIGN_TOP_MID, 0, 75);
  lv_obj_set_style_text_color(s_ring_sub, lv_color_hex(0xaaaaaa), 0);

  lv_obj_t *stop_btn = make_button(s_ring_popup, 170, 50, stop_event_cb, NULL);
  lv_obj_align(stop_btn, LV_ALIGN_BOTTOM_LEFT, 25, -30);
  lv_obj_set_style_bg_color(stop_btn, lv_color_hex(0x4caf50), 0);
  set_btn_text(stop_btn, tr("Stop"));

  lv_obj_t *snooze_btn = make_button(s_ring_popup, 170, 50, snooze_event_cb, NULL);
  lv_obj_align(snooze_btn, LV_ALIGN_BOTTOM_RIGHT, -25, -30);
  lv_obj_set_style_bg_color(snooze_btn, lv_color_hex(0xff9800), 0);
  s_ring_snooze_label = lv_obj_get_child(snooze_btn, 0);

  return s_ring_popup;
}

lv_obj_t *create_alarm_panel(lv_obj_t *parent) {
  for (size_t i = 0; i < ALARM_COUNT; i++) audio_alarm_get(i, &s_edit[i]);
  s_edit_snooze = audio_alarm_get_snooze_minutes();
  s_sel = 0;

  s_alarm_panel = lv_obj_create(parent);
  lv_obj_set_size(s_alarm_panel, PANEL_W, PANEL_H);
  lv_obj_center(s_alarm_panel);
  lv_obj_set_style_bg_color(s_alarm_panel, lv_color_hex(0x1a1a2e), 0);
  lv_obj_set_style_radius(s_alarm_panel, 20, 0);
  lv_obj_remove_flag(s_alarm_panel, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(s_alarm_panel, LV_OBJ_FLAG_HIDDEN);

  lv_obj_t *title = lv_label_create(s_alarm_panel);
  lv_label_set_text(title, tr("Alarm Settings"));
  lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 4);
  lv_obj_set_style_text_color(title, lv_color_white(), 0);
  lv_obj_set_style_text_font(title, &lv_font_montserrat_24, 0);

  /* Alarm 1..ALARM_COUNT */
  for (size_t i = 0; i < ALARM_COUNT; i++) {
    char num[4];
    snprintf(num, sizeof(num), "%u", (unsigned) (i + 1));
    s_select_btns[i] = make_button(s_alarm_panel, 64, 44, select_event_cb, (void *) (uintptr_t) i);
    lv_obj_align(s_select_btns[i], LV_ALIGN_TOP_MID, ((int) i * 2 - (ALARM_COUNT - 1)) * 38, 44);
    set_btn_text(s_select_btns[i], num);
  }

  s_hour_roller = lv_roller_create(s_alarm_panel);
  char hours[24 * 4];
  char *p = hours;
  for (int i = 0; i < 24; i++) {
    p += sprintf(p, "%02d\n", i);
  }
  *(p - 1) = '\0';
  lv_roller_set_options(s_hour_roller, hours, LV_ROLLER_MODE_INFINITE);
  lv_roller_set_visible_row_count(s_hour_roller, 3);
  lv_obj_set_width(s_hour_roller, 80);
  lv_obj_align(s_hour_roller, LV_ALIGN_CENTER, -60, -40);

  s_minute_roller = lv_roller_create(s_alarm_panel);
  char minutes[60 * 4];
  p = minutes;
  for (int i = 0; i < 60; i++) {
    p += sprintf(p, "%02d\n", i);
  }
  *(p - 1) = '\0';
  lv_roller_set_options(s_minute_roller, minutes, LV_ROLLER_MODE_INFINITE);
  lv_roller_set_visible_row_count(s_minute_roller, 3);
  lv_obj_set_width(s_minute_roller, 80);
  lv_obj_align(s_minute_roller, LV_ALIGN_CENTER, 60, -40);

  lv_obj_t *colon = lv_label_create(s_alarm_panel);
  lv_label_set_text(colon, ":");
  lv_obj_align(colon, LV_ALIGN_CENTER, 0, -40);
  lv_obj_set_style_text_color(colon, lv_color_white(), 0);
  lv_obj_set_style_text_font(colon, &lv_font_montserrat_24, 0);

  /* Days, Monday first. None selected = once. */
  for (int d = 0; d < 7; d++) {
    s_day_btns[d] = make_button(s_alarm_panel, 62, 40, day_event_cb, (void *) (intptr_t) d);
    lv_obj_align(s_day_btns[d], LV_ALIGN_CENTER, (d - 3) * 68, 62);
    set_btn_text(s_day_btns[d], day_short(d));
  }
  s_days_hint = lv_label_create(s_alarm_panel);
  lv_obj_set_style_text_color(s_days_hint, lv_color_hex(0xaaaaaa), 0);
  lv_obj_align(s_days_hint, LV_ALIGN_CENTER, 0, 98);

  s_enable_btn = make_button(s_alarm_panel, 160, 45, enable_event_cb, NULL);
  lv_obj_align(s_enable_btn, LV_ALIGN_BOTTOM_LEFT, 0, -62);
  s_type_btn = make_button(s_alarm_panel, 160, 45, type_event_cb, NULL);
  lv_obj_align(s_type_btn, LV_ALIGN_BOTTOM_MID, 0, -62);
  s_snooze_btn = make_button(s_alarm_panel, 160, 45, snooze_len_event_cb, NULL);
  lv_obj_align(s_snooze_btn, LV_ALIGN_BOTTOM_RIGHT, 0, -62);
  lv_obj_set_style_bg_color(s_type_btn, col_off(), 0);
  lv_obj_set_style_bg_color(s_snooze_btn, col_off(), 0);

  lv_obj_t *save_btn = make_button(s_alarm_panel, 140, 44, save_event_cb, NULL);
  lv_obj_align(save_btn, LV_ALIGN_BOTTOM_MID, -80, -4);
  set_btn_text(save_btn, tr("Save"));

  lv_obj_t *close_btn = make_button(s_alarm_panel, 140, 44, close_event_cb, NULL);
  lv_obj_align(close_btn, LV_ALIGN_BOTTOM_MID, 80, -4);
  set_btn_text(close_btn, tr("Close"));

  refresh_alarm_panel();
  create_ring_popup();

  return s_alarm_panel;
}

void show_alarm_panel(void) {
  if (s_alarm_panel) {
    for (size_t i = 0; i < ALARM_COUNT; i++) audio_alarm_get(i, &s_edit[i]);
    s_edit_snooze = audio_alarm_get_snooze_minutes();
    refresh_alarm_panel();
    lv_obj_clear_flag(s_alarm_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_alarm_panel);
  }
}

void show_alarm_ring_popup(void) {
  if (s_ring_popup) {
    char text[48];
    const int index = audio_alarm_ringing_index();
    alarm_config_t alarm;
    if (index >= 0 && audio_alarm_get((size_t) index, &alarm) == ESP_OK) {
      snprintf(text, sizeof(text), tr("Alarm %d - %02u:%02u"), index + 1, alarm.hour, alarm.minute);
      lv_label_set_text(s_ring_sub, text);
    } else {
      lv_label_set_text(s_ring_sub, tr("Time to wake up"));
    }
    snprintf(text, sizeof(text), tr("Snooze %u min"), (unsigned) audio_alarm_get_snooze_minutes());
    if (s_ring_snooze_label) lv_label_set_text(s_ring_snooze_label, text);
    lv_obj_clear_flag(s_ring_popup, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_ring_popup);
  }
}

void hide_alarm_ring_popup(void) {
  if (s_ring_popup) {
    lv_obj_add_flag(s_ring_popup, LV_OBJ_FLAG_HIDDEN);
  }
}

/* ---- Volume arc on the left side of the digital face's blue ring ----------
 * Geometry measured from the pixels of assets/digital_stage_day.c (circle fit
 * over the ring): centre (399.5, 401.5) on the 800x800 stage image, radius 358.
 * The stage image is centred on the screen, so the arc is centred too, with a
 * 1 px nudge down. (The -18 "trim" in tools/render_screen_stage_svg.py is not
 * what the baked image shows; using it put the arc 18 px too high.)
 * LVGL draws an arc stroke inward from size/2, so for a stroke of width W
 * the centre line is at size/2 - W/2. Track and indicator use the same W so
 * both lie on the ring.
 * LVGL arc angles run clockwise from 3 o'clock, so 150..210 degrees is the
 * left side; value 0 is at the bottom end and 100 at the top end. */
#define VOL_RING_RADIUS   358
#define VOL_ARC_WIDTH     6
#define VOL_STAGE_TRIM_Y  1
#define VOL_ANGLE_START   150
#define VOL_ANGLE_END     210

static void volume_arc_event_cb(lv_event_t *e) {
  lv_obj_t *arc = lv_event_get_target_obj(e);
  lv_event_code_t code = lv_event_get_code(e);
  uint8_t vol = (uint8_t)lv_arc_get_value(arc);

  if (code == LV_EVENT_VALUE_CHANGED) {
    audio_alarm_set_volume(vol, false);          // live, no flash writes while dragging
  } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
    audio_alarm_set_volume(vol, true);           // save once, on release
    audio_alarm_preview_volume();
  }
}

void volume_arc_set_night(lv_obj_t *arc, bool night) {
  if (arc == NULL) return;
  /* Same hues as the digital ring in tools/render_screen_stage_svg.py;
   * night is blue-free amber. */
  const lv_color_t track = night ? lv_color_hex(0xa53200) : lv_color_hex(0x59beff);
  const lv_color_t fill  = night ? lv_color_hex(0xc83c00) : lv_color_hex(0x8fd4ff);
  lv_obj_set_style_arc_color(arc, track, LV_PART_MAIN);
  lv_obj_set_style_arc_opa(arc, night ? LV_OPA_40 : LV_OPA_50, LV_PART_MAIN);
  lv_obj_set_style_arc_color(arc, fill, LV_PART_INDICATOR);
  lv_obj_set_style_bg_color(arc, night ? lv_color_hex(0xe04300) : lv_color_hex(0xd8f0ff), LV_PART_KNOB);
}

lv_obj_t *create_volume_arc(lv_obj_t *parent) {
  lv_obj_t *arc = lv_arc_create(parent);
  const int32_t size = 2 * (VOL_RING_RADIUS + VOL_ARC_WIDTH / 2);
  lv_obj_set_size(arc, size, size);
  lv_obj_align(arc, LV_ALIGN_CENTER, 0, VOL_STAGE_TRIM_Y);

  lv_arc_set_bg_angles(arc, VOL_ANGLE_START, VOL_ANGLE_END);
  lv_arc_set_range(arc, 0, 100);
  lv_arc_set_value(arc, audio_alarm_get_volume());

  lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(arc, 0, 0);
  lv_obj_set_style_pad_all(arc, 0, 0);

  /* The track lies exactly on the baked ring (digital face: r = 358) and uses
   * its colour, so the arc reads as a brighter stretch of that ring rather than
   * a separate widget. On the other tabs the same arc shows as a thin ring
   * segment on the left edge. Colours are set by volume_arc_set_night(). */
  lv_obj_set_style_arc_width(arc, VOL_ARC_WIDTH, LV_PART_MAIN);
  lv_obj_set_style_arc_rounded(arc, true, LV_PART_MAIN);
  lv_obj_set_style_arc_width(arc, VOL_ARC_WIDTH, LV_PART_INDICATOR);
  lv_obj_set_style_arc_opa(arc, LV_OPA_COVER, LV_PART_INDICATOR);
  lv_obj_set_style_arc_rounded(arc, true, LV_PART_INDICATOR);
  lv_obj_set_style_bg_opa(arc, LV_OPA_COVER, LV_PART_KNOB);
  lv_obj_set_style_pad_all(arc, 4, LV_PART_KNOB);
  volume_arc_set_night(arc, false);

  /* Only the arc itself should take touches, not the whole 730 px square;
   * and a drag on it must not turn into a page swipe. */
  lv_obj_add_flag(arc, LV_OBJ_FLAG_ADV_HITTEST);
  lv_obj_remove_flag(arc, LV_OBJ_FLAG_GESTURE_BUBBLE);
  lv_obj_set_ext_click_area(arc, 28);   /* thin arc: generous touch margin */

  lv_obj_add_event_cb(arc, volume_arc_event_cb, LV_EVENT_VALUE_CHANGED, NULL);
  lv_obj_add_event_cb(arc, volume_arc_event_cb, LV_EVENT_RELEASED, NULL);
  lv_obj_add_event_cb(arc, volume_arc_event_cb, LV_EVENT_PRESS_LOST, NULL);

  return arc;
}
