#include "util/i18n.h"

#include <string.h>

#include <atomic>

namespace i18n {

static std::atomic<Lang> s_lang{Lang::En};

Lang lang() { return s_lang.load(std::memory_order_relaxed); }
void set(Lang l) { s_lang.store(l, std::memory_order_relaxed); }

const char* code(Lang l) { return l == Lang::Sr ? "sr" : "en"; }

String longDate(const struct tm& t) {
  static const char* const DAYS_SR[] = {"Nedelja", "Ponedeljak", "Utorak", "Sreda", "Četvrtak", "Petak", "Subota"};
  static const char* const MONTHS_SR[] = {"januar", "februar", "mart",     "april",   "maj",      "jun",
                                          "jul",    "avgust",  "septembar", "oktobar", "novembar", "decembar"};
  static const char* const DAYS_EN[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
  static const char* const MONTHS_EN[] = {"January", "February", "March",     "April",   "May",      "June",
                                          "July",    "August",   "September", "October", "November", "December"};
  char buf[48];
  if (en())  // "Sunday, November 23"
    snprintf(buf, sizeof(buf), "%s, %s %d", DAYS_EN[t.tm_wday], MONTHS_EN[t.tm_mon], t.tm_mday);
  else  // "Nedelja, 23. novembar"
    snprintf(buf, sizeof(buf), "%s, %d. %s", DAYS_SR[t.tm_wday], t.tm_mday, MONTHS_SR[t.tm_mon]);
  return buf;
}

bool parse(const char* c, Lang& out) {
  if (!c) return false;
  if (!strcmp(c, "sr")) {
    out = Lang::Sr;
    return true;
  }
  if (!strcmp(c, "en")) {
    out = Lang::En;
    return true;
  }
  return false;
}

}  // namespace i18n
