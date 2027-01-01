#include "util/h264.h"

#include <esp_heap_caps.h>

#include <algorithm>

#include "config.h"
#include "h264bsd_decoder.h"

// Biblioteka sve traži u PSRAM-u (v. tools/make_tinyh264.py). Male strukture koje koristi za svaki blok slike
// idu u interni RAM: višestruko brže. Slike i ostalo veliko ostaju u PSRAM-u.
static constexpr size_t RESERVE = 26 * 1024;  // toliko interne memorije uvek ostaje za Wi-Fi i TLS
static void* place(size_t size) {
  void* p = nullptr;
  if (size <= 6 * 1024 && heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) > RESERVE + size)
    p = heap_caps_aligned_alloc(16, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  return p ? p : heap_caps_aligned_alloc(16, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}
extern "C" void* h264_malloc_prefer(size_t size, size_t, ...) { return place(size); }
extern "C" void* h264_calloc_prefer(size_t n, size_t size, size_t, ...) {
  void* p = place(n * size);
  if (p) memset(p, 0, n * size);
  return p;
}

namespace h264 {

// Boja = tabela[Y + pomeraj], pomeraj zavisi samo od U/V: bez množenja i odsecanja za svaki piksel
static constexpr int OFF = 228, SPAN = 256 + 2 * OFF;
struct Decoder::Tables {
  uint16_t r[SPAN], g[SPAN], b[SPAN];
  uint32_t row[Decoder::MAX_W / 4 + 1];  // jedan red Y posle mešanja dva susedna reda
};

bool Decoder::begin(bool dualTask) {
  end();
  w_ = h_ = 0;
  h264bsd_cfg_t cfg = H264BSD_CFG_DEFAULT();
  cfg.dualTaskEnable = dualTask;
  hd_ = h264bsdAlloc(&cfg);
  t_ = static_cast<Tables*>(place(sizeof(Tables)));
  if (!hd_ || !t_) {
    end();
    return false;
  }
  for (int i = 0; i < SPAN; i++) {
    const int v = std::max(0, std::min(255, (298 * (i - OFF - 16) + 128) >> 8));  // video opseg 16..235
    t_->r[i] = (v & 0xF8) << 8;
    t_->g[i] = (v & 0xFC) << 3;
    t_->b[i] = v >> 3;
  }
  return true;
}

void Decoder::end() {
  heap_caps_free(t_);
  t_ = nullptr;
  if (!hd_) return;
  h264bsdShutdown(hd_);
  h264bsdFree(hd_);
  hd_ = nullptr;
}

// Koliko zaglavlja sa veličinom slike (SPS) ima u paketu
static int countSps(const uint8_t* p, size_t n) {
  int c = 0;
  for (size_t i = 0; i + 3 < n; i++)
    if (!p[i] && !p[i + 1] && p[i + 2] == 1) c += (p[i + 3] & 0x1F) == 7;
  return c;
}

const uint8_t* Decoder::decode(uint8_t* p, size_t n, int& w, int& h, bool& bad) {
  const uint8_t* out = nullptr;
  // Biblioteka javlja veličinu iz poslednjeg SPS-a, a slika može da pripada drugom: takav paket se odbija
  bad = !hd_ || countSps(p, n) > 1;
  if (bad) return nullptr;
  while (hd_ && n) {
    u32 left = n, pw = 0, ph = 0;
    u8* pic = nullptr;
    const u32 r = h264bsdDecode(hd_, p, &left, &pic, &pw, &ph);
    if (r == H264BSD_ERROR || r == H264BSD_PARAM_SET_ERROR || r == H264BSD_MEMALLOC_ERROR) {
      bad = true;
      return nullptr;
    }
    if (pw && ph) {
      // Veličina stiže uz zaglavlje (SPS), i to pre nego što ono počne da važi. Druga veličina zato ne sme da se
      // spoji sa slikom iz starog: počinje se ispočetka, od sledeće cele slike.
      if ((w_ && ((int)pw != w_ || (int)ph != h_)) || pw > MAX_W || ph > MAX_H || pw % 16 || ph % 16) {
        bad = true;
        return nullptr;
      }
      w_ = pw;
      h_ = ph;
    }
    if (r == H264BSD_PIC_RDY && pic) {  // jedan paket = jedna slika
      out = pic;
      break;
    }
    if (left >= n) break;  // ništa nije potrošeno: ne vrti se u mestu
    p += n - left;
    n = left;
  }
  w = w_;
  h = h_;
  return w && h ? out : nullptr;
}

IRAM_ATTR __attribute__((optimize("O3"))) void Decoder::draw(const uint8_t* yuv, int w, int h, const Place& to) {
  if (!t_ || w > MAX_W || to.dw < 1 || to.dh < 1) return;
  const uint8_t* U = yuv + w * h;
  const uint8_t* V = U + (w / 2) * (h / 2);
  const uint32_t step = ((uint32_t)w << 16) / to.dw;  // 16.16
  const uint16_t *R = t_->r + OFF, *G = t_->g + OFF, *B = t_->b + OFF;
  uint8_t* row = reinterpret_cast<uint8_t*>(t_->row);
  for (int oy = 0; oy < to.dh; oy++) {
    const int pos = oy * h, sy = pos / to.dh;
    const uint32_t f = (pos - sy * to.dh) * 32 / to.dh;
    // Dva susedna reda Y se mešaju po 4 piksela odjednom (širina H.264 slike je umnožak od 16)
    const uint32_t* a = reinterpret_cast<const uint32_t*>(yuv + sy * w);
    const uint32_t* b = sy + 1 < h ? a + w / 4 : a;
    for (int i = 0; i < w / 4; i++) {
      const uint32_t p = a[i], q = b[i];
      t_->row[i] = ((((p & 0xFF00FF) * (32 - f) + (q & 0xFF00FF) * f) >> 5) & 0xFF00FF) |
                   ((((p >> 8) & 0xFF00FF) * (32 - f) + ((q >> 8) & 0xFF00FF) * f) << 3 & 0xFF00FF00);
    }
    row[w] = row[w - 1];
    const uint8_t* u = U + (sy / 2) * (w / 2);
    const uint8_t* v = V + (sy / 2) * (w / 2);
    uint16_t* dst = to.fb + (to.dy + oy) * to.stride + to.dx;
    uint32_t x = 0;
    int last = -1;
    const uint16_t *r = R, *g = G, *bl = B;
    for (int ox = 0; ox < to.dw; ox++, x += step) {
      const uint32_t sx = x >> 16, fx = (x >> 11) & 31;
      if ((int)(sx >> 1) != last) {
        last = sx >> 1;
        const int cu = u[last] - 128, cv = v[last] - 128;
        r = R + ((351 * cv) >> 8);
        g = G - ((86 * cu + 179 * cv) >> 8);
        bl = B + ((443 * cu) >> 8);
      }
      const uint32_t y = (row[sx] * (32 - fx) + row[sx + 1] * fx) >> 5;
      dst[ox] = r[y] | g[y] | bl[y];
    }
  }
}

}  // namespace h264
