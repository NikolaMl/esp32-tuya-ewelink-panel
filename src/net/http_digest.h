#pragma once
#include <Arduino.h>

// HTTP Digest prijava (RFC 7616: MD5 ili SHA-256, qop=auth). Dahua ne prihvata drugačije, a lozinka
// tako nikad ne ide kroz mrežu. Basic se namerno ne podržava (slao bi lozinku otvoreno).
class DigestAuth {
 public:
  void setCredentials(const String& user, const String& pass);
  // Vrednost zaglavlja WWW-Authenticate; false = nije Digest ili nepodržan algoritam.
  // Kad ih server pošalje više, MD5 ima prednost (radi na svim modelima).
  bool challenge(const String& header);
  bool ready() const { return nonce_.length() > 0; }
  void reset();
  bool reusable = true;  // false = server je odbio već korišćen nonce: za svaki zahtev traži novi
  // Vrednost zaglavlja Authorization za GET
  String header(const String& uri, String cnonce = String());  // cnonce zadaje samo selftest

 private:
  String hash(const String& s) const;
  String user_, pass_, realm_, nonce_, opaque_, algo_;
  bool sha_ = false, qop_ = false;
  uint32_t nc_ = 0;
};
