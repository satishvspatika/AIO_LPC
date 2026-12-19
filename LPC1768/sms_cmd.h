#ifndef SMS_CMD_H
#define SMS_CMD_H
/* SMS commands (v6.9.41). Pure text handling, no modem or flash: host-tested (tests/sms_cmd_test.c).
 *
 *   VARSHA <CMD> [value]      as the ESP32 fleet (VARSHA GET_STATUS, VARSHA SET_STN_ID 001903)
 *   VARSHA <CMD>=<value>
 *   #<CMD>[=value]            the LPC units' older form (#STATUS, #GPS, #TIME=20261113104500)
 *
 * GET_ commands are answered to any sender. SET_ and number-list commands only from office numbers. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    SMS_CMD_NONE = 0,       /* No command in the message: ignored */
    SMS_CMD_UNKNOWN,        /* Keyword or # present, command not known: answered with the list */
    SMS_CMD_GET_STATUS,
    SMS_CMD_GET_GPS,
    SMS_CMD_GET_CONFIG,
    SMS_CMD_GET_NUM,
    SMS_CMD_SET_TIME,
    SMS_CMD_SET_STN_ID,
    SMS_CMD_SET_SERVER_2,
    SMS_CMD_SET_SERVER_MODE,
    SMS_CMD_ADD_NUM,
    SMS_CMD_DEL_NUM,
    SMS_CMD_STOP,           /* Stop all HTTP sends (junk values): records kept on the card */
    SMS_CMD_RESUME,
    SMS_CMD_ERASE_DATA,     /* ERASE_DATA <station ID>: the ID guards against a message for another unit */
    SMS_CMD_SET_OTA_SERVER  /* SET_OTA_SERVER <host> [port], or OFF for the built-in one */
} sms_cmd_t;

/* "host", "host port" or "host:port" (port 80 if not given) for SET_OTA_SERVER. *off for "OFF" or
 * "DEFAULT": back to the address built in. The host is letters, digits, dots and hyphens with a dot. */
bool sms_parse_ota_server(const char *arg, char *host, size_t host_size, uint16_t *port, bool *off);

/* Finds the command in a message body. arg gets the value (trimmed, may be empty). */
sms_cmd_t sms_cmd_parse(const char *body, char *arg, size_t arg_size);

/* Commands that change something: only from office numbers */
bool sms_cmd_needs_office(sms_cmd_t cmd);

/* The last 10 digits of a phone number ("+919980945474" -> "9980945474"). False if fewer than 10. */
bool sms_number_last10(const char *number, char out[11]);

/* 7.07: a number typed for ADD_NUM / DEL_NUM: exactly one Indian mobile number (10 digits, with 0, 91 or +91 in
 * front, spaces and hyphens allowed). "9980945474 2" took the last 10 of all its digits. */
bool sms_one_number(const char *arg, char out[11]);

/* Both numbers have the same last 10 digits */
bool sms_number_same(const char *a, const char *b);

/* "20261113104500" (also with - : space T separators): out gets 14 digits. Range checked here; the
 * caller still checks it is a believable time. */
bool sms_parse_time(const char *arg, char out[15]);

/* Station ID of 1 to digits digits, not all zeros; out gets it zero-padded to digits */
bool sms_parse_station_id(const char *arg, int digits, char *out, size_t out_size);

/* "host=rtdas.x.net;port=80;path=/a/b;key=abc" (any order, port 1-65535, host and path needed).
 * "OFF" or "NONE": clears server 2 (host empty). */
bool sms_parse_server2(const char *arg, char *host, size_t host_size, uint16_t *port,
                       char *path, size_t path_size, char *key, size_t key_size, bool *off);

/* A payload with its key replaced: "&key=..." (form) or "\"ApiKey\":\"...\"" (JSON). False (out
 * unchanged) if the payload has no key or out is too small. */
bool sms_payload_with_key(const char *payload, const char *key, char *out, size_t out_size);

/* Minutes from an SMS centre time stamp ("26/11/13,12:16:17+22", local time as sent by the network)
 * to the unit's time (YYYYMMDDhhmmss). False if either can't be read. Negative: the SMS is "newer". */
bool sms_age_minutes(const char *sms_ts, const char *now14, long *out_minutes);

/* A body sent as UCS2 shows as hex in text mode ("0056004100520053...": VARS...). Decoded in place to
 * plain text when every character is plain ASCII; anything else is left as it is. True if decoded. */
bool sms_decode_ucs2(char *body);

/* v7.06: a message's text into out. One in UCS2 (hex, up to 280 characters) that does not fit is decoded
 * on the way: cut short it could not be decoded and the command was dropped. */
void sms_copy_body(char *out, size_t size, const char *src, size_t len);
/* v7.06: the text has the word VARSHA (not just a '#', as an advert may) */
bool sms_has_keyword(const char *body);

/* ---- Messages the network delivers twice (v6.9.55) ----
 * An SMS centre that gets no delivery acknowledgement sends the same message again later, with the
 * same centre time stamp (Airtel, 001903, 14 Nov: three commands answered twice, up to 66 min apart).
 * A repeat is the same sender (last 10 digits), stamp and text as one of the last SMS_SEEN_MAX messages
 * handled. Only exact matches: a late but genuine older message still runs. Fixed-length text for a
 * state file. */
#define SMS_SEEN_MAX       10
#define SMS_SEEN_LINE_LEN  35   /* "NNNNNNNNNN YY/MM/DD,hh:mm:ss CCCC\r\n" */
#define SMS_SEEN_TEXT_LEN  (SMS_SEEN_MAX * SMS_SEEN_LINE_LEN)
typedef struct {
    char num[11];      /* Sender's last 10 digits, "" = free */
    char ts[18];       /* SMS centre stamp "yy/MM/dd,hh:mm:ss" */
    uint16_t body_sum; /* Of the message's text */
} sms_seen_entry_t;
typedef struct {
    sms_seen_entry_t e[SMS_SEEN_MAX];
} sms_seen_t;

void sms_seen_clear(sms_seen_t *s);
void sms_seen_parse(sms_seen_t *s, const char *text);
/* Always SMS_SEEN_TEXT_LEN characters (written over the old file in place). Returns the length. */
int sms_seen_format(const sms_seen_t *s, char *out, size_t size);
/* True if this message was handled before. Otherwise notes it (true in *changed) and returns false.
 * No usable number or stamp: never a repeat, nothing noted. */
bool sms_seen_repeat(sms_seen_t *s, const char *from, const char *ts, const char *body, bool *changed);

/* 7.07: how many messages of this sender are noted with a stamp in the same hour as ts (the one at hand included) */
int sms_seen_in_hour(const sms_seen_t *s, const char *from, const char *ts);

#endif /* SMS_CMD_H */
