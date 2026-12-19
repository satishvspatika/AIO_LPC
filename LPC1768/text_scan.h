#ifndef TEXT_SCAN_H
#define TEXT_SCAN_H
/* A small sscanf (the C library's takes about 2 KB of flash). Only what this firmware uses:
 *   %d %u %x  with an optional width and 'l';  %c (one character);  %<width>s;
 *   a space in the format skips any white space;  any other character must match.
 * Returns the number of values read, -1 if the text ended before the first, as sscanf does. Numbers too
 * large for a long are held at its limit, as strtol does. Not done: "0x" in front of a %x number, %[ ],
 * %*, %n, %f, %s without a width (the compiler can't warn: text_scan_test.c checks every format used). */
int text_scan(const char *s, const char *fmt, ...) __attribute__((format(scanf, 2, 3)));
#endif
