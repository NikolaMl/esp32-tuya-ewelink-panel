#include "board/display.h"

#include <Arduino.h>
#include <esp_attr.h>
#include <esp_cache.h>
#include <esp_cpu.h>
#include <esp_heap_caps.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_rgb.h>
#include <esp_private/gdma.h>
#include <freertos/semphr.h>
#include <hal/dma_types.h>
#include <hal/gdma_ll.h>
#include <string.h>

#include "config.h"

namespace display {

static esp_lcd_panel_handle_t s_panel = nullptr;
static SemaphoreHandle_t s_frame = nullptr;  // početak slanja novog kadra
static lv_display_t* s_disp = nullptr;
static const uint8_t* s_shown = nullptr;

// ---------------------------------------------------------------- slanje slike na ekran
// Slika (framebuffer) je u PSRAM-u. Ekran je čita preko dva mala bafera u internom RAM-u: dok se jedan
// šalje, drugi se puni sledećim redovima ("komad" = LCD_BOUNCE_LINES redova). Punjenje radimo mi, a ne
// drajver, iz dva razloga (oba su pravila vodoravne crtice na ekranu):
//  1. Drajver (ESP-IDF 5.5.5) puni procesorom. Kad mreža i kamere opterete PSRAM, to kasni i kad komad
//     treba 0,6 ms. Ovde kopira GDMA: brže je, ne troši procesor i ne izbacuje druge podatke iz keša.
//  2. Ako se jedan prekid propusti, drajver pobrka koji je bafer na redu i puni onaj koji se baš šalje,
//     i to u svakom kadru dok se ne propusti još jedan (esp-idf #19070). Zato bafer biramo sami, po rednom
//     broju komada, a propušten prekid prepoznajemo po vremenu.
static constexpr uint32_t CHUNKS = LCD_V_RES / LCD_BOUNCE_LINES;
static constexpr size_t CHUNK_BYTES = LCD_H_RES * LCD_BOUNCE_LINES * 2, FB_BYTES = LCD_H_RES * LCD_V_RES * 2;
static constexpr int NODES = 4;  // jedan DMA opis nosi najviše 4095 B
static constexpr size_t NODE_BYTES = CHUNK_BYTES / NODES;
static_assert(LCD_V_RES % LCD_BOUNCE_LINES == 0 && CHUNKS % 2 == 0, "ceo, paran broj komada u kadru");
static_assert(NODE_BYTES <= 4092 && NODE_BYTES % 32 == 0 && NODE_BYTES * NODES == CHUNK_BYTES, "DMA opisi");

static uint8_t* s_fb[2];
static uint8_t* volatile s_next = nullptr;  // kadar koji ide od sledećeg početka
static uint8_t* volatile s_cur = nullptr;   // kadar koji se šalje
static uint8_t* s_bounce[2];                // baferi drajvera: komad k uvek ide u s_bounce[k % 2]
static uint32_t s_period = 0;               // trajanje slanja jednog komada, u taktovima procesora
static uint32_t s_base = 0;                 // vreme prekida za komad 0 kad ništa ne kasni
static uint32_t s_skip = 0;                 // propušteno prekida u ovom kadru

static DRAM_ATTR dma_descriptor_t s_txDesc[2][NODES], s_rxDesc[2][NODES];
static gdma_channel_handle_t s_tx = nullptr, s_rx = nullptr;
static int s_dmaCh = 0;
static volatile bool s_dma = false;  // false = kopira procesor (pri pokretanju i gašenju)
static bool s_dmaStarted = false;

static volatile RefillStats s_stats;

static uint32_t chunkCycles(uint32_t pclk) {
  constexpr uint32_t LINE = LCD_H_RES + LCD_HSYNC_PULSE + LCD_HSYNC_BACK + LCD_HSYNC_FRONT;
  return (uint32_t)((uint64_t)getCpuFrequencyMhz() * 1000000ull * LINE * LCD_BOUNCE_LINES / pclk);
}

static inline bool IRAM_ATTR dmaDone() {
  return gdma_ll_rx_get_interrupt_status(&GDMA, s_dmaCh, true) & GDMA_LL_EVENT_RX_SUC_EOF;
}

static void IRAM_ATTR dmaCopy(int b, const uint8_t* src) {
  if (s_dmaStarted && !dmaDone()) {  // prethodni komad još nije gotov: sačekaj ga, najviše jedan period
    s_stats.slow = s_stats.slow + 1;
    const uint32_t t = esp_cpu_get_cycle_count();
    while (!dmaDone() && esp_cpu_get_cycle_count() - t < s_period) {}
  }
  for (int i = 0; i < NODES; i++) s_txDesc[b][i].buffer = const_cast<uint8_t*>(src) + i * NODE_BYTES;
  gdma_ll_rx_clear_interrupt_status(&GDMA, s_dmaCh, GDMA_LL_EVENT_RX_SUC_EOF);
  s_dmaStarted = true;
  gdma_start(s_rx, (intptr_t)&s_rxDesc[b][0]);
  gdma_start(s_tx, (intptr_t)&s_txDesc[b][0]);
}

// Prekid: jedan bafer je poslat, napuni ga komadom koji počinje na pikselu pos
static bool IRAM_ATTR onBounce(esp_lcd_panel_handle_t, void* buf, int pos, int len, void*) {
  const uint32_t now = esp_cpu_get_cycle_count();
  uint32_t k = (uint32_t)pos / (LCD_H_RES * LCD_BOUNCE_LINES);
  BaseType_t woken = pdFALSE;
  if (k < 2 && !s_bounce[k]) s_bounce[k] = static_cast<uint8_t*>(buf);  // prva dva punjenja, pri pokretanju
  if (k == 0) {
    s_stats.frames = s_stats.frames + 1;
    s_cur = s_next;
    xSemaphoreGiveFromISR(s_frame, &woken);
  }
  const uint8_t* fb = s_cur;
  if (k >= 2) {  // komadi 0 i 1 se pune unapred, između dva kadra, pa nemaju stalan ritam
    const uint32_t t0 = now - k * s_period;
    if (k == 2) s_skip = 0;
    if (k == 2 || (int32_t)(t0 - s_base) < 0) s_base = t0;
    const uint32_t late = t0 - s_base;
    if (late > s_stats.maxLate) s_stats.maxLate = late;
    const uint32_t missed = (late + s_period / 64) / s_period;  // prekid stigao ceo period kasnije
    if (missed > s_skip) s_stats.missed = s_stats.missed + (missed - s_skip);
    s_skip = missed;
    if (missed) {
      k += missed;  // preskoči izgubljen komad, da ostatak kadra bude na svom mestu
      if (k >= CHUNKS) {
        k -= CHUNKS;
        fb = s_next;
      }
    }
  }
  if (s_dma) dmaCopy(k & 1, fb + k * CHUNK_BYTES);
  else memcpy(s_bounce[k & 1], fb + k * CHUNK_BYTES, len);
  return woken == pdTRUE;
}

static bool dmaBegin() {
  gdma_channel_alloc_config_t ch = {};
  ch.direction = GDMA_CHANNEL_DIRECTION_TX;
  ch.flags.reserve_sibling = 1;
  if (gdma_new_ahb_channel(&ch, &s_tx) != ESP_OK) return false;
  ch = {};
  ch.direction = GDMA_CHANNEL_DIRECTION_RX;
  ch.sibling_chan = s_tx;
  if (gdma_new_ahb_channel(&ch, &s_rx) != ESP_OK) return false;
  uint32_t freeIds = 0;
  if (gdma_get_free_m2m_trig_id_mask(s_tx, &freeIds) != ESP_OK || !freeIds) return false;
  gdma_trigger_t trig = GDMA_MAKE_TRIGGER(GDMA_TRIG_PERIPH_M2M, 0);
  trig.instance_id = __builtin_ctz(freeIds);
  const gdma_strategy_config_t strategy = {};  // opisi se koriste iznova, bez provere vlasnika
  gdma_transfer_config_t transfer = {};
  transfer.max_data_burst_size = 64;
  transfer.access_ext_mem = true;
  for (gdma_channel_handle_t c : {s_rx, s_tx})
    if (gdma_connect(c, trig) != ESP_OK || gdma_apply_strategy(c, &strategy) != ESP_OK ||
        gdma_config_transfer(c, &transfer) != ESP_OK)
      return false;
  int group = 0;
  gdma_get_group_channel_id(s_rx, &group, &s_dmaCh);
  for (int b = 0; b < 2; b++) {
    for (int i = 0; i < NODES; i++) {
      const bool last = i == NODES - 1;
      dma_descriptor_t &tx = s_txDesc[b][i], &rx = s_rxDesc[b][i];
      tx = {};
      rx = {};
      tx.dw0.size = tx.dw0.length = rx.dw0.size = NODE_BYTES;
      tx.dw0.suc_eof = last;
      tx.dw0.owner = rx.dw0.owner = 1;
      tx.next = last ? nullptr : &s_txDesc[b][i + 1];
      rx.next = last ? nullptr : &s_rxDesc[b][i + 1];
      rx.buffer = s_bounce[b] + i * NODE_BYTES;
    }
  }
  return s_bounce[0] && s_bounce[1];
}

RefillStats takeRefillStats() {
  RefillStats r;
  r.frames = s_stats.frames;
  r.missed = s_stats.missed;
  r.slow = s_stats.slow;
  r.maxLate = s_stats.maxLate / getCpuFrequencyMhz();
  s_stats.frames = 0;
  s_stats.missed = 0;
  s_stats.slow = 0;
  s_stats.maxLate = 0;
  return r;
}

// Dijagnostika (konzola "rf"): svako iscrtavanje u log — koliko piksela, koje oblasti, koliko ms.
// Veliko iscrtavanje preko fotografije opterećuje PSRAM i može da izazove treperenje.
static volatile bool s_refrLog = false;
static uint32_t s_refrT0 = 0, s_refrPx = 0, s_refrAreas = 0;
static char s_refrList[96];

static void onRenderStart(lv_event_t*) {
  s_refrT0 = millis();
  s_refrPx = 0;
  s_refrAreas = 0;
  s_refrList[0] = 0;
}

// LVGL crta direktno u jedan od dva framebuffer-a panela (DIRECT mode).
// Kad je kadar gotov, ekran prelazi na njega od sledećeg početka, a mi čekamo taj trenutak — bez cepanja slike.
static void flushCb(lv_display_t* disp, const lv_area_t* area, uint8_t* px) {
  if (s_refrLog) {
    s_refrPx += lv_area_get_size(area);
    if (s_refrAreas++ < 4) {
      const size_t n = strlen(s_refrList);
      snprintf(s_refrList + n, sizeof(s_refrList) - n, " %d,%d-%d,%d", (int)area->x1, (int)area->y1, (int)area->x2,
               (int)area->y2);
    }
  }
  if (lv_display_flush_is_last(disp) && s_panel) {
    if (s_refrLog && s_refrPx)
      Serial.printf("[refr] %lu ms: %lu px (%lu%%), %lu obl.%s\n", (unsigned long)(millis() - s_refrT0),
                    (unsigned long)s_refrPx, (unsigned long)(s_refrPx * 100 / (LCD_H_RES * LCD_V_RES)),
                    (unsigned long)s_refrAreas, s_refrList);
    // DMA čita PSRAM mimo keša, pa ono što je nacrtano prvo mora iz keša u PSRAM. U delovima, jer su tada
    // prekidi zaustavljeni (ceo kadar odjednom: ~0,5 ms).
    for (size_t i = 0; i < FB_BYTES; i += FB_BYTES / 12)
      esp_cache_msync(px + i, FB_BYTES / 12, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    s_next = px;
    s_shown = px;
    for (int i = 0; i < 4 && s_cur != px; i++) xSemaphoreTake(s_frame, pdMS_TO_TICKS(50));
  }
  lv_display_flush_ready(disp);
}

void blockInterrupts(uint32_t us) {
  portDISABLE_INTERRUPTS();
  const uint32_t t = esp_cpu_get_cycle_count();
  while (esp_cpu_get_cycle_count() - t < us * getCpuFrequencyMhz()) {}
  portENABLE_INTERRUPTS();
}

void setRefreshLog(bool on) { s_refrLog = on; }
bool refreshLog() { return s_refrLog; }
const uint8_t* shown() { return s_shown; }

static uint32_t tickCb() { return millis(); }

static void logCb(lv_log_level_t, const char* buf) { Serial.print(buf); }

// Postepeno (hardverski fade, ne čeka se): kad se iz mraka odjednom upali puno svetlo, udar struje na
// slabijem USB napajanju obori napon, pa se ploča restartuje ili zaglavi sa prugama na ekranu.
void setBacklight(uint8_t level) {
  const uint32_t from = ledcRead(PIN_LCD_BL);
  if (from == level) return;
  ledcFade(PIN_LCD_BL, from, level, level > from ? BACKLIGHT_FADE_MS : BACKLIGHT_FADE_MS / 2);
}

lv_display_t* lv() { return s_disp; }

bool setPclk(uint32_t hz) {
  if (!s_panel || esp_lcd_rgb_panel_set_pclk(s_panel, hz) != ESP_OK) return false;
  s_period = chunkCycles(hz);
  return true;
}

bool begin() {
  ledcAttach(PIN_LCD_BL, 5000, 8);
  ledcWrite(PIN_LCD_BL, 0);  // ugašeno dok se ne iscrta prvi kadar

  esp_lcd_rgb_panel_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.clk_src = LCD_CLK_SRC_DEFAULT;
  cfg.timings.pclk_hz = LCD_PCLK_HZ;
  cfg.timings.h_res = LCD_H_RES;
  cfg.timings.v_res = LCD_V_RES;
  cfg.timings.hsync_pulse_width = LCD_HSYNC_PULSE;
  cfg.timings.hsync_back_porch = LCD_HSYNC_BACK;
  cfg.timings.hsync_front_porch = LCD_HSYNC_FRONT;
  cfg.timings.vsync_pulse_width = LCD_VSYNC_PULSE;
  cfg.timings.vsync_back_porch = LCD_VSYNC_BACK;
  cfg.timings.vsync_front_porch = LCD_VSYNC_FRONT;
  cfg.timings.flags.pclk_active_neg = LCD_PCLK_ACTIVE_NEG;
  cfg.data_width = 16;
  cfg.bits_per_pixel = 16;
  // Bounce buffer u internom RAM-u: LCD DMA ne čita direktno iz PSRAM-a, pa se slika ne "pomera" kad
  // Wi-Fi/TLS opterete memoriju. Framebuffere držimo i kopiramo mi (onBounce).
  cfg.flags.no_fb = 1;
  cfg.bounce_buffer_size_px = LCD_H_RES * LCD_BOUNCE_LINES;
  cfg.dma_burst_size = 64;
  cfg.hsync_gpio_num = PIN_LCD_HSYNC;
  cfg.vsync_gpio_num = PIN_LCD_VSYNC;
  cfg.de_gpio_num = PIN_LCD_DE;
  cfg.pclk_gpio_num = PIN_LCD_PCLK;
  cfg.disp_gpio_num = -1;
  const int data[16] = PIN_LCD_DATA;
  for (int i = 0; i < 16; i++) cfg.data_gpio_nums[i] = data[i];

  for (uint8_t*& fb : s_fb) {
    fb = static_cast<uint8_t*>(heap_caps_aligned_calloc(64, 1, FB_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!fb) {
      Serial.println("[display] nema PSRAM memorije za sliku");
      return false;
    }
  }
  s_cur = s_fb[0];
  s_next = s_fb[0];
  s_period = chunkCycles(LCD_PCLK_HZ);
  s_frame = xSemaphoreCreateBinary();

  esp_err_t err = esp_lcd_new_rgb_panel(&cfg, &s_panel);
  if (err != ESP_OK) {
    Serial.printf("[display] esp_lcd_new_rgb_panel: %s\n", esp_err_to_name(err));
    return false;
  }

  esp_lcd_rgb_panel_event_callbacks_t cbs;
  memset(&cbs, 0, sizeof(cbs));
  cbs.on_bounce_empty = onBounce;
  esp_lcd_rgb_panel_register_event_callbacks(s_panel, &cbs, nullptr);

  ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel));
  ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));

  const bool dma = dmaBegin();
  s_dma = dma;

  lv_init();
  lv_tick_set_cb(tickCb);
  lv_log_register_print_cb(logCb);

  s_disp = lv_display_create(LCD_H_RES, LCD_V_RES);
  lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_RGB565);
  lv_display_set_buffers(s_disp, s_fb[1], s_fb[0], FB_BYTES, LV_DISPLAY_RENDER_MODE_DIRECT);
  lv_display_set_flush_cb(s_disp, flushCb);
  lv_display_add_event_cb(s_disp, onRenderStart, LV_EVENT_RENDER_START, nullptr);

  Serial.printf("[display] %dx%d RGB panel OK, sliku kopira %s\n", LCD_H_RES, LCD_V_RES, dma ? "DMA" : "procesor");
  return true;
}

void shutdown() {
  setBacklight(0);
  delay(BACKLIGHT_FADE_MS / 2);
  // RGB panel stalno čita framebuffer iz PSRAM-a (bounce buffer prekid). Ako to radi dok
  // esp_restart() gasi keš, restart se zaglavi i okine watchdog — zato ga prvo zaustavi.
  if (s_panel) {
    s_dma = false;  // započeto kopiranje mora da se završi pre nego što drajver oslobodi bafere
    delay(2);
    esp_lcd_panel_del(s_panel);
    s_panel = nullptr;
  }
}

}  // namespace display
