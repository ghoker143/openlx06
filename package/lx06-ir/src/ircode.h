/* Xiaomi cloud IR codes (miIO.ir_play "code"): base64 of a heatshrink stream (lookahead 4 bits, window
 * 11-15 bits chosen from the "length" parameter as libir-agent-codec does) that expands to text: mark/space
 * durations in microseconds, comma separated, several codes separated by '|'. */
#pragma once
#include <stddef.h>
#include <stdint.h>

/* window bits for a "length" parameter (-1: absent) */
int ircode_window(int length);
/* decode a code to a NUL-terminated string (malloc'ed); NULL on error */
char *ircode_decode(const char *b64, int window);
/* encode text the way libir-agent-codec does (heatshrink window 11, lookahead 4, base64); malloc'ed */
char *ircode_encode(const char *text);
/* parse one code (up to '|' or the end) into durations; returns the count, *end points past it */
size_t ircode_parse(const char *s, const char **end, uint32_t *out, size_t max);
