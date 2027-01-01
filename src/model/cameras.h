#pragma once
#include <Arduino.h>

#include <vector>

// Dahua kamere / snimači (NVR) u lokalnoj mreži. Dodaju se sa telefona (tab Kamere), čuvaju u NVS-u.
// Panel ih čita direktno (HTTP na portu 80), bez DMSS-a i bez clouda. Vidi net/camera_stream.h.
namespace cameras {

struct Camera {
  String id;  // kratak, nepromenljiv (oznaka na slici je "cam:<id>")
  String name;
  String host;  // IP adresa kamere ili snimača
  uint16_t port = 80;
  uint8_t channel = 1;  // kanal na snimaču; kod same kamere 1
  String user;
  String pass;  // nikad se ne šalje nazad telefonu niti ispisuje
};

constexpr size_t MAX_CAMERAS = 8;
constexpr const char* DEMO_HOST = "demo";  // demo prikaz: ugrađena slika umesto mreže

void begin();
std::vector<Camera> all();
bool find(const String& id, Camera& out);
bool save(const std::vector<Camera>& list);      // web task: zameni sve i snimi
void setDemo(const std::vector<Camera>& list);   // demo prikaz: samo u RAM-u, do restarta
uint32_t revision();

inline String keyFor(const String& id) { return "cam:" + id; }
inline bool isCameraKey(const String& key) { return key.startsWith("cam:"); }
inline String idOf(const String& key) { return key.substring(4); }

// "Prikaži na panelu" sa telefona: web task ostavi zahtev, UI task otvori kameru
void requestShow(const String& id);
String takeShowRequest();

}  // namespace cameras
