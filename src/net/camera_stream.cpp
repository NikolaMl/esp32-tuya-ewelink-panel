#include "net/camera_stream.h"

#include <JPEGDEC.h>
#include <NetworkClient.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <algorithm>
#include <atomic>
#include <new>
#include <vector>

#include "config.h"
#include "model/device_store.h"
#include "net/http_digest.h"
#include "ui/background.h"
#include "util/h264.h"
#include "util/i18n.h"

namespace camera {

static constexpr size_t JPEG_MAX = 2 * 1024 * 1024;  // 4K slika je ~1 MB
static constexpr uint32_t CONNECT_MS = 4000, REPLY_MS = 8000, DATA_MS = 8000;

// ---------------------------------------------------------------- zajedničko stanje (s_mutex)

struct Packet {  // JPEG slika ili jedan H.264 okvir
  uint8_t* p = nullptr;
  size_t cap = 0, len = 0, off = 0;  // off: gde u baferu počinju podaci
  uint8_t view = 0;                  // kojoj slici na ekranu pripada
  bool h264 = false;
  uint32_t key = 0;  // H.264: redni broj cele slike od koje ovaj okvir zavisi
};

static constexpr size_t MAX_VIEWS = cameras::MAX_CAMERAS, MAX_FRAMES = MAX_VIEWS + 1;
struct View {
  int8_t front = -1, ready = -1;  // kadar koji ekran prikazuje / dekodiran a još nepreuzet
  uint32_t lastAt = 0;            // kad je stigla prethodna slika (za sl/s)
  Status st;
};

static SemaphoreHandle_t s_mutex = nullptr;     // kratko: zamena bafera i status
static SemaphoreHandle_t s_decMutex = nullptr;  // drži ga dekoder dok koristi bafere
static TaskHandle_t s_netTask = nullptr, s_decTask = nullptr;
static std::atomic<uint32_t> s_gen{0};  // raste sa svakim start/stop: stari posao se prekida
static std::vector<cameras::Camera> s_cams;  // po jedna za svaku sliku na ekranu
static int s_w = 0, s_h = 0;                  // veličina jedne slike
static bool s_hd = false, s_run = false;
static View s_view[MAX_VIEWS];

static Packet s_write, s_latest, s_dec;  // mreža puni / poslednja cela slika / dekoder čita
static bool s_fresh = false, s_decoding = false;
static uint32_t s_latestGen = 0;

// H.264 okviri zavise jedan od drugog, pa idu redom kroz kratak red. Kad dekoder zaostane, ostatak se
// odbacuje do sledeće cele slike (ključni okvir): slika je ređa, ali ne kasni i nije iskvarena.
static constexpr size_t QUEUE = 4;
static Packet s_queue[QUEUE];
static size_t s_queued = 0;
static uint32_t s_queueGen = 0;
static bool s_needKey = true;   // okviri se odbacuju do sledeće cele slike
static uint32_t s_keySeq = 0;   // redni broj poslednje cele slike
static std::atomic<uint32_t> s_badVideoGen{0};  // video ovog otvaranja ne može da se dekodira: pređi na snimke
static h264::Decoder s_h264;
static uint32_t s_h264Gen = 0;

static uint8_t* s_frame[MAX_FRAMES] = {};  // jedan više nego slika: u slobodan se dekodira
static size_t s_frameSize = 0;
static int s_fw = 0, s_fh = 0;             // veličina kadrova za koju su baferi napravljeni

struct Lock {
  Lock() { xSemaphoreTake(s_mutex, portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(s_mutex); }
};

static bool aborted(uint32_t gen) { return s_gen != gen; }

static constexpr int ALL = -1;
static void setState(uint32_t gen, int view, State st, const String& err = String()) {
  Lock l;
  if (s_gen != gen) return;
  for (size_t i = 0; i < s_cams.size(); i++) {
    if (view != ALL && view != (int)i) continue;
    s_view[i].st.state = st;
    s_view[i].st.error = err;
  }
}

// ---------------------------------------------------------------- dekodiranje

// Slika se razvlači/skuplja na cilj bilinearno (mešaju se 4 susedna piksela, da linije i slova ne budu
// nazubljeni). Mapa x-koordinata se računa jednom po slici.
struct Target {
  uint16_t* fb;
  int stride;          // širina kadra u pikselima
  int sw, sh;          // veličina posle JPEG skaliranja
  int dx, dy, dw, dh;  // pravougaonik u kadru
};
static uint16_t s_xmap[LCD_H_RES];
static uint8_t s_xfrac[LCD_H_RES];  // 0..31: koliko je tačka blizu sledećeg piksela
static JPEGDEC* s_jpeg = nullptr;

// RGB565 raširen u 32 bita (zelena gore): sve tri boje se mešaju jednim množenjem
static inline uint32_t spread(uint16_t c) { return (c | (uint32_t)c << 16) & 0x07E0F81F; }
static inline uint32_t mix(uint32_t a, uint32_t b, uint32_t f) { return ((a * (32 - f) + b * f) >> 5) & 0x07E0F81F; }

static IRAM_ATTR __attribute__((optimize("O3"))) int onBlock(JPEGDRAW* d) {
  const Target& t = *static_cast<const Target*>(d->pUser);
  const int x0 = d->x, x1 = std::min(d->x + d->iWidthUsed, t.sw);
  const int y0 = d->y, y1 = std::min(d->y + d->iHeight, t.sh);
  if (x0 >= x1 || y0 >= y1) return 1;
  // Odredišni pikseli čiji je izvor u ovom bloku: dst*sw/dw >= x0  <=>  dst >= ceil(x0*dw/sw)
  const int ox0 = (x0 * t.dw + t.sw - 1) / t.sw, ox1 = std::min((x1 * t.dw + t.sw - 1) / t.sw, t.dw);
  const int oy0 = (y0 * t.dh + t.sh - 1) / t.sh, oy1 = std::min((y1 * t.dh + t.sh - 1) / t.sh, t.dh);
  for (int oy = oy0; oy < oy1; oy++) {
    const int pos = oy * t.sh, sy = pos / t.dh;
    const uint16_t* a = d->pPixels + (sy - y0) * d->iWidth - x0;
    uint16_t* dst = t.fb + (t.dy + oy) * t.stride + t.dx;
    if (t.sw == t.dw && t.sh == t.dh) {
      memcpy(dst + ox0, a + ox0, (ox1 - ox0) * 2);
      continue;
    }
    // Na ivici bloka nema sledećeg reda/kolone: uzima se isti piksel (greška je manja od pola piksela)
    const uint16_t* b = sy + 1 < y1 ? a + d->iWidth : a;
    const uint32_t fy = (pos - sy * t.dh) * 32 / t.dh;
    for (int ox = ox0; ox < ox1; ox++) {
      const int sx = s_xmap[ox], nx = sx + 1 < x1 ? sx + 1 : sx;
      const uint32_t fx = s_xfrac[ox];
      const uint32_t c = mix(mix(spread(a[sx]), spread(a[nx]), fx), mix(spread(b[sx]), spread(b[nx]), fx), fy);
      dst[ox] = c | c >> 16;
    }
  }
  return 1;
}

// Gde slika w x h staje u kadar; crta i crne trake oko nje
static Target place(uint8_t* fb, int w, int h) {
  // "TV" rezolucije (960x576, 704x576, 352x288…) su stisnuta 16:9 slika
  const bool tv = w == 960 || w == 928 || w == 704 || w == 720 || w == 352 || w == 360;
  const bool squeezed = tv && (h == 576 || h == 480 || h == 288 || h == 240);
  const float aspect = squeezed ? 16.f / 9 : (float)w / h;
  const int W = s_fw, H = s_fh;
  Target t;
  t.fb = reinterpret_cast<uint16_t*>(fb);
  t.stride = W;
  t.dw = W;
  t.dh = lroundf(W / aspect);
  if (abs(t.dh - H) * 12 < H) {  // razlika ispod ~8%: popuni celo polje, bez tankih crnih traka
    t.dh = H;
  } else if (t.dh > H) {
    t.dh = H;
    t.dw = std::min(W, (int)lroundf(H * aspect));
  }
  t.dw = std::max(1, t.dw);
  t.dh = std::max(1, t.dh);
  t.dx = (W - t.dw) / 2;
  t.dy = (H - t.dh) / 2;
  // Crne trake oko slike
  if (t.dy) {
    memset(fb, 0, t.dy * W * 2);
    memset(fb + (t.dy + t.dh) * W * 2, 0, (H - t.dy - t.dh) * W * 2);
  }
  if (t.dx)
    for (int y = t.dy; y < t.dy + t.dh; y++) {
      memset(t.fb + y * W, 0, t.dx * 2);
      memset(t.fb + y * W + t.dx + t.dw, 0, (W - t.dx - t.dw) * 2);
    }
  return t;
}

static bool decodeJpeg(const Packet& j, uint8_t* fb, uint16_t& w, uint16_t& h) {
  if (!s_jpeg->openRAM(j.p, j.len, onBlock)) return false;
  w = s_jpeg->getWidth();
  h = s_jpeg->getHeight();
  if (!w || !h) return false;
  Target t = place(fb, w, h);
  // Velike slike umanjuje sam dekoder (mnogo brže). Preko celog ekrana ne ispod širine ekrana, da slika
  // ostane oštra; u maloj slici je dovoljno 80%.
  const int need = s_fw >= LCD_H_RES ? t.dw : t.dw * 8 / 10;
  int div = 1;
  while (div < 8 && w / (div * 2) >= need) div *= 2;
  t.sw = w / div;
  t.sh = h / div;
  for (int x = 0; x < t.dw; x++) {
    const int pos = x * t.sw;
    s_xmap[x] = pos / t.dw;
    s_xfrac[x] = (pos % t.dw) * 32 / t.dw;
  }
  s_jpeg->setPixelType(RGB565_LITTLE_ENDIAN);
  s_jpeg->setUserPointer(&t);
  const int ok = s_jpeg->decode(0, 0, div == 2 ? JPEG_SCALE_HALF : div == 4 ? JPEG_SCALE_QUARTER : div == 8 ? JPEG_SCALE_EIGHTH : 0);
  s_jpeg->close();
  return ok == 1;
}

static bool decodeH264(const Packet& j, uint32_t gen, uint8_t* fb, uint16_t& w, uint16_t& h) {
  if (s_h264Gen != gen) {
    s_h264Gen = gen;
    if (!s_h264.begin()) return false;
  }
  int iw = 0, ih = 0;
  bool bad = false;
  const uint8_t* yuv = s_h264.decode(j.p + j.off, j.len - j.off, iw, ih, bad);
  w = iw;
  h = ih;
  if (!yuv) {  // počni ispočetka od sledeće cele slike
    s_h264.begin();
    return false;
  }
  const Target t = place(fb, w, h);
  s_h264.draw(yuv, w, h, {t.fb, t.stride, t.dx, t.dy, t.dw, t.dh});
  return true;
}

// Kadar koji ekran ne koristi; zove se pod s_mutex. -1 = nema (ekran još nije preuzeo prethodni)
static int freeFrame() {
  for (size_t f = 0; f < MAX_FRAMES; f++) {
    bool used = !s_frame[f];
    for (size_t v = 0; !used && v < s_cams.size(); v++) used = s_view[v].front == (int)f || s_view[v].ready == (int)f;
    if (!used) return f;
  }
  return -1;
}

static void decTask(void*) {
  uint32_t badCount = 0, sumMs = 0, count = 0, lastGen = 0;
  for (;;) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
    uint32_t gen = 0;
    int back;
    uint8_t view = 0;
    {
      Lock l;
      if (!s_fresh && !s_queued) continue;
      Packet& src = s_fresh ? s_latest : s_queue[0];
      const bool current = (s_fresh ? s_latestGen : s_queueGen) == s_gen;
      back = !current || s_view[src.view].ready >= 0 ? -1 : freeFrame();
      if (!current) {  // slika prethodne kamere
        if (s_fresh) s_fresh = false;
        else s_queued = 0;
        continue;
      }
      if (back < 0) {  // UI još nije preuzeo prethodnu sliku: sačekaj
        xTaskNotifyGive(s_decTask);
      } else {
        std::swap(src, s_dec);
        gen = s_gen;
        if (s_fresh) {
          s_fresh = false;
        } else {
          for (size_t i = 1; i < s_queued; i++) std::swap(s_queue[i - 1], s_queue[i]);
          if (--s_queued) xTaskNotifyGive(s_decTask);
        }
        s_decoding = true;
        view = s_dec.view;
        if (lastGen != gen) badCount = 0;
        lastGen = gen;
      }
    }
    if (back < 0) {
      vTaskDelay(pdMS_TO_TICKS(4));
      continue;
    }
    const uint32_t t0 = millis();
    uint16_t w = 0, h = 0;
    bool ok = false;
    xSemaphoreTake(s_decMutex, portMAX_DELAY);
    const bool live = s_dec.p && s_frame[back] && s_jpeg && !aborted(gen);
    if (live) ok = s_dec.h264 ? decodeH264(s_dec, gen, s_frame[back], w, h) : decodeJpeg(s_dec, s_frame[back], w, h);
    xSemaphoreGive(s_decMutex);
    const uint32_t now = millis();
    {
      Lock l;
      s_decoding = false;
      if (live && !aborted(gen)) {
        View& v = s_view[view];
        if (ok) {
          v.ready = back;
          if (v.lastAt && now > v.lastAt) {
            const float f = 1000.f / (now - v.lastAt);
            v.st.fps = v.st.fps > 0 ? v.st.fps * 0.8f + f * 0.2f : f;
          } else {
            Serial.printf("[kamera] %s: prva slika %ux%u, %u B, dekodiranje %u ms\n", s_cams[view].name.c_str(), w, h,
                          (unsigned)s_dec.len, (unsigned)(now - t0));
          }
          if (v.st.w && v.st.w != w) Serial.printf("[kamera] %s: sada %ux%u\n", s_cams[view].name.c_str(), w, h);
          v.lastAt = now;
          v.st.state = State::Playing;
          v.st.error = "";
          v.st.w = w;
          v.st.h = h;
          sumMs += now - t0;
          if (++count == 20) {
            log_i("[kamera] dekodiranje prosek %u ms, %.1f sl/s", (unsigned)(sumMs / count), v.st.fps);
            sumMs = count = 0;
          }
          badCount = 0;
        } else if (s_dec.h264 && s_keySeq == s_dec.key) {
          // Okviri koji zavise od ove slike ne vrede; ako je u međuvremenu stigla nova cela slika, nastavi od nje
          s_queued = 0;
          s_needKey = true;
          if (++badCount >= 3) s_badVideoGen = gen;
        } else if (s_dec.h264) {
          badCount++;
        } else if (++badCount >= 5 && v.st.video) {
          s_badVideoGen = gen;
        } else if (badCount >= 5) {
          v.st.state = State::Error;
          v.st.error = TR("Format slike nije podržan", "Unsupported image format");
        }
      }
    }
    vTaskDelay(pdMS_TO_TICKS(2));
  }
}

// ---------------------------------------------------------------- HTTP

enum class Err : uint8_t { None, Aborted, Net, Auth, Forbidden, NotFound, Redirect, Format, Memory };

static String errText(Err e, int status) {
  switch (e) {
    case Err::Auth:
      return TR("Pogrešno ime ili lozinka kamere (ili je nalog privremeno zaključan)",
                "Wrong camera user name or password (or the account is temporarily locked)");
    case Err::Forbidden:
      return TR("Ovaj nalog nema pravo da gleda ovu kameru", "This account isn't allowed to view this camera");
    case Err::Redirect:
      return TR("Kamera traži HTTPS: uključi HTTP u njenim podešavanjima", "The camera requires HTTPS: enable HTTP in its settings");
    case Err::NotFound:
      return String(TR("Kamera ne daje sliku (HTTP ", "The camera returned no image (HTTP ")) + status + ")";
    case Err::Format: return TR("Kamera nije poslala JPEG sliku", "The camera didn't send a JPEG image");
    case Err::Memory: return TR("Nema dovoljno memorije za sliku", "Not enough memory for the image");
    default: return TR("Kamera se ne javlja na mreži", "The camera doesn't respond on the network");
  }
}

// Jedna HTTP/1.1 GET veza; čitanje se prekida čim se kamera zatvori ili promeni
class Conn {
 public:
  Conn(const cameras::Camera& cam, uint32_t gen) : cam_(cam), gen_(gen) {}
  ~Conn() { c_.stop(); }

  int status = 0;
  long length = -1;  // Content-Length, -1 = nepoznato
  String type;

  Err open(const String& uri, DigestAuth& auth) {
    if (!auth.reusable) auth.reset();
    for (int attempt = 0; attempt < 3; attempt++) {
      const bool sent = auth.ready();
      const Err e = once(uri, auth);
      if (e != Err::None) return e;
      if (status == 401) {
        // Sveža prijava odbijena = pogrešna lozinka. Ne ponavljati: Dahua posle par pokušaja zaključa nalog
        // (i za DMSS). Ako je korišćen stari nonce (istekao), pokušaj tačno jednom sa novim.
        if (!gotChallenge_ || (sent && freshAuth_)) return Err::Auth;
        if (sent) auth.reusable = false;
        freshAuth_ = true;
        continue;
      }
      if (status == 403) return Err::Forbidden;
      if (status >= 300 && status < 400) return Err::Redirect;
      return status == 200 ? Err::None : Err::NotFound;
    }
    return Err::Auth;
  }

  // Telo odgovora ili deo multipart-a; false = prekid
  bool read(uint8_t* dst, size_t n) {
    size_t done = 0;
    uint32_t last = millis();
    while (done < n) {
      const size_t want = chunked_ ? std::min(n - done, chunkLeft()) : n - done;
      if (!want) return false;
      const int k = c_.available() ? c_.read(dst + done, want) : 0;
      if (k > 0) {
        done += k;
        if (chunked_) chunk_ -= k;
        last = millis();
        continue;
      }
      if (aborted(gen_) || !c_.connected() || millis() - last > DATA_MS) return false;
      vTaskDelay(1);
    }
    return true;
  }

  // Koliko god je stiglo (najviše n); 0 = kraj ili prekid
  size_t some(uint8_t* dst, size_t n) {
    for (const uint32_t t0 = millis();;) {
      const size_t want = chunked_ ? std::min(n, chunkLeft()) : n;
      if (!want) return 0;
      const int k = c_.available() ? c_.read(dst, want) : 0;
      if (k > 0) {
        if (chunked_) chunk_ -= k;
        return k;
      }
      if (aborted(gen_) || !c_.connected() || millis() - t0 > DATA_MS) return 0;
      vTaskDelay(1);
    }
  }

  // Jedan red bez CRLF; false = prekid ili predugačak red
  bool line(String& out, uint32_t timeout) {
    out = "";
    const uint32_t t0 = millis();
    if (aborted(gen_)) return false;
    for (;;) {
      uint8_t ch;
      if (c_.available() && (!chunked_ || inHeaders_)) {
        ch = c_.read();
      } else if (chunked_ && !inHeaders_ && c_.available()) {
        if (!read(&ch, 1)) return false;
      } else {
        if (aborted(gen_) || (!c_.connected() && !c_.available()) || millis() - t0 > timeout) return false;
        vTaskDelay(1);
        continue;
      }
      if (ch == '\n') {
        if (out.endsWith("\r")) out.remove(out.length() - 1);
        return true;
      }
      if (out.length() > 1024) return false;
      out += (char)ch;
    }
  }

 private:
  size_t chunkLeft() {
    if (chunk_) return chunk_;
    String l;
    inHeaders_ = true;  // redovi sa veličinom komada se čitaju direktno
    bool ok = line(l, DATA_MS);
    if (ok && l.isEmpty()) ok = line(l, DATA_MS);  // CRLF posle prethodnog komada
    inHeaders_ = false;
    chunk_ = ok ? strtoul(l.c_str(), nullptr, 16) : 0;
    return chunk_;
  }

  Err once(const String& uri, DigestAuth& auth) {
    c_.stop();
    status = 0;
    length = -1;
    type = "";
    chunked_ = gotChallenge_ = false;
    chunk_ = 0;
    if (!c_.connect(cam_.host.c_str(), cam_.port, CONNECT_MS)) return aborted(gen_) ? Err::Aborted : Err::Net;
    c_.setNoDelay(true);
    String req = "GET " + uri + " HTTP/1.1\r\nHost: " + cam_.host + (cam_.port == 80 ? String() : ":" + String(cam_.port)) +
                 "\r\nUser-Agent: panel\r\nAccept: */*\r\nConnection: close\r\n";
    if (auth.ready()) req += "Authorization: " + auth.header(uri) + "\r\n";
    req += "\r\n";
    if (c_.write(reinterpret_cast<const uint8_t*>(req.c_str()), req.length()) != req.length()) return Err::Net;
    inHeaders_ = true;
    String l;
    if (!line(l, REPLY_MS)) return aborted(gen_) ? Err::Aborted : Err::Net;
    const int sp = l.indexOf(' ');
    if (!l.startsWith("HTTP/") || sp < 0) return Err::Net;
    status = l.substring(sp + 1).toInt();
    if (status == 401) auth.reset();
    for (int n = 0; n < 100 && line(l, REPLY_MS); n++) {
      if (l.isEmpty()) {
        inHeaders_ = false;
        return Err::None;
      }
      const int c = l.indexOf(':');
      if (c < 0) continue;
      const String name = l.substring(0, c);
      String v = l.substring(c + 1);
      v.trim();
      if (name.equalsIgnoreCase("Content-Length")) length = v.toInt();
      else if (name.equalsIgnoreCase("Content-Type")) type = v;
      else if (name.equalsIgnoreCase("Transfer-Encoding")) chunked_ = v.equalsIgnoreCase("chunked");
      else if (status == 401 && name.equalsIgnoreCase("WWW-Authenticate")) gotChallenge_ |= auth.challenge(v);
    }
    return aborted(gen_) ? Err::Aborted : Err::Net;
  }

  const cameras::Camera& cam_;
  const uint32_t gen_;
  NetworkClient c_;
  bool chunked_ = false, inHeaders_ = false, gotChallenge_ = false, freshAuth_ = false;
  size_t chunk_ = 0;
};

// ---------------------------------------------------------------- preuzimanje

static bool ensure(Packet& j, size_t n) {
  if (j.cap >= n) return true;
  const size_t cap = (n + n / 8 + 0xFFFF) & ~(size_t)0xFFFF;  // malo rezerve, da se ne menja za svaku sliku
  uint8_t* p = static_cast<uint8_t*>(heap_caps_realloc(j.p, cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!p) return false;
  j.p = p;
  j.cap = cap;
  return true;
}

static bool isJpeg(const Packet& j) { return j.len > 100 && j.p[0] == 0xFF && j.p[1] == 0xD8; }

// Zaglavlje JPEG slike. JPEGDEC ga ne proverava, pa bi ga neobična ili pokvarena slika oborila (deljenje nulom,
// pisanje van niza). Prolazi samo ono što ume: baseline, 1 ili 3 komponente, uobičajeno poduzorkovanje.
static bool jpegInfo(const Packet& j, int& w) {
  w = 0;
  for (size_t i = 2; i + 4 < j.len && j.p[i] == 0xFF;) {
    const uint8_t m = j.p[i + 1];
    if (m == 0xFF) {  // dopuna
      i++;
      continue;
    }
    if (m == 0xDA) return w > 0;  // počinje slika
    const size_t n = j.p[i + 2] << 8 | j.p[i + 3];
    if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
      if (w || m != 0xC0 || n < 11 || i + 2 + n > j.len || j.p[i + 4] != 8) return false;
      const int h = j.p[i + 5] << 8 | j.p[i + 6], parts = j.p[i + 9], sampling = j.p[i + 11];
      w = j.p[i + 7] << 8 | j.p[i + 8];
      if (!w || !h || (parts != 1 && parts != 3) || n < 8u + 3 * parts) return false;
      if (sampling != 0x11 && sampling != 0x12 && sampling != 0x21 && sampling != 0x22) return false;
    }
    i += 2 + n;
  }
  return false;
}

// Šta je stiglo u jednom delu video toka. Key = cela H.264 slika, Ref = okvir od kog zavise sledeći,
// Skip = okvir od kog ne zavisi ništa (ili zvuk): može da se preskoči.
enum class Part : uint8_t { Jpeg, Key, Ref, Skip, Unsupported };
static Part classify(Packet& j) {
  j.off = 0;
  j.h264 = false;
  int w;
  if (isJpeg(j)) return jpegInfo(j, w) ? Part::Jpeg : Part::Skip;
  uint8_t* p = j.p;
  if (j.len < 8 || p[0] || p[1]) return Part::Skip;
  // Dahua XVR: okvir je označen kao image/jpeg, a posle prva dva bajta su umetnuti JPEG komentari (FF FE)
  size_t at = 2;
  while (at + 4 < j.len && p[at] == 0xFF && p[at + 1] == 0xFE) at += 2 + (p[at + 2] << 8 | p[at + 3]);
  if (at + 6 > j.len) return Part::Skip;
  p[at - 1] = p[at - 2] = 0;
  j.off = at - 2;
  p += j.off;
  const size_t nal = p[2] == 1 ? 3 : p[2] == 0 && p[3] == 1 ? 4 : 0;
  if (!nal) return Part::Skip;
  const uint8_t b = p[nal], type = b & 0x1F;
  if (b == 0x40 && p[nal + 1] == 1) return Part::Unsupported;  // H.265 VPS
  j.h264 = true;
  if (type == 7) return p[nal + 1] == 66 ? Part::Key : Part::Unsupported;  // SPS: samo Baseline profil
  return type == 1 && (b & 0x60) ? Part::Ref : Part::Skip;
}

static void publish(uint32_t gen, uint8_t view) {
  {
    Lock l;
    s_write.view = view;
    std::swap(s_write, s_latest);
    s_latestGen = gen;
    s_fresh = true;
  }
  xTaskNotifyGive(s_decTask);
}

// H.264 okvir u red za dekoder; okviri posle preskočenog se odbacuju do sledeće cele slike
static void enqueue(uint32_t gen, bool key) {
  {
    Lock l;
    if (key || s_queueGen != gen) s_queued = 0;
    if (key) {
      s_needKey = false;
      s_keySeq++;
    }
    if (s_queued == QUEUE) s_needKey = true;  // dekoder zaostaje
    if (s_needKey) return;
    s_write.view = 0;
    s_write.key = s_keySeq;
    std::swap(s_write, s_queue[s_queued++]);
    s_queueGen = gen;
  }
  xTaskNotifyGive(s_decTask);
}

static bool decoderBusy() {
  Lock l;
  return s_fresh || s_decoding;
}
static bool decoderQueued() {  // predata slika još čeka na dekoder
  Lock l;
  return s_fresh;
}

static void waitMs(uint32_t gen, uint32_t ms) {
  for (const uint32_t t0 = millis(); !aborted(gen) && millis() - t0 < ms;) vTaskDelay(pdMS_TO_TICKS(20));
}

static Err readBody(Conn& c, long len) {
  if (len > (long)JPEG_MAX) return Err::Memory;
  if (len >= 0) {
    if (!ensure(s_write, len)) return Err::Memory;
    if (!c.read(s_write.p, len)) return Err::Net;
    s_write.len = len;
  } else {  // bez dužine: čitaj dok kamera ne zatvori vezu
    static constexpr size_t STEP = 4096;
    s_write.len = 0;
    for (;;) {
      if (s_write.len + STEP > JPEG_MAX || !ensure(s_write, s_write.len + STEP)) return Err::Memory;
      const size_t k = c.some(s_write.p + s_write.len, STEP);
      if (!k) break;
      s_write.len += k;
    }
  }
  return Err::None;
}

static Err readImage(Conn& c, long len) {
  const Err e = readBody(c, len);
  if (e != Err::None) return e;
  s_write.off = 0;
  s_write.h264 = false;
  int w;
  return isJpeg(s_write) && jpegInfo(s_write, w) ? Err::None : Err::Format;
}

// Video pomoćnog toka: delovi "--granica / Content-Type / Content-Length / prazan red / podaci", gde su
// podaci JPEG slike ili H.264 okviri. Vraća se tek na prekid; frames = koliko je slika stiglo
// (0 = ova kamera nema video koji panel može da dekodira).
static Err playVideo(const cameras::Camera& cam, uint32_t gen, DigestAuth& auth, uint32_t& frames) {
  Conn c(cam, gen);
  const Err e = c.open("/cgi-bin/mjpg/video.cgi?channel=" + String(cam.channel) + "&subtype=1", auth);
  if (e != Err::None) return e;
  if (!c.type.startsWith("multipart/")) return Err::Format;
  {
    Lock lk;
    s_needKey = true;
  }
  int skipped = 0;
  while (!aborted(gen)) {
    if (s_badVideoGen == gen) return Err::Format;  // stiže, ali dekoder ne može da ga pročita
    vTaskDelay(1);
    long len = -1;
    bool any = false;
    String l;
    for (int n = 0;; n++) {
      if (n > 50) return Err::Format;
      if (!c.line(l, frames ? DATA_MS : 4000)) return aborted(gen) ? Err::Aborted : Err::Net;
      if (l.isEmpty()) {
        if (any) break;
        continue;  // prazni redovi između delova
      }
      const int p = l.indexOf(':');
      if (p < 0) continue;  // granica
      any = true;
      if (l.substring(0, p).equalsIgnoreCase("Content-Length")) len = l.substring(p + 1).toInt();
    }
    if (len <= 0) return Err::Format;
    const Err r = readBody(c, len);
    if (r != Err::None) return aborted(gen) ? Err::Aborted : r;
    const Part part = classify(s_write);
    if (part == Part::Unsupported) {
      Serial.println("[kamera] pomoćni tok je H.265 ili H.264 Main/High: panel može samo H.264 Baseline");
      return Err::Format;
    }
    if (part == Part::Skip || (part == Part::Ref && !frames)) {
      if (!frames && ++skipped > 60) return Err::Format;
      continue;
    }
    if (!frames++) {
      Lock lk;
      if (s_gen == gen) s_view[0].st.video = true;
    }
    if (part == Part::Jpeg) {
      publish(gen, 0);
      // Sledeću čitaj tek kad je ova dekodirana. Čitanje slika koje bi se samo preskočile opterećuje Wi-Fi i
      // PSRAM toliko da i dekodiranje i crtanje uspori oko 3 puta (izmereno: 1,5 umesto 4,3 slike u sekundi).
      while (!aborted(gen) && decoderBusy()) vTaskDelay(pdMS_TO_TICKS(3));
    } else {
      enqueue(gen, part == Part::Key);
    }
  }
  return Err::Aborted;
}

// Odbijene prijave se ne ponavljaju: Dahua posle nekoliko pokušaja zaključa nalog (i za DMSS), a na snimaču sve
// kamere imaju isti. Nov pokušaj je moguć kad se lista kamera izmeni, ili posle CAMERA_LOGIN_PAUSE_MS kad korisnik
// otvori kameru preko celog ekrana (prelazak na sledeću kameru i HD/SD su isto "otvaranje").
struct Rejected {
  String login;
  uint32_t at;
};
static std::vector<Rejected> s_rejected;
static uint32_t s_rejectedRev = 0;
static String loginOf(const cameras::Camera& c) { return c.host + ":" + c.port + "\n" + c.user + "\n" + c.pass; }
static bool isRejected(const cameras::Camera& c, bool opening = false) {
  if (s_rejectedRev != cameras::revision()) {
    s_rejectedRev = cameras::revision();
    s_rejected.clear();
  }
  const String login = loginOf(c);
  for (size_t i = 0; i < s_rejected.size(); i++) {
    if (s_rejected[i].login != login) continue;
    if (!opening || millis() - s_rejected[i].at < CAMERA_LOGIN_PAUSE_MS) return true;
    s_rejected.erase(s_rejected.begin() + i);
    return false;
  }
  return false;
}
static void reject(const cameras::Camera& c) {
  if (!isRejected(c)) s_rejected.push_back({loginOf(c), millis()});
}

// Slika za slikom, sve kamere redom. hd = glavni tok (puna rezolucija), inače pomoćni tok. Vraća se tek na prekid.
// loggedIn = prijava je u ovom otvaranju već prošla, pa odbijanje ne znači pogrešnu lozinku.
static void playSnapshots(const std::vector<cameras::Camera>& cams, uint32_t gen, bool hd, bool loggedIn) {
  struct Feed {
    size_t auth;           // kamere sa istim nalogom (snimač) dele jednu prijavu
    bool sub;              // pomoćni tok
    bool other = false;    // probana je i druga varijanta
    uint32_t nextAt = 0;   // posle greške: kad sledeći put
    bool denied = false;   // nalog radi, ali ova kamera ga odbija: ne pokušavaj više
  };
  std::vector<bool> ok(cams.size(), loggedIn);  // po prijavi: poslednji zahtev je prošao
  std::vector<Feed> feeds;
  std::vector<DigestAuth> auth(cams.size());
  for (size_t i = 0; i < cams.size(); i++) {
    size_t a = 0;
    while (loginOf(cams[a]) != loginOf(cams[i])) a++;
    auth[i].setCredentials(cams[i].user, cams[i].pass);
    feeds.push_back({a, !hd});
  }
  while (!aborted(gen)) {
    const uint32_t round = millis();
    bool any = false;
    for (size_t i = 0; i < cams.size() && !aborted(gen); i++) {
      const cameras::Camera& cam = cams[i];
      Feed& f = feeds[i];
      if (isRejected(cam)) {
        setState(gen, i, State::Error, errText(Err::Auth, 401));
        continue;
      }
      if (f.denied) continue;
      if (f.nextAt && (int32_t)(millis() - f.nextAt) < 0) continue;
      if (WiFi.status() != WL_CONNECTED) {
        setState(gen, ALL, State::Error, TR("Nema Wi-Fi veze", "No Wi-Fi connection"));
        break;
      }
      Err e;
      int status;
      {
        Conn c(cam, gen);
        e = c.open("/cgi-bin/snapshot.cgi?channel=" + String(cam.channel) + (f.sub ? "&subtype=1" : ""), auth[f.auth]);
        status = c.status;
        if (e == Err::None) e = readImage(c, c.length);
      }
      if (e == Err::None) {
        any = true;
        ok[f.auth] = true;
        f.nextAt = 0;
        // Dok se ova dekodira, sledeća već stiže sa mreže; više od jedne se ne gomila
        while (!aborted(gen) && decoderQueued()) vTaskDelay(pdMS_TO_TICKS(3));
        if (!aborted(gen)) publish(gen, i);
        continue;
      }
      if (e == Err::Aborted || aborted(gen)) return;
      if (e == Err::Auth) {
        // Drugo odbijanje zaredom (npr. lozinka promenjena u međuvremenu) važi za ceo nalog
        if (ok[f.auth]) f.denied = true;
        else reject(cam);
        ok[f.auth] = false;
      } else if (e == Err::Forbidden) {
        f.denied = true;
      } else if (!f.other && e != Err::Net && e != Err::Redirect) {
        // Ova varijanta ne radi (stariji modeli ne znaju za subtype, ogromna slika…): probaj drugu
        f.other = true;
        f.sub = !f.sub;
        i--;
        continue;
      }
      f.other = false;
      f.nextAt = (millis() + CAMERA_RETRY_MS * (cams.size() > 1 ? 4 : 1)) | 1;  // mrtva kamera ne sme da koči ostale
      const String msg = errText(e, status);
      Serial.printf("[kamera] %s: %s\n", cam.name.c_str(), msg.c_str());
      setState(gen, i, State::Error, msg);
    }
    const uint32_t used = millis() - round;
    if (!any) waitMs(gen, 200);
    else if (used < CAMERA_SNAPSHOT_MIN_MS) waitMs(gen, CAMERA_SNAPSHOT_MIN_MS - used);
  }
}

// Demo prikaz: ugrađena slika kuće, bez mreže; na stranici sa više kamera svaka gleda drugi deo kuće
static void playDemo(uint32_t gen, size_t n) {
  struct Crop {
    int16_t x, y, w, h;
  };
  static constexpr Crop PARTS[] = {{300, 250, 300, 180}, {560, 230, 240, 144}, {0, 210, 340, 204}, {190, 80, 440, 264}};
  for (size_t i = 0; i < n && !aborted(gen); i++) {
    const Crop c = n == 1 ? Crop{0, 0, LCD_H_RES, LCD_V_RES} : PARTS[i % 4];
    uint16_t* fb = reinterpret_cast<uint16_t*>(s_frame[i]);
    std::vector<uint16_t> row(LCD_H_RES);
    size_t off = 0;
    int oy = 0;
    background::stream(0, [&](const uint8_t* d, size_t len) {
      while (len) {
        const size_t at = off % (LCD_H_RES * 2), k = std::min(len, (size_t)LCD_H_RES * 2 - at);
        memcpy(reinterpret_cast<uint8_t*>(row.data()) + at, d, k);
        off += k;
        d += k;
        len -= k;
        if (at + k < LCD_H_RES * 2) continue;
        const int y = off / (LCD_H_RES * 2) - 1;
        for (; oy < s_fh && c.y + oy * c.h / s_fh == y; oy++)
          for (int x = 0; x < s_fw; x++) fb[oy * s_fw + x] = row[c.x + x * c.w / s_fw];
      }
    });
    Lock l;
    if (aborted(gen)) return;
    s_view[i].ready = i;
    s_view[i].st.state = State::Playing;
  }
}

static bool allocate(size_t views, int w, int h) {
  xSemaphoreTake(s_decMutex, portMAX_DELAY);
  const size_t size = (size_t)w * h * 2;
  bool ok = true;
  for (size_t f = 0; f < MAX_FRAMES; f++) {
    if (s_frame[f] && (size != s_frameSize || f > views)) {
      heap_caps_free(s_frame[f]);
      s_frame[f] = nullptr;
    }
  }
  s_frameSize = size;
  s_fw = w;
  s_fh = h;
  for (size_t f = 0; f <= views; f++) {
    if (!s_frame[f]) s_frame[f] = static_cast<uint8_t*>(heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    ok = ok && s_frame[f];
  }
  if (!s_jpeg) {
    // ~18 KB; u internom RAM-u je brže, ali Wi-Fi i TLS moraju da zadrže dovoljno
    void* m = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) > 70 * 1024
                  ? heap_caps_aligned_alloc(16, sizeof(JPEGDEC), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
                  : nullptr;
    if (!m) m = heap_caps_aligned_alloc(16, sizeof(JPEGDEC), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (m) s_jpeg = new (m) JPEGDEC();
  }
  ok = ok && s_jpeg;
  xSemaphoreGive(s_decMutex);
  return ok;
}

static void release() {
  xSemaphoreTake(s_decMutex, portMAX_DELAY);
  {
    Lock l;
    if (s_run) {  // u međuvremenu je otvorena druga kamera
      xSemaphoreGive(s_decMutex);
      return;
    }
    s_fresh = false;
    for (View& v : s_view) v = View();
    for (uint8_t*& f : s_frame) {
      heap_caps_free(f);
      f = nullptr;
    }
    s_queued = 0;
    s_h264.end();
    s_h264Gen = 0;
    for (Packet* j : {&s_write, &s_latest, &s_dec, &s_queue[0], &s_queue[1], &s_queue[2], &s_queue[3]}) {
      heap_caps_free(j->p);
      *j = Packet();
    }
    heap_caps_free(s_jpeg);
    s_jpeg = nullptr;
  }
  xSemaphoreGive(s_decMutex);
}

static void session(const std::vector<cameras::Camera>& cams, uint32_t gen, int w, int h, bool hd) {
  auto idle = [&] {
    while (!aborted(gen)) vTaskDelay(pdMS_TO_TICKS(50));
  };
  if (!allocate(cams.size(), w, h)) {
    setState(gen, ALL, State::Error, errText(Err::Memory, 0));
    return idle();
  }
  const cameras::Camera& cam = cams[0];
  if (cam.host == cameras::DEMO_HOST) {
    playDemo(gen, cams.size());
    return idle();
  }
  for (const cameras::Camera& c : cams)
    Serial.printf("[kamera] %s: %s:%u kanal %u%s\n", c.name.c_str(), c.host.c_str(), c.port, c.channel, hd ? " HD" : "");
  // Ime umesto IP adrese: DNS tek posle NTP sinhronizacije (vidi timeSynced() u cloud_task.cpp)
  IPAddress ip;
  for (const cameras::Camera& c : cams)
    while (!ip.fromString(c.host) && !g_store.systemStatus().timeSynced && !aborted(gen)) waitMs(gen, 250);
  DigestAuth auth;
  auth.setCredentials(cam.user, cam.pass);
  const bool single = cams.size() == 1;
  bool video = single && !hd, loggedIn = false;
  // Greška mreže: prikaži je i probaj ponovo malo kasnije
  auto retry = [&](Err e) {
    const String msg = WiFi.status() == WL_CONNECTED ? errText(e, 0) : String(TR("Nema Wi-Fi veze", "No Wi-Fi connection"));
    Serial.printf("[kamera] greška: %s\n", msg.c_str());
    setState(gen, ALL, State::Error, msg);
    waitMs(gen, CAMERA_RETRY_MS);
  };
  const bool rejected = single && isRejected(cam, true);
  // SD: video pomoćnog toka. HD: snimci glavnog toka, osim ako su sitni (Dahua XVR ih daje samo u 352x288);
  // tada je i za HD video oštriji.
  while (single && hd && !rejected && !aborted(gen)) {
    Err e = Err::Net;
    if (WiFi.status() == WL_CONNECTED) {
      Conn c(cam, gen);
      e = c.open("/cgi-bin/snapshot.cgi?channel=" + String(cam.channel), auth);
      loggedIn = e == Err::None;
      if (e == Err::None) e = readImage(c, c.length);
    }
    if (e == Err::Aborted || aborted(gen)) return;
    if (e == Err::Net || e == Err::Redirect) {
      retry(e);
      continue;
    }
    if (e == Err::Auth) reject(cam);
    int width = 0;
    if (e == Err::None && jpegInfo(s_write, width)) {
      video = width < CAMERA_HD_MIN_W;
      if (video) {
        Lock l;
        if (s_gen == gen) s_view[0].st.oneQuality = true;
      }
      publish(gen, 0);
    }
    break;
  }
  while (video && !rejected && !aborted(gen)) {
    uint32_t frames = 0;
    const Err e = WiFi.status() == WL_CONNECTED ? playVideo(cam, gen, auth, frames) : Err::Net;
    if (e == Err::Aborted) return;
    if (frames) loggedIn = true;
    if (frames && e != Err::Format) {
      Serial.println("[kamera] video prekinut, povezujem ponovo");
      setState(gen, ALL, State::Connecting);
      waitMs(gen, 500);
      continue;
    }
    if (e == Err::Net || e == Err::Redirect) {
      retry(e);
      continue;
    }
    if (e == Err::Auth && !loggedIn) reject(cam);
    Serial.printf("[kamera] nema videa (%d), slika za slikom\n", (int)e);
    Lock l;
    if (s_gen == gen) s_view[0].st.video = false;
    break;
  }
  playSnapshots(cams, gen, hd, loggedIn);
}

static void netTask(void*) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    for (;;) {
      std::vector<cameras::Camera> cams;
      uint32_t gen;
      int w, h;
      bool hd;
      {
        Lock l;
        if (!s_run) break;
        cams = s_cams;
        gen = s_gen;
        w = s_w;
        h = s_h;
        hd = s_hd;
      }
      session(cams, gen, w, h, hd);
    }
    release();
    Serial.printf("[kamera] zatvoreno, PSRAM %u KB, heap %u KB (stek: mreža %u, dekoder %u B slobodno)\n",
                  (unsigned)(ESP.getFreePsram() / 1024), (unsigned)(ESP.getFreeHeap() / 1024),
                  (unsigned)uxTaskGetStackHighWaterMark(nullptr), (unsigned)uxTaskGetStackHighWaterMark(s_decTask));
  }
}

// ---------------------------------------------------------------- javno (UI task)

bool start(const std::vector<cameras::Camera>& cams, int w, int h, bool hd) {
  if (cams.empty() || cams.size() > MAX_VIEWS || w > LCD_H_RES) return false;
  if (!s_mutex) {
    s_mutex = xSemaphoreCreateMutex();
    s_decMutex = xSemaphoreCreateMutex();
  }
  // Dekoder je na jezgru 0: jezgro 1 je zauzeto crtanjem i prekidom koji puni ekran iz PSRAM-a
  if (!s_decTask && xTaskCreatePinnedToCore(decTask, "camdec", 6 * 1024, nullptr, 1, &s_decTask, 0) != pdPASS) s_decTask = nullptr;
  if (s_decTask && !s_netTask && xTaskCreatePinnedToCore(netTask, "cam", 5 * 1024 + 512, nullptr, 2, &s_netTask, 0) != pdPASS)
    s_netTask = nullptr;
  if (!s_netTask) return false;
  {
    Lock l;
    s_cams = cams;
    s_w = w;
    s_h = h;
    s_hd = hd;
    s_run = true;
    s_gen++;
    for (View& v : s_view) v = View();
    for (size_t i = 0; i < cams.size(); i++) s_view[i].st.state = State::Connecting;
  }
  xTaskNotifyGive(s_netTask);
  return true;
}

void stop() {
  if (!s_netTask) return;
  Lock l;
  if (!s_run) return;
  s_run = false;
  s_gen++;
  for (View& v : s_view) v = View();
}

Status status(size_t view) {
  if (!s_mutex || view >= MAX_VIEWS) return Status();
  Lock l;
  return s_view[view].st;
}

const uint8_t* takeFrame(size_t view) {
  if (!s_mutex || view >= MAX_VIEWS) return nullptr;
  Lock l;
  View& v = s_view[view];
  if (v.ready < 0) return nullptr;
  v.front = v.ready;
  v.ready = -1;
  return s_frame[v.front];
}

}  // namespace camera
