/* key = value configuration (# comments), see assistant.conf. */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "backend.h"

struct entry { char *key, *val; };
struct config { struct entry *e; int n; };

static char *trim(char *s)
{
	while (isspace((unsigned char)*s)) s++;
	char *e = s + strlen(s);
	while (e > s && isspace((unsigned char)e[-1])) *--e = 0;
	return s;
}

struct config *config_load(const char *path)
{
	struct config *c = calloc(1, sizeof *c);
	FILE *f = path ? fopen(path, "r") : NULL;
	char line[1024];
	if (!c) return NULL;
	if (!f) return c;	/* defaults only */
	while (fgets(line, sizeof line, f)) {
		char *s = trim(line), *eq;
		if (!*s || *s == '#' || !(eq = strchr(s, '='))) continue;
		*eq = 0;
		char *k = trim(s), *v = trim(eq + 1);
		size_t vl = strlen(v);
		if (vl >= 2 && v[0] == '"' && v[vl - 1] == '"') { v[vl - 1] = 0; v++; }
		config_put(c, k, v);
	}
	fclose(f);
	return c;
}

void config_put(struct config *c, const char *key, const char *val)
{
	struct entry *ne = realloc(c->e, (c->n + 1) * sizeof *c->e);
	if (!ne) return;
	c->e = ne;
	c->e[c->n].key = strdup(key);
	c->e[c->n].val = strdup(val);
	c->n++;
}

int config_write(const char *path, const char *const *key, const char *const *val, int n)
{
	char tmp[512], line[1024], copy[1024];
	struct stat st;
	int done[32] = { 0 };
	FILE *in = fopen(path, "r"), *out = NULL;
	if (!in || n > 32 || fstat(fileno(in), &st) || snprintf(tmp, sizeof tmp, "%s.new", path) >= (int)sizeof tmp) goto fail;
	unlink(tmp);
	mode_t old = umask(077);
	out = fopen(tmp, "w");
	umask(old);
	/* there are secrets in it; its owner may not be us */
	if (!out || fchmod(fileno(out), st.st_mode & 0700) || (fchown(fileno(out), st.st_uid, st.st_gid) && geteuid() == 0)) goto fail;
	int whole = 1;	/* are we at the beginning of a line? */
	while (fgets(line, sizeof line, in)) {
		int begins = whole, hit = -1;
		whole = strchr(line, '\n') != NULL;
		snprintf(copy, sizeof copy, "%s", line);
		char *k = trim(copy), *eq = strchr(k, '=');
		if (begins && eq && *k != '#') {
			*eq = 0;
			k = trim(k);
			for (int i = 0; i < n; i++) if (!strcmp(k, key[i])) hit = i;
		}
		if (hit < 0) { fputs(line, out); continue; }
		if (!done[hit]++ && val[hit]) fprintf(out, "%s = %s\n", key[hit], val[hit]);
	}
	if (!whole) fputc('\n', out);
	for (int i = 0; i < n; i++) if (!done[i] && val[i]) fprintf(out, "%s = %s\n", key[i], val[i]);
	if (ferror(in) || ferror(out) || fflush(out) || fsync(fileno(out))) goto fail;
	fclose(in);
	in = NULL;
	if (fclose(out)) { out = NULL; goto fail; }
	out = NULL;
	if (rename(tmp, path)) goto fail;
	return 0;
fail:
	if (in) fclose(in);
	if (out) { fclose(out); unlink(tmp); }
	return -1;
}

const char *config_get(const struct config *c, const char *key, const char *def)
{
	for (int i = c ? c->n - 1 : -1; i >= 0; i--)	/* the last one wins */
		if (!strcmp(c->e[i].key, key)) return c->e[i].val;
	return def;
}

int config_int(const struct config *c, const char *key, int def)
{
	const char *v = config_get(c, key, NULL);
	return v && *v ? atoi(v) : def;
}

void config_free(struct config *c)
{
	if (!c) return;
	for (int i = 0; i < c->n; i++) { free(c->e[i].key); free(c->e[i].val); }
	free(c->e);
	free(c);
}
