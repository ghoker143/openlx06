#define _GNU_SOURCE
#include "keys.h"
#include <libgen.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void bt_addr_str(const uint8_t a[6], char out[18])
{
	snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", a[5], a[4], a[3], a[2], a[1], a[0]);
}

int bt_addr_parse(const char *s, uint8_t a[6])
{
	unsigned v[6];
	int n = 0;
	if (sscanf(s, "%2x:%2x:%2x:%2x:%2x:%2x%n", &v[5], &v[4], &v[3], &v[2], &v[1], &v[0], &n) != 6 || n != 17 || s[17])
		return -1;
	for (int i = 0; i < 6; i++) a[i] = (uint8_t)v[i];
	return 0;
}

int keys_find(const struct bt_dev *d, int n, const uint8_t addr[6])
{
	for (int i = 0; i < n; i++)
		if (!memcmp(d[i].addr, addr, 6)) return i;
	return -1;
}

int keys_remove(struct bt_dev *d, int n, const uint8_t addr[6])
{
	int i = keys_find(d, n, addr);
	if (i < 0) return n;
	memmove(d + i, d + i + 1, (size_t)(n - i - 1) * sizeof *d);
	return n - 1;
}

int keys_put(struct bt_dev *d, int n, const struct bt_dev *x)
{
	struct bt_dev copy = *x;
	n = keys_remove(d, n, x->addr);
	if (n == BT_MAX_DEVICES) n--;	/* forget the least recent */
	memmove(d + 1, d, (size_t)n * sizeof *d);
	d[0] = copy;
	return n + 1;
}

int keys_load(const char *path, struct bt_dev *d, int max)
{
	FILE *f = fopen(path, "r");
	if (!f) return 0;
	char line[256];
	int n = 0;
	while (n < max && fgets(line, sizeof line, f)) {
		line[strcspn(line, "\n")] = 0;
		char addr[18], hex[33];
		unsigned kt, pl;
		int off = 0;
		if (sscanf(line, "%17s %u %u %32s %n", addr, &kt, &pl, hex, &off) < 4 || strlen(hex) != 32 || kt > 8 ||
		    pl > 16)
			continue;
		struct bt_dev x = { .key_type = (uint8_t)kt, .pin_len = (uint8_t)pl };
		if (bt_addr_parse(addr, x.addr)) continue;
		int bad = 0;
		for (int i = 0; i < 16; i++) {
			unsigned b;
			if (sscanf(hex + 2 * i, "%2x", &b) != 1) bad = 1;
			x.key[i] = (uint8_t)b;
		}
		if (bad || keys_find(d, n, x.addr) >= 0) continue;
		if (off) snprintf(x.name, sizeof x.name, "%s", line + off);
		d[n++] = x;
	}
	fclose(f);
	return n;
}

int keys_save(const char *path, const struct bt_dev *d, int n)
{
	char dir[256], tmp[300];
	snprintf(dir, sizeof dir, "%s", path);
	mkdir(dirname(dir), 0700);
	snprintf(tmp, sizeof tmp, "%s.XXXXXX", path);
	int fd = mkstemp(tmp);	/* 0600 */
	if (fd < 0) return -1;
	FILE *f = fdopen(fd, "w");
	int bad = !f;
	for (int i = 0; f && i < n; i++) {
		char a[18];
		bt_addr_str(d[i].addr, a);
		fprintf(f, "%s %u %u ", a, d[i].key_type, d[i].pin_len);
		for (int k = 0; k < 16; k++) fprintf(f, "%02x", d[i].key[k]);
		/* names come from the air: keep them on one line */
		char name[64];
		snprintf(name, sizeof name, "%s", d[i].name);
		for (char *c = name; *c; c++)
			if (*c == '\n' || *c == '\r') *c = ' ';
		fprintf(f, " %s\n", name);
	}
	if (f && (fflush(f) || fsync(fileno(f)))) bad = 1;
	if (f ? fclose(f) : (close(fd), 1)) bad = 1;
	if (bad || rename(tmp, path)) {
		unlink(tmp);
		return -1;
	}
	return 0;
}
