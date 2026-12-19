#ifndef OFFICE_SIGN_H
#define OFFICE_SIGN_H
#include <stdbool.h>
/* 7.07: HMAC-SHA256 of a text with the office's key, as 64 hex digits: the office page knows by it that a question
 * comes from a unit (as the AIO9 ESP32 units, SEC_OFFICE_CMD). The key is not in the sources: a release build takes
 * it from a file outside git (OFFICE_SECRETS, build.sh). False: this build has no key. */
bool office_sign(const char *text, char out[65]);
#endif
