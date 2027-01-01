#include "net/http_digest.h"

#include "util/crypto.h"

// Parametar iz zaglavlja: ime="vrednost" ili ime=vrednost (ime se poklapa celo, npr. nonce a ne cnonce)
static String param(const String& h, const char* name) {
  const size_t n = strlen(name);
  bool quoted = false;
  for (size_t i = 0; i < h.length(); i++) {
    if (h[i] == '"') quoted = !quoted;
    if (quoted || (i && h[i - 1] != ' ' && h[i - 1] != ',' && h[i - 1] != '\t')) continue;
    if (strncasecmp(h.c_str() + i, name, n) != 0) continue;
    size_t p = i + n;
    while (p < h.length() && h[p] == ' ') p++;
    if (p >= h.length() || h[p] != '=') continue;
    p++;
    while (p < h.length() && h[p] == ' ') p++;
    if (p < h.length() && h[p] == '"') {
      const int e = h.indexOf('"', p + 1);
      return e < 0 ? String() : h.substring(p + 1, e);
    }
    int e = h.indexOf(',', p);
    String v = h.substring(p, e < 0 ? h.length() : e);
    v.trim();
    return v;
  }
  return String();
}

void DigestAuth::setCredentials(const String& user, const String& pass) {
  user_ = user;
  pass_ = pass;
  reset();
}

void DigestAuth::reset() {
  nonce_ = "";
  nc_ = 0;
}

bool DigestAuth::challenge(const String& header) {
  if (strncasecmp(header.c_str(), "Digest ", 7) != 0) return false;
  const String h = header.substring(7);
  const String algo = param(h, "algorithm"), nonce = param(h, "nonce");
  const bool sha = algo.equalsIgnoreCase("SHA-256");
  if (nonce.isEmpty() || (algo.length() && !sha && !algo.equalsIgnoreCase("MD5"))) return false;
  if (ready() && !sha_ && sha) return true;  // MD5 je već izabran iz prethodnog zaglavlja
  nonce_ = nonce;
  nc_ = 0;
  sha_ = sha;
  algo_ = algo;
  realm_ = param(h, "realm");
  opaque_ = param(h, "opaque");
  const String qop = "," + param(h, "qop") + ",";
  qop_ = qop.indexOf(",auth,") >= 0 || qop.indexOf(" auth,") >= 0;
  return true;
}

String DigestAuth::hash(const String& s) const { return sha_ ? crypto::sha256Hex(s) : crypto::md5Hex(s); }

static String quoted(const String& s) {
  String o = "\"";
  for (size_t i = 0; i < s.length(); i++) {
    if (s[i] == '"' || s[i] == '\\') o += '\\';
    o += s[i];
  }
  return o + "\"";
}

String DigestAuth::header(const String& uri, String cnonce) {
  const String ha1 = hash(user_ + ":" + realm_ + ":" + pass_), ha2 = hash("GET:" + uri);
  String o = "Digest username=" + quoted(user_) + ", realm=" + quoted(realm_) + ", nonce=\"" + nonce_ + "\", uri=\"" + uri + "\"";
  if (qop_) {
    char nc[9];
    snprintf(nc, sizeof(nc), "%08lx", (unsigned long)++nc_);
    if (cnonce.isEmpty()) cnonce = crypto::randomAlnum(16);
    o += String(", qop=auth, nc=") + nc + ", cnonce=\"" + cnonce + "\", response=\"" +
         hash(ha1 + ":" + nonce_ + ":" + nc + ":" + cnonce + ":auth:" + ha2) + "\"";
  } else {
    o += ", response=\"" + hash(ha1 + ":" + nonce_ + ":" + ha2) + "\"";
  }
  if (opaque_.length()) o += ", opaque=\"" + opaque_ + "\"";
  if (algo_.length()) o += ", algorithm=" + algo_;
  return o;
}
