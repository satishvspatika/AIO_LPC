// v7.06 (user, 17 Dec 2026: "any other gaps like this?"): the office server's address changed from the office
// (SET_OTA_SERVER). A wrong one cut the unit off from the office page, commands and updates both, and only an SMS
// could undo it. Now, when the new address does not answer, the built-in office is asked too:
//   an address that never answered, OSRV_NEW tries: the built-in one is asked in turn with it, and once that one
//   answers the new address is dropped
//   an address that did answer before, OSRV_WORKED tries in a row: in turn too, but it is kept, and tried again
// The same file as the ESP32 units' (AIO9 7.06). LPC: the counts are kept in OTASRV.DAT (ota.c), as the board is
// off between slots. Host test: tests/ota_test.c
#ifndef OFFICE_SRV_H
#define OFFICE_SRV_H
#include <stdbool.h>
#include <stdint.h>

#define OSRV_NEW 4
#define OSRV_WORKED 12

typedef struct {
  uint16_t misses;   // tries in a row without an answer from the set address
  uint8_t builtin_ok; // the built-in office answered the last time it was asked instead
} osrv_t;

static inline uint16_t osrv_limit(bool worked) { return worked ? OSRV_WORKED : OSRV_NEW; }

// This try goes to the built-in office, not to the set address
static inline bool osrv_builtin_turn(const osrv_t *o, bool worked) {
  const uint16_t limit = osrv_limit(worked);
  if (o->misses < limit) return false;
  const uint16_t k = o->misses - limit;
  return o->builtin_ok ? (k % 8 != 7) : (k % 2 == 0); // built-in first; once it answers, the set one every 8th try
}

enum { OSRV_NOTHING = 0, OSRV_MARK_WORKED, OSRV_ASK_BUILTIN, OSRV_DROP };
// After a try. MARK_WORKED: the set address answered for the first time. ASK_BUILTIN: from now on the built-in one
// too. DROP: forget the set address.
static inline int osrv_note(osrv_t *o, bool worked, bool was_builtin, bool ok) {
  if (!was_builtin && ok) {
    o->misses = 0;
    o->builtin_ok = 0;
    return worked ? OSRV_NOTHING : OSRV_MARK_WORKED;
  }
  if (o->misses < 60000) o->misses++;
  else o->misses = osrv_limit(worked);
  if (was_builtin) {
    o->builtin_ok = ok;
    return ok && !worked ? OSRV_DROP : OSRV_NOTHING;
  }
  return o->misses == osrv_limit(worked) ? OSRV_ASK_BUILTIN : OSRV_NOTHING;
}
#endif
