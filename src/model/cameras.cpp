#include "model/cameras.h"

#include <ArduinoJson.h>
#include <Preferences.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <atomic>

namespace cameras {

static constexpr const char* NS = "cameras";
static constexpr const char* KEY = "list";

static SemaphoreHandle_t s_mutex = xSemaphoreCreateMutex();
static std::vector<Camera> s_list, s_demo;
static bool s_demoOn = false;
static std::atomic<uint32_t> s_rev{1};
static String s_show;

struct Lock {
  Lock() { xSemaphoreTake(s_mutex, portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(s_mutex); }
};

void begin() {
  Preferences p;
  if (!p.begin(NS, false)) return;  // false: napravi prostor pri prvom pokretanju
  const String json = p.isKey(KEY) ? p.getString(KEY) : String();
  p.end();
  if (json.isEmpty()) return;
  JsonDocument doc;
  if (deserializeJson(doc, json)) {
    Serial.println("[kamera] sačuvana lista je neispravna");
    return;
  }
  Lock l;
  for (JsonObjectConst o : doc.as<JsonArrayConst>()) {
    if (s_list.size() >= MAX_CAMERAS) break;
    Camera c;
    c.id = o["id"] | "";
    c.name = o["n"] | "";
    c.host = o["h"] | "";
    c.port = o["p"] | 80;
    c.channel = o["c"] | 1;
    c.user = o["u"] | "";
    c.pass = o["w"] | "";
    if (c.id.length() && c.host.length()) s_list.push_back(c);
  }
  Serial.printf("[kamera] učitano: %u\n", (unsigned)s_list.size());
}

std::vector<Camera> all() {
  Lock l;
  return s_demoOn ? s_demo : s_list;
}

bool find(const String& id, Camera& out) {
  Lock l;
  for (const Camera& c : s_demoOn ? s_demo : s_list) {
    if (c.id != id) continue;
    out = c;
    return true;
  }
  return false;
}

bool save(const std::vector<Camera>& list) {
  JsonDocument doc;
  JsonArray arr = doc.to<JsonArray>();
  for (const Camera& c : list) {
    JsonObject o = arr.add<JsonObject>();
    o["id"] = c.id;
    o["n"] = c.name;
    o["h"] = c.host;
    o["p"] = c.port;
    o["c"] = c.channel;
    o["u"] = c.user;
    o["w"] = c.pass;
  }
  String json;
  serializeJson(doc, json);
  Preferences p;
  if (!p.begin(NS, false)) return false;
  const bool ok = p.putString(KEY, json) == json.length();
  p.end();
  if (!ok) return false;
  {
    Lock l;
    s_list = list;
  }
  s_rev++;
  return true;
}

void setDemo(const std::vector<Camera>& list) {
  {
    Lock l;
    s_demo = list;
    s_demoOn = true;
  }
  s_rev++;
}

uint32_t revision() { return s_rev; }

void requestShow(const String& id) {
  Lock l;
  s_show = id;
}

String takeShowRequest() {
  Lock l;
  String id = s_show;
  s_show = "";
  return id;
}

}  // namespace cameras
