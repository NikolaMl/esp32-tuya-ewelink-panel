#include "ui/camera_view.h"

#include <lvgl.h>

#include <algorithm>
#include <vector>

#include "config.h"
#include "model/cameras.h"
#include "model/settings.h"
#include "net/camera_stream.h"
#include "ui/home_screen.h"
#include "ui/theme.h"
#include "ui/ui.h"
#include "util/i18n.h"

namespace camera_ui {

using namespace theme;

static constexpr uint32_t BAR_HIDE_MS = 5000;

// LVGL slika čiji su pikseli kadar dekodera. Dva opisa naizmenično, da LVGL primeti novu sliku.
struct Picture {
  lv_obj_t* img = nullptr;
  lv_image_dsc_t dsc[2] = {};
  int cur = 0;
  void create(lv_obj_t* parent);
  void show(const uint8_t* px, int w, int h);
  void drop();  // kadar više ne važi: obavezno pre camera::start()/stop()
};

// Jedna kamera preko celog ekrana
static lv_obj_t *s_scr, *s_msg, *s_bar, *s_name, *s_info, *s_hdBtn, *s_hdText, *s_prev, *s_next;
static Picture s_pic;
static lv_obj_t* s_back = nullptr;  // ekran na koji se vraća
static String s_id;
static bool s_open = false, s_hd = true;
static uint32_t s_lastInfo = 0, s_seenCams = 0, s_barAt = 0;

// Sve kamere odjednom
struct Tile {
  Picture pic;
  lv_obj_t *msg, *name;
  String id;
};
static constexpr int GAP = 4;  // crna linija između slika
static lv_obj_t *s_all, *s_grid, *s_dots;
static std::vector<Tile> s_tiles;
static int s_tileW = 0, s_tileH = 0;
static bool s_allOpen = false, s_allRunning = false;
static uint32_t s_allSeenCams = 0, s_allSeenHidden = 0, s_allInfo = 0;

static void setText(lv_obj_t* l, const char* t) {
  if (strcmp(lv_label_get_text(l), t) != 0) lv_label_set_text(l, t);
}
static void setVisible(lv_obj_t* o, bool v) {
  if (v == !lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return;
  if (v) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

static std::vector<cameras::Camera> visible() {
  std::vector<cameras::Camera> v = cameras::all();
  v.erase(std::remove_if(v.begin(), v.end(),
                         [](const cameras::Camera& c) { return settings::isHidden(cameras::keyFor(c.id)); }),
          v.end());
  return v;
}

static void showBar(bool on) {
  setVisible(s_bar, on);
  const bool many = on && visible().size() > 1;
  setVisible(s_prev, many);
  setVisible(s_next, many);
  s_barAt = millis();
}

void Picture::create(lv_obj_t* parent) {
  img = lv_image_create(parent);
  lv_obj_set_pos(img, 0, 0);
  lv_obj_remove_flag(img, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_flag(img, LV_OBJ_FLAG_HIDDEN);
}

void Picture::show(const uint8_t* px, int w, int h) {
  cur ^= 1;
  lv_image_dsc_t& d = dsc[cur];
  memset(&d, 0, sizeof(d));
  d.header.magic = LV_IMAGE_HEADER_MAGIC;
  d.header.cf = LV_COLOR_FORMAT_RGB565;
  d.header.w = w;
  d.header.h = h;
  d.header.stride = w * 2;
  d.data_size = w * h * 2;
  d.data = px;
  lv_image_cache_drop(&d);
  lv_image_set_src(img, &d);
  setVisible(img, true);
}

void Picture::drop() {
  setVisible(img, false);
  lv_image_set_src(img, nullptr);
  for (lv_image_dsc_t& d : dsc) {
    lv_image_cache_drop(&d);
    d.data = nullptr;
  }
}

static bool play(const cameras::Camera& c) {
  s_pic.drop();
  s_id = c.id;
  setText(s_name, c.name.c_str());
  setText(s_info, "");
  setText(s_msg, TR("Povezujem kameru…", "Connecting to the camera…"));
  setVisible(s_msg, true);
  setText(s_hdText, s_hd ? "HD" : "SD");
  showBar(true);
  return camera::start({c}, LCD_H_RES, LCD_V_RES, s_hd);
}

static void step(int d) {
  const std::vector<cameras::Camera> v = visible();
  if (v.size() < 2) return;
  size_t i = 0;
  while (i < v.size() && v[i].id != s_id) i++;
  play(v[(i + v.size() + d) % v.size()]);
}

static lv_obj_t* label(lv_obj_t* parent, const lv_font_t* font, lv_color_t color) {
  lv_obj_t* l = lv_label_create(parent);
  lv_obj_set_style_text_font(l, font, 0);
  lv_obj_set_style_text_color(l, color, 0);
  lv_label_set_text(l, "");
  return l;
}

static lv_obj_t* roundButton(lv_obj_t* parent, const char* symbol, lv_event_cb_t cb) {
  lv_obj_t* b = lv_obj_create(parent);
  lv_obj_remove_style_all(b);
  lv_obj_set_size(b, 54, 54);
  lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_color(b, lv_color_hex(0x262E38), 0);
  lv_obj_set_style_bg_color(b, lv_color_hex(0x3A4450), LV_STATE_PRESSED);
  lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
  lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_ext_click_area(b, 12);
  lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, nullptr);
  lv_obj_t* l = label(b, &lv_font_montserrat_24, C_TEXT);
  lv_label_set_text(l, symbol);
  lv_obj_center(l);
  return b;
}

static void buildAll();

void build() {
  buildAll();
  s_scr = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(s_scr, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
  lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_event_cb(s_scr, [](lv_event_t*) { showBar(lv_obj_has_flag(s_bar, LV_OBJ_FLAG_HIDDEN)); }, LV_EVENT_CLICKED, nullptr);
  lv_obj_add_event_cb(s_scr, [](lv_event_t*) {
    const lv_dir_t d = lv_indev_get_gesture_dir(lv_indev_active());
    if (d != LV_DIR_LEFT && d != LV_DIR_RIGHT) return;
    lv_indev_wait_release(lv_indev_active());
    step(d == LV_DIR_LEFT ? 1 : -1);
  }, LV_EVENT_GESTURE, nullptr);

  s_pic.create(s_scr);

  s_msg = label(s_scr, F_NAME, C_TEXT);
  lv_obj_set_width(s_msg, LCD_H_RES - 160);
  lv_label_set_long_mode(s_msg, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_text_align(s_msg, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_style_bg_color(s_msg, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(s_msg, LV_OPA_COVER, 0);
  lv_obj_set_style_pad_all(s_msg, 12, 0);
  lv_obj_center(s_msg);

  // Traka: neprovidna, da se pri svakoj novoj slici ne meša sa njom (manje posla za PSRAM)
  s_bar = lv_obj_create(s_scr);
  lv_obj_remove_style_all(s_bar);
  lv_obj_set_size(s_bar, LCD_H_RES, 66);
  lv_obj_set_style_bg_color(s_bar, C_BG, 0);
  lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, 0);
  lv_obj_remove_flag(s_bar, LV_OBJ_FLAG_SCROLLABLE);
  s_name = label(s_bar, F_NAME, C_TEXT);
  lv_obj_set_width(s_name, 360);
  lv_label_set_long_mode(s_name, LV_LABEL_LONG_DOT);
  lv_obj_align(s_name, LV_ALIGN_LEFT_MID, 24, 0);
  s_info = label(s_bar, F_SMALL, C_MUTED);
  lv_obj_align(s_info, LV_ALIGN_RIGHT_MID, -176, 0);
  // HD = oštra slika glavnog toka (oko 1 u sekundi), SD = pomoćni tok: slabija slika, ali češće
  s_hdBtn = roundButton(s_bar, "HD", [](lv_event_t*) {
    s_hd = !s_hd;
    cameras::Camera c;
    if (cameras::find(s_id, c)) play(c);
  });
  lv_obj_set_width(s_hdBtn, 72);
  s_hdText = lv_obj_get_child(s_hdBtn, 0);
  lv_obj_set_style_text_font(s_hdText, F_NAME, 0);
  lv_obj_align(s_hdBtn, LV_ALIGN_RIGHT_MID, -86, 0);
  lv_obj_align(roundButton(s_bar, LV_SYMBOL_CLOSE, [](lv_event_t*) { close(); }), LV_ALIGN_RIGHT_MID, -16, 0);

  s_prev = roundButton(s_scr, LV_SYMBOL_LEFT, [](lv_event_t*) { step(-1); });
  lv_obj_align(s_prev, LV_ALIGN_BOTTOM_LEFT, 16, -16);
  s_next = roundButton(s_scr, LV_SYMBOL_RIGHT, [](lv_event_t*) { step(1); });
  lv_obj_align(s_next, LV_ALIGN_BOTTOM_RIGHT, -16, -16);
}

// ---------------------------------------------------------------- sve kamere (levo od početnog ekrana)

static void stopAll() {
  for (Tile& t : s_tiles) t.pic.drop();
  if (s_allRunning) camera::stop();
  s_allRunning = false;
}

// 1 kamera: ceo ekran, 2-4: dve kolone, 5-8: tri kolone
static void layoutAll(const std::vector<cameras::Camera>& cams) {
  s_tiles.clear();
  lv_obj_clean(s_grid);
  const int n = cams.size(), cols = n < 2 ? 1 : n <= 4 ? 2 : 3, rows = (n + cols - 1) / cols;
  s_tileW = (LCD_H_RES - GAP * (cols - 1)) / cols;
  s_tileH = (LCD_V_RES - GAP * (rows - 1)) / rows;
  s_tiles.resize(n);
  for (int i = 0; i < n; i++) {
    Tile& t = s_tiles[i];
    t.id = cams[i].id;
    lv_obj_t* o = lv_obj_create(s_grid);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, s_tileW, s_tileH);
    lv_obj_set_pos(o, (i % cols) * (s_tileW + GAP), (i / cols) * (s_tileH + GAP));
    lv_obj_set_style_bg_color(o, lv_color_hex(0x11161C), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(o, [](lv_event_t* e) {
      const size_t k = (size_t)lv_event_get_user_data(e);
      if (k < s_tiles.size()) open(String(s_tiles[k].id));
    }, LV_EVENT_CLICKED, (void*)(size_t)i);
    t.pic.create(o);
    t.msg = label(o, F_SMALL, C_MUTED);
    lv_obj_set_width(t.msg, s_tileW - 40);
    lv_label_set_long_mode(t.msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(t.msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(t.msg);
    t.name = label(o, F_SMALL, C_TEXT);
    lv_label_set_text(t.name, cams[i].name.c_str());
    lv_obj_set_style_max_width(t.name, s_tileW - 16, 0);
    lv_obj_set_style_bg_color(t.name, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(t.name, LV_OPA_COVER, 0);  // neprovidno: bez mešanja pri svakoj novoj slici
    lv_obj_set_style_radius(t.name, 8, 0);
    lv_obj_set_style_pad_hor(t.name, 8, 0);
    lv_obj_set_style_pad_ver(t.name, 2, 0);
    lv_obj_set_pos(t.name, 8, 8);
  }
}

static bool startAll() {
  const std::vector<cameras::Camera> cams = visible();
  stopAll();
  s_allSeenCams = cameras::revision();
  s_allSeenHidden = settings::hiddenRevision();
  if (cams.empty()) return false;
  layoutAll(cams);
  for (Tile& t : s_tiles) setText(t.msg, TR("Povezujem…", "Connecting…"));
  s_allInfo = millis();
  s_allRunning = camera::start(cams, s_tileW, s_tileH, false);
  return s_allRunning;
}

static void buildAll() {
  s_all = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(s_all, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(s_all, LV_OPA_COVER, 0);
  lv_obj_remove_flag(s_all, LV_OBJ_FLAG_SCROLLABLE);
  s_grid = lv_obj_create(s_all);
  lv_obj_remove_style_all(s_grid);
  lv_obj_set_size(s_grid, LCD_H_RES, LCD_V_RES);
  lv_obj_remove_flag(s_grid, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_remove_flag(s_grid, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(s_all, [](lv_event_t*) {  // početni ekran je desno
    if (lv_indev_get_gesture_dir(lv_indev_active()) != LV_DIR_LEFT) return;
    lv_indev_wait_release(lv_indev_active());
    closeAll();
  }, LV_EVENT_GESTURE, nullptr);
  s_dots = home_ui::makeDots(s_all);
  lv_obj_align(roundButton(s_all, LV_SYMBOL_RIGHT, [](lv_event_t*) { closeAll(); }), LV_ALIGN_BOTTOM_RIGHT, -16, -16);
}

static void updateAll() {
  if (!s_allOpen || s_open) return;  // preko je otvorena jedna kamera
  if (lv_screen_active() != s_all) {  // npr. alarm je preuzeo ekran
    stopAll();
    s_allOpen = false;
    return;
  }
  if (lv_display_get_inactive_time(nullptr) > CAMERA_CLOSE_AFTER_MS) {
    closeAll();
    return;
  }
  if (!s_allRunning || cameras::revision() != s_allSeenCams || settings::hiddenRevision() != s_allSeenHidden) {
    if (!startAll()) {
      const bool none = s_tiles.empty() || !available();
      closeAll();
      if (!none) ui::showToast(TR("Nema dovoljno memorije za kamere", "Not enough memory for the cameras"));
      return;
    }
  }
  for (size_t i = 0; i < s_tiles.size(); i++)
    if (const uint8_t* px = camera::takeFrame(i)) {
      s_tiles[i].pic.show(px, s_tileW, s_tileH);
      setVisible(s_tiles[i].msg, false);
    }
  if (millis() - s_allInfo < 500) return;
  s_allInfo = millis();
  for (size_t i = 0; i < s_tiles.size(); i++) {
    const camera::Status st = camera::status(i);
    if (st.state != camera::State::Error) continue;
    setText(s_tiles[i].msg, st.error.c_str());
    setVisible(s_tiles[i].pic.img, false);  // bez zamrznute slike koja izgleda kao da je uživo
    setVisible(s_tiles[i].msg, true);
  }
}

bool available() { return !visible().empty(); }

void openAll() {
  if (s_allOpen || s_open || !available()) return;
  s_allOpen = true;  // slike pokreće updateAll()
  home_ui::drawDots(s_dots, home_ui::CAMERAS_PAGE);
  lv_screen_load(s_all);
}

// ---------------------------------------------------------------- jedna kamera preko celog ekrana

void open(const String& id) {
  cameras::Camera c;
  if (!cameras::find(id, c) || settings::isHidden(cameras::keyFor(id))) return;
  if (!s_open) {
    s_back = lv_screen_active();
    lv_screen_load(s_scr);
  }
  stopAll();
  s_open = true;
  s_hd = true;
  s_seenCams = cameras::revision();
  if (!play(c)) {
    close();
    ui::showToast(TR("Nema dovoljno memorije za kameru", "Not enough memory for the camera"));
  }
}

static void shut() {
  s_pic.drop();
  camera::stop();
  s_open = false;
  s_id = "";
}

void close() {
  if (!s_open) return;
  const bool shown = lv_screen_active() == s_scr;
  shut();
  if (!shown) s_allOpen = false;
  else lv_screen_load(s_back ? s_back : ui::mainScreen());
}

void closeAll() {
  if (!s_open && !s_allOpen) return;
  const lv_obj_t* active = lv_screen_active();
  const bool shown = active == s_scr || active == s_all;
  if (s_open) shut();
  stopAll();
  s_allOpen = false;
  if (shown) lv_screen_load(ui::mainScreen());
}

bool wantsAwake() { return s_open || s_allOpen; }

void update() {
  updateAll();
  if (!s_open) return;
  if (lv_screen_active() != s_scr) {  // npr. alarm je preuzeo ekran
    shut();
    s_allOpen = false;
    return;
  }
  if (lv_display_get_inactive_time(nullptr) > CAMERA_CLOSE_AFTER_MS) {
    if (s_allOpen) closeAll();
    else close();
    return;
  }
  if (cameras::revision() != s_seenCams) {  // izmena sa telefona: ponovo se poveži sa novim podacima
    s_seenCams = cameras::revision();
    cameras::Camera c;
    if (!cameras::find(s_id, c)) {
      close();
      return;
    }
    play(c);
  }
  if (const uint8_t* px = camera::takeFrame()) {
    s_pic.show(px, LCD_H_RES, LCD_V_RES);
    setVisible(s_msg, false);
  }
  const uint32_t now = millis();
  if (now - s_lastInfo >= 1000) {
    s_lastInfo = now;
    const camera::Status st = camera::status();
    setVisible(s_hdBtn, !st.oneQuality);
    if (st.state == camera::State::Error) {
      setText(s_msg, st.error.c_str());
      setVisible(s_msg, true);
      setText(s_info, "");
    } else if (st.state == camera::State::Playing && st.fps > 0) {
      String f = String(st.fps, 1);
      f.replace('.', i18n::decimalSep());
      f = String(st.w) + "×" + st.h + " · " + f + TR(" sl/s", " fps");
      if (!lv_obj_has_flag(s_bar, LV_OBJ_FLAG_HIDDEN)) setText(s_info, f.c_str());
    }
    // Traka se sklanja sama kad slika radi
    if (st.state == camera::State::Playing && now - s_barAt > BAR_HIDE_MS && !lv_obj_has_flag(s_bar, LV_OBJ_FLAG_HIDDEN))
      showBar(false);
  }
}

}  // namespace camera_ui
