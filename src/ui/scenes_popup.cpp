#include "ui/scenes_popup.h"

#include <Arduino.h>
#include <lvgl.h>

#include <vector>

#include "config.h"
#include "model/scenes.h"
#include "model/settings.h"
#include "ui/theme.h"
#include "ui/ui.h"
#include "util/i18n.h"

namespace scenes_ui {

using namespace theme;

static constexpr int CARD_W = 660, PAD = 24, GAP = 12, HEAD_H = 58;
static constexpr int BTN_W = (CARD_W - 2 * PAD - GAP) / 2, BTN_H = 76;
static constexpr int ROWS = 4;  // toliko redova staje bez pomeranja (8 scena); ostale se vide prevlačenjem
static constexpr uint32_t AUTO_CLOSE_MS = 30000;

static lv_obj_t *s_scrim, *s_card, *s_list, *s_empty;
static lv_obj_t* s_openedOn = nullptr;  // ekran ispod; ako se promeni, prozorče se zatvara
static std::vector<String> s_ids;       // redom kao dugmad
static uint32_t s_seenScenes = 0, s_seenHidden = 0;

static lv_obj_t* label(lv_obj_t* parent, const lv_font_t* font, lv_color_t color, const char* text) {
  lv_obj_t* l = lv_label_create(parent);
  lv_obj_set_style_text_font(l, font, 0);
  lv_obj_set_style_text_color(l, color, 0);
  lv_label_set_text(l, text);
  return l;
}

static void onScene(lv_event_t* e) {
  const size_t i = (size_t)(uintptr_t)lv_event_get_user_data(e);
  if (i >= s_ids.size()) return;
  const String id = s_ids[i];
  close();  // pre pokretanja: poruka i unos PIN-a ostaju na čistom ekranu
  ui::runScene(id);
}

static void sceneButton(const scenes::Scene& sc, size_t index) {
  lv_obj_t* b = lv_obj_create(s_list);
  lv_obj_remove_style_all(b);
  lv_obj_set_size(b, BTN_W, BTN_H);
  lv_obj_set_style_radius(b, 20, 0);
  lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(b, lv_color_hex(0x262E38), 0);
  lv_obj_set_style_bg_color(b, lv_color_hex(0x3A4450), LV_STATE_PRESSED);
  lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_event_cb(b, onScene, LV_EVENT_CLICKED, (void*)(uintptr_t)index);

  lv_obj_align(label(b, &lv_font_montserrat_28, C_ON, LV_SYMBOL_PLAY), LV_ALIGN_LEFT_MID, 20, 0);
  const int textX = 60, textW = BTN_W - textX - 14;
  lv_obj_t* name = label(b, F_NAME, C_TEXT, sc.name.c_str());
  lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
  lv_obj_set_size(name, textW, lv_font_get_line_height(F_NAME));
  lv_obj_set_pos(name, textX, 12);
  const size_t n = sc.actions.size();
  const String note = String(n) + (n == 1 ? TR(" uređaj", " device") : TR(" uređaja", " devices"));
  lv_obj_set_pos(label(b, F_SMALL, C_MUTED, note.c_str()), textX, 42);
}

static void rebuild() {
  s_seenScenes = scenes::revision();
  s_seenHidden = settings::hiddenRevision();
  lv_obj_clean(s_list);
  s_ids.clear();
  for (const scenes::Scene& sc : scenes::all()) {
    if (settings::isHidden(scenes::keyFor(sc.id))) continue;
    sceneButton(sc, s_ids.size());
    s_ids.push_back(sc.id);
  }
  const bool empty = s_ids.empty();
  const int rows = LV_CLAMP(1, ((int)s_ids.size() + 1) / 2, ROWS);
  const int listH = empty ? 90 : rows * BTN_H + (rows - 1) * GAP;
  lv_obj_set_height(s_list, listH);
  lv_obj_set_height(s_card, 2 * PAD + HEAD_H + listH);
  if (empty) lv_obj_remove_flag(s_empty, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_add_flag(s_empty, LV_OBJ_FLAG_HIDDEN);
}

void build() {
  s_scrim = lv_obj_create(lv_layer_top());
  lv_obj_remove_style_all(s_scrim);
  lv_obj_set_size(s_scrim, LCD_H_RES, LCD_V_RES);
  lv_obj_set_style_bg_color(s_scrim, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(s_scrim, 150, 0);
  lv_obj_add_flag(s_scrim, LV_OBJ_FLAG_CLICKABLE);  // dodir pored prozorčeta ga zatvara
  lv_obj_remove_flag(s_scrim, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_event_cb(s_scrim, [](lv_event_t* e) {
    if (lv_event_get_target(e) == lv_event_get_current_target(e)) close();
  }, LV_EVENT_CLICKED, nullptr);

  s_card = lv_obj_create(s_scrim);
  lv_obj_remove_style_all(s_card);
  lv_obj_set_width(s_card, CARD_W);
  lv_obj_center(s_card);
  lv_obj_set_style_radius(s_card, 28, 0);
  lv_obj_set_style_bg_opa(s_card, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(s_card, C_CARD, 0);
  lv_obj_set_style_pad_all(s_card, PAD, 0);
  lv_obj_add_flag(s_card, LV_OBJ_FLAG_CLICKABLE);  // dodir na karticu ne zatvara
  lv_obj_remove_flag(s_card, LV_OBJ_FLAG_SCROLLABLE);

  label(s_card, F_TITLE, C_TEXT, TR("Scene", "Scenes"));

  lv_obj_t* x = lv_obj_create(s_card);
  lv_obj_remove_style_all(x);
  lv_obj_set_size(x, 48, 48);
  lv_obj_set_style_radius(x, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_opa(x, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(x, lv_color_hex(0x262E38), 0);
  lv_obj_set_style_bg_color(x, lv_color_hex(0x3A4450), LV_STATE_PRESSED);
  lv_obj_add_flag(x, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_ext_click_area(x, 10);
  lv_obj_align(x, LV_ALIGN_TOP_RIGHT, 6, -8);
  lv_obj_add_event_cb(x, [](lv_event_t*) { close(); }, LV_EVENT_CLICKED, nullptr);
  lv_obj_center(label(x, &lv_font_montserrat_20, C_TEXT, LV_SYMBOL_CLOSE));

  s_list = lv_obj_create(s_card);
  lv_obj_remove_style_all(s_list);
  lv_obj_set_width(s_list, CARD_W - 2 * PAD + 14);  // traka za pomeranje ide u ivicu kartice, ne preko dugmadi
  lv_obj_set_pos(s_list, 0, HEAD_H);
  lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_ROW_WRAP);
  lv_obj_set_style_pad_row(s_list, GAP, 0);
  lv_obj_set_style_pad_column(s_list, GAP, 0);
  lv_obj_set_style_pad_right(s_list, 14, 0);
  lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
  lv_obj_remove_flag(s_list, LV_OBJ_FLAG_SCROLL_ELASTIC);  // ne povlači se preko kraja (prazan red na dnu)
  lv_obj_set_style_width(s_list, 5, LV_PART_SCROLLBAR);
  lv_obj_set_style_radius(s_list, 2, LV_PART_SCROLLBAR);
  lv_obj_set_style_bg_color(s_list, C_MUTED, LV_PART_SCROLLBAR);
  lv_obj_set_style_bg_opa(s_list, LV_OPA_COVER, LV_PART_SCROLLBAR);

  s_empty = label(s_card, F_BODY, C_MUTED,
                  TR("Još nema scena. Napravi ih na telefonu:\nPodešavanja → Web, pa kartica Scene.",
                     "No scenes yet. Create them on your phone:\nSettings → Web, then the Scenes tab."));
  lv_obj_set_pos(s_empty, 0, HEAD_H + 8);

  lv_obj_add_flag(s_scrim, LV_OBJ_FLAG_HIDDEN);
}

void open() {
  rebuild();
  lv_obj_scroll_to_y(s_list, 0, LV_ANIM_OFF);
  s_openedOn = lv_screen_active();
  lv_obj_remove_flag(s_scrim, LV_OBJ_FLAG_HIDDEN);
  lv_obj_move_foreground(s_scrim);
}

void close() {
  if (s_scrim) lv_obj_add_flag(s_scrim, LV_OBJ_FLAG_HIDDEN);
}

bool isOpen() { return s_scrim && !lv_obj_has_flag(s_scrim, LV_OBJ_FLAG_HIDDEN); }

void update() {
  if (!isOpen()) return;
  if (lv_screen_active() != s_openedOn || lv_display_get_inactive_time(nullptr) > AUTO_CLOSE_MS) {
    close();
    return;
  }
  if (scenes::revision() != s_seenScenes || settings::hiddenRevision() != s_seenHidden) rebuild();
}

}  // namespace scenes_ui
