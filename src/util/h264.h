#pragma once
#include <Arduino.h>

// Softverski H.264 dekoder (tinyh264 iz Espressif-ove komponente esp_h264, lib/tinyh264).
// Samo "constrained baseline" profil; H.265 i Main/High profil ne može.
namespace h264 {

// Gde i kolika slika ide u kadar (RGB565 širine stride)
struct Place {
  uint16_t* fb;
  int stride, dx, dy, dw, dh;
};

class Decoder {
 public:
  ~Decoder() { end(); }
  bool begin(bool dualTask = false);
  void end();
  // Jedan okvir (Annex-B: 00 00 00 01 …). Vraća sliku I420 (Y, pa U, pa V) koja važi do sledećeg poziva,
  // ili nullptr ako nema slike; bad = tok nije mogao da se dekodira.
  const uint8_t* decode(uint8_t* p, size_t n, int& w, int& h, bool& bad);
  // I420 -> RGB565 sa bilinearnom promenom veličine; slike veće od MAX_W x MAX_H se odbijaju
  void draw(const uint8_t* yuv, int w, int h, const Place& to);
  static constexpr int MAX_W = 1280, MAX_H = 1280;

 private:
  struct Tables;
  void* hd_ = nullptr;
  Tables* t_ = nullptr;
  int w_ = 0, h_ = 0;
};

}  // namespace h264
