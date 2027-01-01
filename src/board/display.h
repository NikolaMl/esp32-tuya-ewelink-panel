#pragma once
#include <lvgl.h>
#include <stdint.h>

// RGB panel (ST7262 800x480) + LVGL 9 display + pozadinsko svetlo.
namespace display {

bool begin();                       // poziva i lv_init()
void setBacklight(uint8_t level);   // 0..255
lv_display_t* lv();
bool setPclk(uint32_t hz);          // promena takta uživo (debug)
void setRefreshLog(bool on);        // debug: svako iscrtavanje u log
bool refreshLog();
const uint8_t* shown();              // debug: bafer koji je upravo na ekranu (RGB565, 800x480)
// debug: punjenje ekrana od prethodnog poziva (konzola "lcd")
struct RefillStats {
  uint32_t frames;   // poslato kadrova
  uint32_t missed;   // propušteni prekidi (jedna traka od 10 redova ostane stara jedan kadar)
  uint32_t slow;     // kopiranje nije završeno do sledećeg komada
  uint32_t maxLate;  // najveće kašnjenje prekida (us); do ~580 se ne vidi na ekranu
};
RefillStats takeRefillStats();
void blockInterrupts(uint32_t us);   // debug: namerno kašnjenje, za proveru oporavka
void shutdown();                    // pre restarta: ugasi svetlo i zaustavi LCD DMA (posle toga nema crtanja)

}  // namespace display
