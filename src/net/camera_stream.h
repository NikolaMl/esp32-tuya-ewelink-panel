#pragma once
#include <Arduino.h>

#include <vector>

#include "model/cameras.h"

// Slika uživo sa Dahua kamera / snimača (HTTP u lokalnoj mreži), jedna ili više odjednom:
//   HD: slika za slikom sa glavnog toka    /cgi-bin/snapshot.cgi?channel=N
//   SD: video sa pomoćnog toka             /cgi-bin/mjpg/video.cgi?channel=N&subtype=1   (MJPEG ili H.264 Baseline)
//       inače slika za slikom              /cgi-bin/snapshot.cgi?channel=N&subtype=1
// Snimači (XVR) daju snimke samo u 352x288: tada je i HD video sa pomoćnog toka.
// H.265 i H.264 Main/High ESP32-S3 ne može da dekodira.
//
// Dva taska na jezgru 0 (jezgro 1 crta ekran): "cam" čita mrežu, redom kameru po kameru, a "camdec"
// dekodira slike u PSRAM (RGB565). Prave se pri prvom otvaranju; bafere drže samo dok je slika otvorena.
namespace camera {

enum class State : uint8_t { Idle, Connecting, Playing, Error };

struct Status {
  State state = State::Idle;
  String error;        // tekst za korisnika (Error)
  bool video = false;  // true = MJPEG ili H.264, false = slika za slikom
  bool oneQuality = false;  // HD i SD su ista slika (nema oštrije od pomoćnog toka)
  uint16_t w = 0, h = 0;
  float fps = 0;
};

// UI task. Pre start()/stop() UI mora da prestane da koristi slike iz takeFrame().
// Svaka kamera dobija svoju sliku w x h; redni broj kamere u listi = view u ostalim funkcijama.
bool start(const std::vector<cameras::Camera>& cams, int w, int h, bool hd);
void stop();
Status status(size_t view = 0);

// Nova slika spremna? Vraća w x h RGB565 koji važi do sledećeg takeFrame(view)/start()/stop(); nullptr = nema nove
const uint8_t* takeFrame(size_t view = 0);

}  // namespace camera
