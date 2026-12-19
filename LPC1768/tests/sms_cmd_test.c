/* Host test for sms_cmd.c: cc -I.. sms_cmd_test.c ../sms_cmd.c */
#include "sms_cmd.h"
#include <stdio.h>
#include <string.h>

static int s_fail;
#define T(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); s_fail++; } } while (0)

static sms_cmd_t P(const char *body, const char *want_arg)
{
    char arg[96];
    sms_cmd_t c = sms_cmd_parse(body, arg, sizeof(arg));
    if (want_arg && strcmp(arg, want_arg) != 0) {
        printf("FAIL arg for \"%s\": got \"%s\" want \"%s\"\n", body, arg, want_arg);
        s_fail++;
    }
    return c;
}

int main(void)
{
    /* ESP32 form, any case, with or without = */
    T(P("VARSHA GET_STATUS", "") == SMS_CMD_GET_STATUS);
    T(P("varsha get_gps\r\n", "") == SMS_CMD_GET_GPS);
    T(P("VARSHA SET_STN_ID 1903", "1903") == SMS_CMD_SET_STN_ID);
    T(P("VARSHA SET_STN_ID=001903", "001903") == SMS_CMD_SET_STN_ID);
    T(P("VARSHA SET_STATION_ID 00001923", "00001923") == SMS_CMD_SET_STN_ID);
    T(P("VARSHA SET_TIME 2026-11-13 10:45:00", "2026-11-13 10:45:00") == SMS_CMD_SET_TIME);
    T(P("VARSHA SET_SERVER_2 host=devhlt.spatika.net;port=80;path=/tws_gprs", "host=devhlt.spatika.net;port=80;path=/tws_gprs") == SMS_CMD_SET_SERVER_2);
    T(P("VARSHA SET_SERVER_MODE 2", "2") == SMS_CMD_SET_SERVER_MODE);
    T(P("VARSHA ADD_NUM 9741391102", "9741391102") == SMS_CMD_ADD_NUM);
    T(P("VARSHA GET_CONFIG", "") == SMS_CMD_GET_CONFIG);
    T(P("VARSHA STOP", "") == SMS_CMD_STOP);
    T(P("varsha resume", "") == SMS_CMD_RESUME);
    T(P("VARSHA STOP_SENDING", "") == SMS_CMD_STOP);
    T(P("VARSHA STOPX", NULL) == SMS_CMD_UNKNOWN);
    T(P("VARSHA ERASE_DATA 1903", "1903") == SMS_CMD_ERASE_DATA);
    T(sms_cmd_needs_office(SMS_CMD_ERASE_DATA));
    /* OTA server */
    T(P("VARSHA SET_OTA_SERVER 187.127.175.183", "187.127.175.183") == SMS_CMD_SET_OTA_SERVER);
    T(P("varsha ota_server=ota.example.net 8080", "ota.example.net 8080") == SMS_CMD_SET_OTA_SERVER);
    T(sms_cmd_needs_office(SMS_CMD_SET_OTA_SERVER));
    {
        char h[44]; uint16_t port = 0; bool off = true;
        T(sms_parse_ota_server("187.127.175.183", h, sizeof(h), &port, &off) && !off && port == 80 && !strcmp(h, "187.127.175.183"));
        T(sms_parse_ota_server("ota.example.net 8080", h, sizeof(h), &port, &off) && port == 8080 && !strcmp(h, "ota.example.net"));
        T(sms_parse_ota_server("ota-1.example.net:81", h, sizeof(h), &port, &off) && port == 81 && !strcmp(h, "ota-1.example.net"));
        T(sms_parse_ota_server("off", h, sizeof(h), &port, &off) && off);
        T(sms_parse_ota_server("DEFAULT", h, sizeof(h), &port, &off) && off);
        T(!sms_parse_ota_server("", h, sizeof(h), &port, &off));
        T(!sms_parse_ota_server("localhost", h, sizeof(h), &port, &off));           /* No dot */
        T(!sms_parse_ota_server("a.b/path", h, sizeof(h), &port, &off));
        T(!sms_parse_ota_server("a.b 0", h, sizeof(h), &port, &off));
        T(!sms_parse_ota_server("a.b 70000", h, sizeof(h), &port, &off));
        T(!sms_parse_ota_server("a.b 80x", h, sizeof(h), &port, &off));
        T(!sms_parse_ota_server("a.b:", h, sizeof(h), &port, &off));
        T(!sms_parse_ota_server("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.com", h, sizeof(h), &port, &off));  /* 46 > 43 */
    }
    T(sms_cmd_needs_office(SMS_CMD_STOP) && sms_cmd_needs_office(SMS_CMD_RESUME));
    T(P("VARSHA SEND_FTP_DAILY_DATA", NULL) == SMS_CMD_UNKNOWN);
    T(P("VARSHA", NULL) == SMS_CMD_UNKNOWN);
    /* Older LPC form */
    T(P("#STATUS", "") == SMS_CMD_GET_STATUS);
    T(P("#STAT", "") == SMS_CMD_GET_STATUS);
    T(P("#GPS", "") == SMS_CMD_GET_GPS);
    T(P("GET_GPS", "") == SMS_CMD_GET_GPS);
    T(P("#TIME=20261113104500", "20261113104500") == SMS_CMD_SET_TIME);
    T(P("#SET_TIME=20261113104500\r\n", "20261113104500") == SMS_CMD_SET_TIME);
    T(P("#STN_ID=1903", "1903") == SMS_CMD_SET_STN_ID);
    /* Not commands */
    T(P("Hello, recharge offer", NULL) == SMS_CMD_NONE);
    T(P("", NULL) == SMS_CMD_NONE);
    T(P("#STATUSX", NULL) == SMS_CMD_UNKNOWN);   /* Whole words only */

    T(!sms_cmd_needs_office(SMS_CMD_GET_STATUS) && !sms_cmd_needs_office(SMS_CMD_GET_GPS) && !sms_cmd_needs_office(SMS_CMD_GET_CONFIG));
    T(sms_cmd_needs_office(SMS_CMD_SET_TIME) && sms_cmd_needs_office(SMS_CMD_SET_STN_ID) && sms_cmd_needs_office(SMS_CMD_ADD_NUM));

    char n[11];
    T(sms_number_last10("+919980945474", n) && strcmp(n, "9980945474") == 0);
    T(sms_number_last10("09980945474", n) && strcmp(n, "9980945474") == 0);
    T(!sms_number_last10("12345", n));
    T(sms_one_number("9980945474", n) && strcmp(n, "9980945474") == 0);
    T(sms_one_number("+91 99809-45474", n) && strcmp(n, "9980945474") == 0);
    T(sms_one_number("09980945474", n) && strcmp(n, "9980945474") == 0);
    T(!sms_one_number("9980945474 2", n) && !sms_one_number("9980945474 9480012345", n) && !sms_one_number("998094547", n));
    T(!sms_one_number("", n) && !sms_one_number("99809x45474", n) && !sms_one_number("9980945474+", n));
    {
        sms_seen_t h; bool ch = false;
        sms_seen_clear(&h);
        const char *a = "+919980945474";
        sms_seen_repeat(&h, a, "26/12/19,10:05:00+22", "x", &ch);
        T(sms_seen_in_hour(&h, a, "26/12/19,10:05:00+22") == 1);
        sms_seen_repeat(&h, "+919480012345", "26/12/19,10:06:00+22", "x", &ch);
        sms_seen_repeat(&h, a, "26/12/19,10:59:00+22", "y", &ch);
        T(sms_seen_in_hour(&h, a, "26/12/19,10:59:00+22") == 2);
        sms_seen_repeat(&h, a, "26/12/19,11:01:00+22", "z", &ch);
        T(sms_seen_in_hour(&h, a, "26/12/19,11:01:00+22") == 1 && sms_seen_in_hour(&h, "VM-AIRTEL", "26/12/19,11:01:00+22") == 0);
    }
    T(sms_number_same("+919980945474", "9980945474"));
    T(!sms_number_same("+919980945475", "9980945474"));
    T(!sms_number_same("AIRTEL", "9980945474"));

    char ts[15];
    T(sms_parse_time("20261113104500", ts) && strcmp(ts, "20261113104500") == 0);
    T(sms_parse_time("2026-11-13 10:45:00", ts) && strcmp(ts, "20261113104500") == 0);
    T(!sms_parse_time("2026111310450", ts));
    T(!sms_parse_time("20261313104500", ts));
    T(!sms_parse_time("20261113254500", ts));
    T(!sms_parse_time("2026111310450X", ts));
    T(!sms_parse_time("20001113104500", ts));

    char id[12];
    T(sms_parse_station_id("1903", 6, id, sizeof(id)) && strcmp(id, "001903") == 0);
    T(sms_parse_station_id("001903", 6, id, sizeof(id)) && strcmp(id, "001903") == 0);
    T(sms_parse_station_id("1923", 8, id, sizeof(id)) && strcmp(id, "00001923") == 0);
    T(!sms_parse_station_id("1234567", 6, id, sizeof(id)));
    T(!sms_parse_station_id("000000", 6, id, sizeof(id)));
    T(!sms_parse_station_id("19A3", 6, id, sizeof(id)));
    T(!sms_parse_station_id("", 6, id, sizeof(id)));

    char host[48], path[64], key[20];
    uint16_t port = 0;
    bool off = true;
    T(sms_parse_server2("host=devhlt.spatika.net;port=8085;path=/tws_gprs;key=abc", host, sizeof(host), &port, path, sizeof(path), key, sizeof(key), &off));
    T(!off && strcmp(host, "devhlt.spatika.net") == 0 && port == 8085 && strcmp(path, "/tws_gprs") == 0 && strcmp(key, "abc") == 0);
    T(sms_parse_server2("path=/x;host=1.2.3.4", host, sizeof(host), &port, path, sizeof(path), key, sizeof(key), &off));
    T(port == 80 && key[0] == '\0' && strcmp(host, "1.2.3.4") == 0);
    T(sms_parse_server2("off", host, sizeof(host), &port, path, sizeof(path), key, sizeof(key), &off) && off && host[0] == '\0');
    T(!sms_parse_server2("host=a.b;path=nopath", host, sizeof(host), &port, path, sizeof(path), key, sizeof(key), &off));
    T(!sms_parse_server2("host=a.b;path=/x;port=70000", host, sizeof(host), &port, path, sizeof(path), key, sizeof(key), &off));
    T(!sms_parse_server2("path=/x", host, sizeof(host), &port, path, sizeof(path), key, sizeof(key), &off));
    char longhost[80];
    memset(longhost, 'a', 60); longhost[60] = '\0';
    char arg[120];
    snprintf(arg, sizeof(arg), "host=%s;path=/x", longhost);
    T(!sms_parse_server2(arg, host, sizeof(host), &port, path, sizeof(path), key, sizeof(key), &off));

    char out[200];
    T(sms_payload_with_key("stn_no=001903&rec_time=x&key=climate4pTWS", "NEW", out, sizeof(out)) && strcmp(out, "stn_no=001903&rec_time=x&key=NEW") == 0);
    T(sms_payload_with_key("a=1&key=pse2420&b=2", "K", out, sizeof(out)) && strcmp(out, "a=1&key=K&b=2") == 0);
    T(sms_payload_with_key("{\"StnNo\":\"1\",\"ApiKey\":\"bmsk1234\"}", "zz", out, sizeof(out)) && strcmp(out, "{\"StnNo\":\"1\",\"ApiKey\":\"zz\"}") == 0);
    T(!sms_payload_with_key("no key here", "zz", out, sizeof(out)));
    T(!sms_payload_with_key("a=1&key=x", "zz", out, 5));

    long age = 0;
    T(sms_age_minutes("26/11/13,12:16:17+22", "20261113123000", &age) && age == 14);
    T(sms_age_minutes("26/11/12,12:30:00+22", "20261113123000", &age) && age == 1440);
    T(sms_age_minutes("26/02/28,23:50:00+22", "20260301001000", &age) && age == 20);
    T(sms_age_minutes("25/12/31,23:59:00+22", "20260101000100", &age) && age == 2);
    T(sms_age_minutes("26/11/13,12:40:00+22", "20261113123000", &age) && age == -10);
    T(!sms_age_minutes("garbage", "20261113123000", &age));
    T(!sms_age_minutes("26/11/13,12:16:17+22", "20001113123000", &age));
    T(!sms_age_minutes("26/11/13,12:16:17+22", "", &age));

    char u[64];
    strcpy(u, "00560041005200530048004100200047004500540053");
    T(sms_decode_ucs2(u) && strcmp(u, "VARSHA GETS") == 0);
    strcpy(u, "005600410052\r\n");
    T(sms_decode_ucs2(u) && strcmp(u, "VAR") == 0);
    strcpy(u, "0C950C96");             /* Kannada: left as it is */
    T(!sms_decode_ucs2(u) && strcmp(u, "0C950C96") == 0);
    strcpy(u, "VARSHA GET_STATUS");
    T(!sms_decode_ucs2(u));
    strcpy(u, "1234");                 /* Too short to be a command */
    T(!sms_decode_ucs2(u));
    strcpy(u, "12345678");             /* Hex but not 00xx */
    T(!sms_decode_ucs2(u));

    /* v6.9.55: repeats delivered by the network (Airtel, 001903, 14 Nov) */
    sms_seen_t seen;
    bool ch = false;
    sms_seen_clear(&seen);
    T(!sms_seen_repeat(&seen, "+919980052058", "26/11/14,09:19:02+22", "VARSHA GET_GPS", &ch) && ch);
    T(sms_seen_repeat(&seen, "+919980052058", "26/11/14,09:19:02+22", "VARSHA GET_GPS\r\n", &ch));  /* Same, line end */
    T(!sms_seen_repeat(&seen, "+919980052058", "26/11/14,09:33:04+22", "VARSHA GET_NUM", &ch));
    T(!sms_seen_repeat(&seen, "+919980052058", "26/11/14,09:33:30+22", "VARSHA GET_GPS", &ch));
    T(sms_seen_repeat(&seen, "+919980052058", "26/11/14,09:33:30+22", "VARSHA GET_GPS", &ch));    /* Again */
    T(sms_seen_repeat(&seen, "+919980052058", "26/11/14,09:19:02+22", "VARSHA GET_GPS", &ch));    /* Repeat of an older one */
    T(!sms_seen_repeat(&seen, "+919980052058", "26/11/14,08:40:00+22", "VARSHA GET_NUM", &ch));   /* Late but genuine: runs */
    T(!sms_seen_repeat(&seen, "+919980052058", "26/11/14,09:33:30+22", "VARSHA GET_STATUS", &ch)); /* Same second, other text */
    T(!sms_seen_repeat(&seen, "9108052058", "26/11/14,09:19:02+22", "VARSHA GET_GPS", &ch));      /* Other sender */
    ch = false;
    T(!sms_seen_repeat(&seen, "+919980052058", "", "VARSHA GET_GPS", &ch) && !ch);                 /* No stamp: run */
    T(!sms_seen_repeat(&seen, "ADVERT", "26/11/14,09:19:02+22", "x", &ch) && !ch);                 /* No number */
    char st[SMS_SEEN_TEXT_LEN + 8];
    T(sms_seen_format(&seen, st, sizeof(st)) == SMS_SEEN_TEXT_LEN);
    sms_seen_t back;
    sms_seen_parse(&back, st);
    T(sms_seen_repeat(&back, "+919980052058", "26/11/14,09:33:30+22", "VARSHA GET_STATUS", &ch));
    T(sms_seen_repeat(&back, "9108052058", "26/11/14,09:19:02+22", "VARSHA GET_GPS", &ch));
    T(!sms_seen_repeat(&back, "9108052058", "26/11/14,10:00:00+22", "VARSHA GET_GPS", &ch));
    sms_seen_parse(&back, "garbage\r\n12345\r\n");
    T(!sms_seen_repeat(&back, "9108052058", "26/11/14,09:19:02+22", "VARSHA GET_GPS", &ch));
    /* Full table: the oldest stamp makes room */
    sms_seen_clear(&seen);
    char nb[16];
    for (int i = 0; i < SMS_SEEN_MAX; i++) {
        snprintf(nb, sizeof(nb), "98000000%02d", i);
        char tsb[24];
        snprintf(tsb, sizeof(tsb), "26/11/14,10:%02d:00+22", 10 + i);
        T(!sms_seen_repeat(&seen, nb, tsb, "A", &ch));
    }
    T(!sms_seen_repeat(&seen, "9899999999", "26/11/14,11:00:00+22", "A", &ch));
    T(sms_seen_repeat(&seen, "9800000005", "26/11/14,10:15:00+22", "A", &ch));    /* Kept */
    T(sms_seen_repeat(&seen, "9899999999", "26/11/14,11:00:00+22", "A", &ch));    /* The newest, kept */
    T(!sms_seen_repeat(&seen, "9800000000", "26/11/14,10:10:00+22", "A", &ch));   /* Oldest, made room: runs again */

    /* v7.06: a UCS2 message longer than the store is decoded on the way in, not cut */
    {
        const char *long_cmd = "VARSHA SET_SERVER_2 host=rtdas1.example.net;port=80;path=/a";
        char hex[400] = "", out[168], small[20];
        size_t o = 0;
        for (const char *p = long_cmd; *p; p++) o += (size_t)snprintf(hex + o, sizeof(hex) - o, "%04X", (unsigned)*p);
        T(o > sizeof(out));
        snprintf(hex + o, sizeof(hex) - o, "\r\n\r\n");
        sms_copy_body(out, sizeof(out), hex, strlen(hex));
        T(strcmp(out, long_cmd) == 0);
        sms_copy_body(small, sizeof(small), hex, strlen(hex));      /* Never past the end */
        T(strlen(small) == sizeof(small) - 1 && strncmp(small, long_cmd, sizeof(small) - 1) == 0);
        sms_copy_body(out, sizeof(out), "VARSHA STOP\r\n", 13);      /* Fits: as it came */
        T(strcmp(out, "VARSHA STOP\r\n") == 0);
        sms_copy_body(small, sizeof(small), "plain text longer than that", 27);
        T(strcmp(small, "plain text longer t") == 0);
        T(sms_has_keyword("hi varsha GET_X") && !sms_has_keyword("Win big! Use code #DIWALI"));
    }

    printf(s_fail ? "FAILED: %d\n" : "ALL PASS\n", s_fail);
    return s_fail != 0;
}
