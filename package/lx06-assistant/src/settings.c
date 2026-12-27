/* What the web page may change of assistant.conf. Part of assistant.c. The page itself (lx06-admin) and lx06-agent
 * have no access to the file: they ask here.
 *
 *   {"op":"config"}                     {"op":"config","ok":true,"set":{"brain":"agent",..}}; of the key only whether
 *                                       there is one
 *   {"op":"config.set","set":{..}}      write these (null: back to the default) and start again
 *   {"op":"say","text":..,"with":{..}}  speak as it would be with these settings, without a substitute
 */
static const struct { const char *key, *def, *values; } settings[] = {
	{ "brain", "xiaomi", "xiaomi agent" },
	{ "wake.sound", "stock", "stock chime none" },
	{ "tts.provider", "xiaomi", "xiaomi wyoming openai" },
	{ "wyoming.tts", "", NULL }, { "wyoming.voice", "", NULL },
	{ "openai.url", "", NULL }, { "openai.key", "", NULL }, { "openai.model", "tts-1", NULL }, { "openai.voice", "alloy", NULL },
};
static void turn_send(struct core *c, int i, cJSON *m);
#define NSETTINGS (sizeof settings / sizeof *settings)

static int setting(const char *key)
{
	for (size_t i = 0; i < NSETTINGS; i++) if (!strcmp(settings[i].key, key)) return (int)i;
	return -1;
}

static int one_of(const char *v, const char *all)
{
	size_t n = strlen(v);
	for (const char *p = all; n && (p = strstr(p, v)); p += n)
		if ((p == all || p[-1] == ' ') && (!p[n] || p[n] == ' ')) return 1;
	return 0;
}

/* The settings with `set` in them. NULL: *error says why not. */
static struct config *settings_with(struct core *c, const cJSON *set, const char **error)
{
	*error = "The settings are missing.";
	if (!cJSON_IsObject(set)) return NULL;
	struct config *cfg = config_load(c->conf);
	char *url = strdup(config_get(cfg, "openai.url", "")), *key = strdup(config_get(cfg, "openai.key", ""));
	*error = cfg && url && key ? NULL : "There is no memory left.";
	const cJSON *x;
	cJSON_ArrayForEach(x, set) {
		int i = setting(x->string);
		const char *v = cJSON_IsNull(x) ? "" : cJSON_GetStringValue(x);
		if (*error) break;
		if (i < 0) *error = "There is no such setting.";
		else if (!v || strlen(v) > 500 || strpbrk(v, "\"\\") || (settings[i].values && *v && !one_of(v, settings[i].values)))
			*error = "A setting has a value that is not possible.";
		for (const char *p = v; p && *p; p++) if ((unsigned char)*p < 32) *error = "A setting has a value that is not possible.";
		if (!*error) config_put(cfg, x->string, *v ? v : settings[i].def);
	}
	/* whoever has the page must not be able to send a key they cannot read to a place of their own */
	if (!*error && *key && strcmp(url, config_get(cfg, "openai.url", "")) && !strcmp(key, config_get(cfg, "openai.key", "")))
		*error = "With a new address for the speech service, its key has to be entered again.";
	const char *p = *error ? "" : config_get(cfg, "tts.provider", "xiaomi");
	if ((!strcmp(p, "wyoming") && !*config_get(cfg, "wyoming.tts", "")) || (!strcmp(p, "openai") && !*config_get(cfg, "openai.url", "")))
		*error = "The address of the speech service is missing.";
	free(url);
	free(key);
	if (*error) { config_free(cfg); return NULL; }
	return cfg;
}

static void op_config(struct core *c, int i)
{
	cJSON *m = cJSON_CreateObject();
	cJSON_AddStringToObject(m, "op", "config");
	cJSON_AddBoolToObject(m, "ok", 1);
	cJSON *s = cJSON_AddObjectToObject(m, "set");
	for (size_t k = 0; k < NSETTINGS; k++) {
		const char *v = config_get(c->cfg, settings[k].key, settings[k].def);
		if (!strcmp(settings[k].key, "openai.key")) cJSON_AddBoolToObject(s, settings[k].key, *v != 0);
		else cJSON_AddStringToObject(s, settings[k].key, v);
	}
	turn_send(c, i, m);
}

static const char *op_config_set(struct core *c, const cJSON *q)
{
	const char *error;
	const cJSON *set = cJSON_GetObjectItem(q, "set"), *x;
	struct config *cfg = settings_with(c, set, &error);
	if (!cfg) return error;
	const char *keys[NSETTINGS], *vals[NSETTINGS];
	int n = 0;
	cJSON_ArrayForEach(x, set) {
		if (n == (int)NSETTINGS) break;
		const char *v = cJSON_GetStringValue(x);
		keys[n] = x->string;
		vals[n++] = v && *v ? v : NULL;
	}
	int r = config_write(c->conf, keys, vals, n);
	config_free(cfg);
	if (r) {
		fprintf(stderr, "settings: %s: %s\n", c->conf, strerror(errno));
		return "The settings could not be written. Is there a /data/lx06/assistant.conf?";
	}
	fprintf(stderr, "settings: changed, starting again\n");
	quit = 1;	/* once the answer is out; lx06-supervise starts us again */
	return NULL;
}

/* The voice that these settings mean. */
static const char *trial_voice(struct core *c, const cJSON *set)
{
	const char *error;
	struct config *cfg = settings_with(c, set, &error);
	if (!cfg) return error;
	const struct backend_ops *ops = voice_ops(config_get(cfg, "tts.provider", "xiaomi"));
	c->trial = (struct voice){ .ops = ops ? ops : c->ops, .be = ops ? ops->create(cfg, c->cb) : c->be };
	config_free(cfg);
	return c->trial.be ? NULL : "The speech service cannot be used.";
}

/* Not from within its own callbacks. */
static void trial_end(struct core *c)
{
	if (c->trial.be && c->trial.be != c->be) c->trial.ops->destroy(c->trial.be);
	c->trial.be = NULL;
}
