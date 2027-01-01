#include "ui/clock_screen.h"

#include <Arduino.h>
#include <lvgl.h>
#include <time.h>

#include "config.h"
#include "ui/theme.h"
#include "ui/ui.h"
#include "util/i18n.h"

using namespace theme;

namespace clock_ui {

static lv_obj_t *s_scr = nullptr, *s_box, *s_digit[4], *s_date;
static int s_minute = -1;  // prikazani minut (od ponoći); -1 = iscrtaj sve

static bool now(struct tm& t) {
  const time_t v = time(nullptr);
  if (v < 1700000000) return false;
  localtime_r(&v, &t);
  return true;
}

static lv_obj_t* label(lv_font_t* font, lv_color_t color, int x, int w) {
  lv_obj_t* l = lv_label_create(s_box);
  lv_obj_set_style_text_font(l, font, 0);
  lv_obj_set_style_text_color(l, color, 0);
  lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_width(l, w);
  lv_obj_set_x(l, x);
  return l;
}

void build() {
  s_scr = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(s_scr, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
  lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);

  // Svaka cifra ima svoje polje iste širine: "1" je uža, pa bi se inače sat pomerao svakog minuta
  int cell = 0;
  for (char c = '0'; c <= '9'; c++) cell = LV_MAX(cell, lv_font_get_glyph_width(F_CLOCK, c, 0));
  const int colon = lv_font_get_glyph_width(F_CLOCK, ':', 0), line = lv_font_get_line_height(F_CLOCK);
  s_box = lv_obj_create(s_scr);
  lv_obj_remove_style_all(s_box);
  lv_obj_set_size(s_box, 4 * cell + colon, line + lv_font_get_line_height(F_DATE));
  lv_obj_remove_flag(s_box, LV_OBJ_FLAG_SCROLLABLE);
  for (int i = 0; i < 4; i++) s_digit[i] = label(F_CLOCK, C_TEXT, i * cell + (i > 1 ? colon : 0), cell);
  lv_label_set_text_static(label(F_CLOCK, C_TEXT, 2 * cell, colon), ":");
  s_date = label(F_DATE, C_MUTED, 0, 4 * cell + colon);
  lv_obj_set_y(s_date, line);
  lv_obj_center(s_box);
}

static void draw() {
  struct tm t;
  if (!now(t) || t.tm_hour * 60 + t.tm_min == s_minute) return;
  s_minute = t.tm_hour * 60 + t.tm_min;
  const int d[4] = {t.tm_hour / 10, t.tm_hour % 10, t.tm_min / 10, t.tm_min % 10};
  for (int i = 0; i < 4; i++) {
    const char text[2] = {(char)('0' + d[i]), 0};
    if (strcmp(lv_label_get_text(s_digit[i]), text)) lv_label_set_text(s_digit[i], text);
  }
  const String date = i18n::longDate(t);
  if (strcmp(lv_label_get_text(s_date), date.c_str())) lv_label_set_text(s_date, date.c_str());
  // Ista slika danima ostavlja trag na LCD-u: svakog minuta se sve malo pomeri
  static constexpr int8_t SHIFT[][2] = {{0, 0}, {6, 3}, {10, -4}, {4, -9}, {-4, -7}, {-10, -2}, {-7, 6}, {2, 9}};
  const auto& s = SHIFT[s_minute % 8];
  lv_obj_align(s_box, LV_ALIGN_CENTER, s[0], s[1]);
}

void show() {
  if (lv_screen_active() == s_scr) return;
  s_minute = -1;
  draw();
  lv_screen_load(s_scr);
}

void hide() {
  if (s_scr && lv_screen_active() == s_scr) lv_screen_load(ui::mainScreen());
}

bool ready() {
  struct tm t;
  return now(t);
}

bool night() {
  struct tm t;
  return now(t) && (t.tm_hour >= CLOCK_NIGHT_FROM || t.tm_hour < CLOCK_NIGHT_TO);
}

void update() {
  if (lv_screen_active() == s_scr) draw();
}

}  // namespace clock_ui
