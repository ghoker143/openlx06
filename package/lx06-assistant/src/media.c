/* The music queue: AudioPlayer.* directives, the App's and the local clients' playback control.
 * Part of assistant.c. media_player.c plays one stream at a time; everything about "next" is here. */

static int media_active(enum media_state s)
{
	return s == MEDIA_LOADING || s == MEDIA_PLAYING || s == MEDIA_PAUSED;
}

static int media_mode_of(const cJSON *p)
{
	const cJSON *v = cJSON_GetObjectItem(p, "play_mode");
	if (cJSON_IsNumber(v)) return v->valueint >= 0 && v->valueint <= 3 ? v->valueint : 0;
	const char *s = cJSON_GetStringValue(v);
	if (!s) return 0;
	if (!strcasecmp(s, "SINGLE") || !strcasecmp(s, "SINGLE_LOOP") || !strcasecmp(s, "REPEAT_ONE")) return 1;
	if (!strcasecmp(s, "REPEAT") || !strcasecmp(s, "LIST_LOOP") || !strcasecmp(s, "REPEAT_ALL")) return 2;
	if (!strcasecmp(s, "SHUFFLE") || !strcasecmp(s, "RANDOM")) return 3;
	return 0;
}

static int media_source_ok(const struct media_source *s)
{
	size_t n = strlen(s->uri);
	if (n >= sizeof s->uri - 1 || (strncmp(s->uri, "http://", 7) && strncmp(s->uri, "https://", 8))) return 0;
	for (size_t i = 0; i < n; i++)
		if ((unsigned char)s->uri[i] < 0x21 || (unsigned char)s->uri[i] > 0x7e || s->uri[i] == '"' || s->uri[i] == '\\')
			return 0;
	return 1;
}

/* Play queue entry i. The previous stream must have been stopped or reaped. */
static int media_open(struct core *c, int i, uint32_t start_ms)
{
	c->media_index = i;
	if (c->mp && !media_player_play(c->mp, &c->media_queue[i], start_ms, c->media_auth, c->media_token[i])) return 0;
	c->media_count = 0;
	return -1;
}

static void media_halt(struct core *c)
{
	cJSON_Delete(c->media_pending);
	c->media_pending = NULL;
	c->media_count = 0;
	if (c->mp) media_player_stop(c->mp);
	update_playing(c);
}

/* A payload in the shape of AudioPlayer.Play: {"audio_items":[{"title","stream":{"url","token"}}],"play_mode"} */
static int media_start(struct core *c, const cJSON *p)
{
	struct media_source q[MEDIA_QUEUE];
	const char *token[MEDIA_QUEUE];
	uint32_t offset = 0;
	int n = 0;
	const cJSON *item;
	cJSON_ArrayForEach(item, cJSON_GetObjectItem(p, "audio_items")) {
		const cJSON *stream = cJSON_GetObjectItem(item, "stream");
		const char *url = cJSON_GetStringValue(cJSON_GetObjectItem(stream, "url"));
		const char *title = cJSON_GetStringValue(cJSON_GetObjectItem(item, "title"));
		if (!title) title = cJSON_GetStringValue(cJSON_GetObjectItem(item, "audio_item_name"));
		if (n >= MEDIA_QUEUE) break;
		if (!url) continue;
		const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(item, "id"));
		if (id) snprintf(q[n].id, sizeof q[n].id, "%s", id);
		else snprintf(q[n].id, sizeof q[n].id, "media-%d", n);
		snprintf(q[n].uri, sizeof q[n].uri, "%s", url);
		utf8_copy(q[n].title, sizeof q[n].title, title ? title : "");
		if (!media_source_ok(&q[n])) {
			fprintf(stderr, "media: unusable stream address in item %d\n", n);
			continue;
		}
		token[n] = cJSON_GetStringValue(cJSON_GetObjectItem(stream, "token"));
		if (!token[n]) token[n] = cJSON_GetStringValue(cJSON_GetObjectItem(stream, "audio_token"));
		if (!n) {
			const cJSON *off = cJSON_GetObjectItem(stream, "offset_ms");
			if (!off) off = cJSON_GetObjectItem(stream, "offset_in_ms");
			if (!off) off = cJSON_GetObjectItem(p, "offset_ms");
			if (cJSON_IsNumber(off) && off->valuedouble >= 0 && off->valuedouble <= 86400000)
				offset = (uint32_t)off->valuedouble;
		}
		n++;
	}
	if (!n) return -1;
	media_halt(c);
	/* only ever sent to Xiaomi's own resource host, see media_player.c */
	c->media_auth[0] = 0;
	if (c->ops == &backend_aivs) aivs_authorization(c->be, c->media_auth, sizeof c->media_auth);
	for (int i = 0; i < n; i++) {
		c->media_queue[i] = q[i];
		snprintf(c->media_token[i], sizeof c->media_token[i], "%s", token[i] ? token[i] : "");
	}
	c->media_count = n;
	c->media_owned = cJSON_HasObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(p, "audio_items"), 0), "id");
	c->media_mode = media_mode_of(p);
	int r = media_open(c, 0, offset);
	update_playing(c);
	return r;
}

static int media_skip(struct core *c, int dir);

static int media_step(struct core *c, int dir)
{
	struct media_status st;
	media_player_status(c->mp, &st);
	if (!media_active(st.state) || c->media_count < 1) return -1;
	if (c->media_owned) return media_skip(c, dir);	/* the queue is elsewhere */
	int next = (c->media_index + dir + c->media_count) % c->media_count;
	if (c->media_mode == 1) next = c->media_index;
	else if (c->media_mode == 3 && c->media_count > 1)
		next = (c->media_index + 1 + (int)(random() % (c->media_count - 1))) % c->media_count;
	media_player_stop(c->mp);
	int r = media_open(c, next, 0);
	update_playing(c);
	return r;
}

/* STOP PAUSE RESUME NEXT PREVIOUS SEEK SET_MODE, for what is playing, or played last: a spoken answer (pause and
 * resume only), our own music, or the phone on Bluetooth. */
static int media_control(struct core *c, const char *command, const cJSON *p)
{
	struct media_status st;
	media_player_status(c->mp, &st);
	int r = -1;
	int phone = c->bt.control && c->bt.last && st.state != MEDIA_PLAYING && st.state != MEDIA_LOADING;
	if (!strcasecmp(command, "STOP")) {
		media_halt(c);
		/* paused, not stopped: some phones forget the position. AUX has no control at all */
		if (c->bt.playing) return c->bt.control ? bt_command(c, "pause") : -1;
		return 0;
	} else if (!strcasecmp(command, "PAUSE")) {
		if (c->speech_stream && !player_paused(c->pl)) r = player_pause(c->pl);
		else if (st.state == MEDIA_PLAYING) r = media_player_pause(c->mp);
		else if (phone && c->bt.playing) r = bt_command(c, "pause");
	} else if (!strcasecmp(command, "RESUME") || !strcasecmp(command, "PLAY")) {
		if (c->speech_stream && player_paused(c->pl)) r = player_resume(c->pl);
		else if (phone && !c->bt.playing) r = bt_command(c, "play");
		else if (st.state == MEDIA_PAUSED) r = media_player_resume(c->mp);
	} else if (!strcasecmp(command, "NEXT")) {
		return phone ? bt_command(c, "next") : media_step(c, 1);
	} else if (!strcasecmp(command, "PREVIOUS") || !strcasecmp(command, "PREV")) {
		return phone ? bt_command(c, "previous") : media_step(c, -1);
	} else if (!strcasecmp(command, "SEEK")) {
		const cJSON *v = cJSON_GetObjectItem(p, "offset_ms");
		if (!v) v = cJSON_GetObjectItem(p, "position_ms");
		if (cJSON_IsNumber(v) && v->valuedouble >= 0 && v->valuedouble <= 86400000 &&
		    media_active(st.state) && c->media_count > 0) {
			media_player_stop(c->mp);
			r = media_open(c, c->media_index, (uint32_t)v->valuedouble);
		}
	} else if (!strcasecmp(command, "SET_MODE") || !strcasecmp(command, "SET_PLAY_MODE")) {
		c->media_mode = media_mode_of(p);
		r = 0;
	}
	update_playing(c);
	return r;
}

static int speech_busy(struct core *c)
{
	return c->dialog || c->listening || c->answering || c->say_pending || player_busy(c->pl);
}

/* An AudioPlayer.* directive. Music starts after the answer that announces it. */
static void media_directive(struct core *c, const char *name, const char *json)
{
	cJSON *p = cJSON_Parse(json);
	const char *command = cJSON_GetStringValue(cJSON_GetObjectItem(p, "command"));
	if (!command) command = cJSON_GetStringValue(cJSON_GetObjectItem(p, "action"));
	if (!strcasecmp(name, "Play")) {
		if (speech_busy(c)) {
			cJSON_Delete(c->media_pending);
			c->media_pending = p;
			return;
		}
		if (media_start(c, p)) fprintf(stderr, "AudioPlayer.Play: nothing playable\n");
	} else if (strcasecmp(name, "PlaybackController") && strcasecmp(name, "Control")) {
		media_control(c, name, p);
	} else if (command) {
		media_control(c, command, p);
	}
	cJSON_Delete(p);
}

static void media_tick(struct core *c)
{
	int code;
	if (!c->mp) return;
	media_player_drain(c->mp);
	/* A finished stream: 0 played to the end, -1 failed, -2 stopped by us. */
	if (media_player_reap(c->mp, &code) && code != -2) {
		int next = c->media_index + 1;
		if (c->media_mode == 1) next = c->media_index;
		else if (c->media_mode == 2) next %= c->media_count ? c->media_count : 1;
		else if (c->media_mode == 3 && c->media_count > 1)
			next = (c->media_index + 1 + (int)(random() % (c->media_count - 1))) % c->media_count;
		if (code == 0 && next < c->media_count) media_open(c, next, 0);
		else c->media_count = 0;
	}
	if (c->media_pending && !speech_busy(c) && !c->turn.open) {
		cJSON *p = c->media_pending;
		c->media_pending = NULL;
		if (media_start(c, p)) fprintf(stderr, "AudioPlayer.Play: nothing playable\n");
		cJSON_Delete(p);
	}
	update_playing(c);
}
