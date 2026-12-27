/* Who answers, and the local interface for it. Part of assistant.c.
 *
 * Config "brain": xiaomi - the cloud understands, answers and acts (the stock behaviour)
 *                 agent  - a local program does, over the socket below. It is chosen once, when an utterance
 *                          starts; if no agent is connected then, that turn goes to Xiaomi.
 *
 * /run/lx06/assistant.sock   SOCK_SEQPACKET, one JSON object per packet; peers: root or assistant.allow_uid
 *                            (default lx06-agent).
 *
 * Client -> assistant. Every request is answered {"op":..,"turn":N,"ok":bool[,"error":".."]} when it is over
 * (say: played to the end). "turn" is the number from the events; a request for an older turn fails "stale".
 *   {"op":"brain"}                                become the agent (the newest one wins); also "active":bool,
 *                                                 false while the configuration says brain = xiaomi
 *   {"op":"say","turn":N,"text":..}               speak and end the turn; with "listen":true open the microphone
 *                                                 afterwards (a new turn, "follow_up":true); with "more":true
 *                                                 keep the turn. Without "turn": an announcement, "busy" unless idle
 *   {"op":"config"}, {"op":"config.set",..}, "with" of say: see settings.c
 *   {"op":"ask_xiaomi","turn":N,"text":..}        hand the sentence over: Xiaomi answers and acts, the turn ends.
 *                                                 With "silent":true it acts without speaking and the turn stays;
 *                                                 its other directives arrive as "xiaomi" events before the reply.
 *                                                 Silent requests also work without a turn while idle
 *   {"op":"state","turn":N,"state":"thinking"|"executing"|"confirm"|"error"}   light ring; also shows the agent is
 *                                                 alive: a turn without any request for 60 s is given up
 *   {"op":"done","turn":N}                        end the turn without (further) speech
 *   {"op":"media","action":"pause"|"resume"|"stop"|"next"|"previous"|"seek","position_ms":..}
 *                                                 what is playing or played last, the phone on Bluetooth included
 *   {"op":"media","action":"play","url":"http(s)://..","title":..[,"id":..][,"position_ms":..]}   an MP3 or WAV stream
 *                                                 With an "id" of its own (lx06-dlna) the stream has an owner: other
 *                                                 actions with that "id" mean this stream only ("gone" once something
 *                                                 else plays), and next/previous from anyone are the owner's to do
 *   {"op":"status"}                               state, turn, volume, microphone, media
 *   {"op":"watch"}                                {"event":"media",..} now and when it changes, as in status
 *                                                 (own streams only), and {"event":"skip","id":..,"action":"next"|
 *                                                 "previous"} for the owner
 * Assistant -> the agent
 *   {"event":"turn","turn":N,"source":"voice"|"app","follow_up":bool}          the user starts speaking
 *   {"event":"partial","turn":N,"text":..[,"speaker":id,"name":nickname]}      what it sounds like so far: a hint,
 *       so that the agent can prepare; "text" is what counts
 *   {"event":"text","turn":N,"text":..[,"speaker":id,"name":nickname][,"silent":true]}   what they said
 *       (silent: the app asked for no spoken answer; it also holds when the turn is handed to Xiaomi)
 *   {"event":"cancel","turn":N,"reason":..}       over: forget it. New wake word, no speech, timeout
 *   {"event":"xiaomi","turn":N,"name":"Template.Toast","payload":{..}}
 */
#define TURN_IDLE_MS 60000
#define ASK_MS 15000

static void turn_send(struct core *c, int i, cJSON *m)
{
	char *s = i >= 0 && c->cl[i] >= 0 ? cJSON_PrintUnformatted(m) : NULL;
	/* a client that does not read is dropped; the main loop sees the hang-up */
	if (s && send(c->cl[i], s, strlen(s), MSG_NOSIGNAL | MSG_DONTWAIT) < 0) shutdown(c->cl[i], SHUT_RDWR);
	free(s);
	cJSON_Delete(m);
}

static void turn_reply(struct core *c, int i, const char *op, uint64_t turn, const char *error)
{
	cJSON *m = cJSON_CreateObject();
	cJSON_AddStringToObject(m, "op", op);
	cJSON_AddNumberToObject(m, "turn", (double)turn);
	cJSON_AddBoolToObject(m, "ok", !error);
	if (error) cJSON_AddStringToObject(m, "error", error);
	turn_send(c, i, m);
}

static cJSON *turn_event(struct core *c, const char *event)
{
	cJSON *m = cJSON_CreateObject();
	cJSON_AddStringToObject(m, "event", event);
	cJSON_AddNumberToObject(m, "turn", (double)c->turn.id);
	return m;
}

static int brain_ready(const struct core *c)
{
	return c->brain_agent && c->brain >= 0;
}

/* reason NULL: the agent ended it itself */
static void turn_end(struct core *c, const char *reason)
{
	if (!c->turn.open) return;
	c->turn.open = 0;
	if (!reason) return;
	fprintf(stderr, "turn %llu: %s\n", (unsigned long long)c->turn.id, reason);
	cJSON *m = turn_event(c, "cancel");
	cJSON_AddStringToObject(m, "reason", reason);
	turn_send(c, c->brain, m);
}

static void turn_start(struct core *c, int app, int follow_up)
{
	c->turn.id++;
	c->turn.open = 1;
	c->turn.final = c->turn.silent = 0;
	c->turn.deadline = now_ms() + TURN_IDLE_MS;
	cJSON *m = turn_event(c, "turn");
	cJSON_AddStringToObject(m, "source", app ? "app" : "voice");
	cJSON_AddBoolToObject(m, "follow_up", follow_up);
	turn_send(c, c->brain, m);
}

static cJSON *turn_words(struct core *c, const char *event, const char *text)
{
	cJSON *m = turn_event(c, event);
	cJSON_AddStringToObject(m, "text", text);
	if (c->speaker_id[0]) cJSON_AddStringToObject(m, "speaker", c->speaker_id);
	if (c->speaker_name[0]) cJSON_AddStringToObject(m, "name", c->speaker_name);
	return m;
}

static void turn_text(struct core *c, const char *text, int silent)
{
	if (!*text) { turn_end(c, "no speech"); maybe_idle(c); return; }
	cb_stop_capture(c);	/* the text is final: the rest of the audio is of no use */
	c->turn.final = 1;
	c->turn.silent = silent;
	c->turn.deadline = now_ms() + TURN_IDLE_MS;
	cJSON *m = turn_words(c, "text", text);
	if (silent) cJSON_AddTrueToObject(m, "silent");
	turn_send(c, c->brain, m);
	set_state(c, ST_THINK);
}

/* Text typed or triggered in the app (MIoT action 7.4), for whoever answers. */
static int turn_app_text(struct core *c, const char *text, int silent)
{
	if (c->turn.open || c->ask.busy || speech_busy(c)) return -1;
	c->speaker_id[0] = c->speaker_name[0] = 0;
	if (brain_ready(c)) {
		c->cloud_turn = 0;
		turn_start(c, 1, 0);
		turn_text(c, text, silent);
		return 0;
	}
	c->cloud_turn = 1;
	if (c->ops != &backend_aivs) { cb_text(c, text, 1); return 0; }
	if (aivs_query(c->be, text, silent)) return -1;
	c->dialog = 1;
	set_state(c, ST_THINK);
	return 0;
}

/* Everything in progress was just stopped (stop_all): tell whoever waits for it. */
static void turn_stopped(struct core *c)
{
	if (c->saying.busy) {
		c->saying.busy = 0;
		turn_reply(c, c->saying.client, "say", c->saying.turn, "cancelled");
	}
	if (c->ask.busy) {
		c->ask.busy = 0;
		turn_reply(c, c->ask.client, "ask_xiaomi", c->ask.turn, "cancelled");
	}
}

/* The backend finished its dialog. */
static void turn_backend_done(struct core *c, int error)
{
	if (c->ask.busy) {
		c->ask.busy = 0;
		c->cloud_turn = !c->turn.open;
		c->turn.deadline = now_ms() + TURN_IDLE_MS;
		turn_reply(c, c->ask.client, "ask_xiaomi", c->ask.turn, error ? "failed" : NULL);
	} else if (c->turn.open && !c->turn.final) {
		turn_end(c, error ? "recognition failed" : "no speech");
	}
}

/* Speech of any origin is over. */
static void turn_said(struct core *c, int failed)
{
	if (!c->saying.busy) return;
	c->saying.busy = 0;
	const char *error = failed ? "failed" : NULL;
	if (c->saying.turn && c->turn.open) {
		c->turn.deadline = now_ms() + TURN_IDLE_MS;
		if (c->saying.more) {
			set_state(c, ST_THINK);
		} else {
			turn_end(c, NULL);
			if (!failed && c->saying.listen) {
				if (c->ev_fd < 0 || net_write_all(c->ev_fd, "wakeup\n", 7)) error = "no microphone";
				else c->next_follow_up = 1;
			}
		}
	}
	turn_reply(c, c->saying.client, "say", c->saying.turn, error);
	maybe_idle(c);
}

static const char *op_say(struct core *c, int i, uint64_t turn, const cJSON *q)
{
	const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(q, "text"));
	if (!text || !*text || strlen(text) > 2000) return "text";
	if (c->saying.busy || c->ask.busy || c->listening || c->answering || c->say_pending || player_busy(c->pl) ||
	    (!turn && (c->turn.open || c->dialog || c->text_pid > 0)))
		return "busy";
	if (turn && !c->turn.final) return "no text yet";
	const cJSON *with = cJSON_GetObjectItem(q, "with");
	if (with) {
		if (turn || c->trial.be) return "busy";
		const char *error = trial_voice(c, with);
		if (error) return error;
		if (speech_begin(c, text, 1) <= 0) return "The speech service does not answer.";
	} else if (speech_start(c, text) <= 0) return "no speech synthesis";
	c->saying.busy = 1;
	c->saying.client = i;
	c->saying.turn = turn;
	c->saying.more = cJSON_IsTrue(cJSON_GetObjectItem(q, "more"));
	c->saying.listen = cJSON_IsTrue(cJSON_GetObjectItem(q, "listen"));
	return NULL;
}

static const char *op_ask_xiaomi(struct core *c, int i, uint64_t turn, const cJSON *q)
{
	const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(q, "text"));
	int silent = cJSON_IsTrue(cJSON_GetObjectItem(q, "silent"));
	if (!text || !*text || strlen(text) > 2000) return "text";
	if (c->ops != &backend_aivs) return "not available with this backend";
	if (!turn && !silent) return "turn";
	if (c->saying.busy || c->ask.busy || c->listening || c->answering || c->say_pending || player_busy(c->pl) ||
	    (!turn && (c->turn.open || c->dialog)))
		return "busy";
	if (turn && !c->turn.final) return "no text yet";
	if (c->dialog) { c->dialog = 0; c->ops->end(c->be, 1); }	/* recognition is done, its tail is not needed */
	/* Xiaomi keeps quiet too when the turn's own request was silent */
	if (aivs_query(c->be, text, silent || (turn && c->turn.silent))) return "offline";
	c->dialog = 1;
	c->cloud_turn = 1;
	if (!silent) {
		turn_end(c, NULL);
		set_state(c, ST_THINK);
		turn_reply(c, i, "ask_xiaomi", turn, NULL);
		return NULL;
	}
	c->ask.busy = 1;
	c->ask.client = i;
	c->ask.turn = turn;
	c->ask.until = now_ms() + ASK_MS;
	return NULL;
}

/* Our own stream, also one that waits for the answer to end; no phone, no speech. */
static cJSON *media_state(struct core *c)
{
	static const char *const names[] = { "idle", "loading", "playing", "paused", "stopped", "error" };
	struct media_status st;
	media_player_status(c->mp, &st);
	const cJSON *next = cJSON_GetArrayItem(cJSON_GetObjectItem(c->media_pending, "audio_items"), 0);
	const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(next, "id"));
	const char *title = cJSON_GetStringValue(cJSON_GetObjectItem(next, "title"));
	cJSON *p = cJSON_CreateObject();
	cJSON_AddStringToObject(p, "id", next ? id ? id : "" : st.id);
	cJSON_AddStringToObject(p, "state", names[next ? MEDIA_LOADING : st.state]);
	cJSON_AddStringToObject(p, "title", next ? title ? title : "" : st.title);
	cJSON_AddNumberToObject(p, "position_ms", next ? 0 : st.position_ms);
	cJSON_AddNumberToObject(p, "duration_ms", next ? 0 : st.duration_ms);
	return p;
}

static int media_is(struct core *c, const char *id)
{
	cJSON *p = media_state(c);
	int same = !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(p, "id")), id);
	cJSON_Delete(p);
	return same;
}

/* Tell the watchers what became of the stream. */
static void media_watch(struct core *c)
{
	int watched = 0;
	for (int i = 0; i < MAX_CLIENTS; i++) watched |= c->cl[i] >= 0 && c->watch[i];
	if (!watched) return;
	cJSON *p = media_state(c);
	char now[sizeof c->watched];
	snprintf(now, sizeof now, "%s %s", cJSON_GetStringValue(cJSON_GetObjectItem(p, "state")),
		 cJSON_GetStringValue(cJSON_GetObjectItem(p, "id")));
	int changed = strcmp(now, c->watched);
	snprintf(c->watched, sizeof c->watched, "%s", now);
	cJSON_AddStringToObject(p, "event", "media");
	for (int i = 0; i < MAX_CLIENTS; i++) {
		if (c->cl[i] < 0 || !c->watch[i] || (!changed && c->watch[i] != 1)) continue;
		c->watch[i] = 2;	/* it knows the current state */
		turn_send(c, i, cJSON_Duplicate(p, 1));
	}
	cJSON_Delete(p);
}

/* next/previous of a stream with an owner. 0: somebody was told */
static int media_skip(struct core *c, int dir)
{
	struct media_status st;
	media_player_status(c->mp, &st);
	int r = -1;
	for (int i = 0; i < MAX_CLIENTS; i++) {
		if (c->cl[i] < 0 || !c->watch[i]) continue;
		cJSON *m = cJSON_CreateObject();
		cJSON_AddStringToObject(m, "event", "skip");
		cJSON_AddStringToObject(m, "id", st.id);
		cJSON_AddStringToObject(m, "action", dir > 0 ? "next" : "previous");
		turn_send(c, i, m);
		r = 0;
	}
	return r;
}

static const char *op_media(struct core *c, const cJSON *q)
{
	const char *action = cJSON_GetStringValue(cJSON_GetObjectItem(q, "action"));
	const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(q, "id"));
	const cJSON *position = cJSON_GetObjectItem(q, "position_ms");
	if (!action) return "action";
	if (id && (!*id || strlen(id) >= sizeof c->media_queue[0].id)) return "id";
	if (strcmp(action, "play")) {
		if (!id) {
			if (!media_control(c, action, q)) return NULL;
			return c->bt.playing && !c->bt.control ? "the phone does not take commands" : "nothing to control";
		}
		if (!media_is(c, id)) return "gone";
		int r = -1;
		if (!strcmp(action, "stop")) { media_halt(c); r = 0; }
		else if (!strcmp(action, "pause")) r = media_player_pause(c->mp);
		else if (!strcmp(action, "resume")) r = media_player_resume(c->mp);
		else if (!strcmp(action, "seek")) r = media_control(c, action, q);
		update_playing(c);
		return r ? "nothing to control" : NULL;
	}
	cJSON *p = cJSON_CreateObject(), *item = cJSON_CreateObject();
	cJSON_AddItemToArray(cJSON_AddArrayToObject(p, "audio_items"), item);
	const char *title = cJSON_GetStringValue(cJSON_GetObjectItem(q, "title"));
	const char *url = cJSON_GetStringValue(cJSON_GetObjectItem(q, "url"));
	cJSON_AddStringToObject(item, "title", title ? title : "");
	if (id) cJSON_AddStringToObject(item, "id", id);
	cJSON_AddStringToObject(cJSON_AddObjectToObject(item, "stream"), "url", url ? url : "");
	if (cJSON_IsNumber(position)) cJSON_AddNumberToObject(p, "offset_ms", position->valuedouble);
	const char *error = NULL;
	if (speech_busy(c) || c->turn.open) {	/* after the answer, like Xiaomi's */
		cJSON_Delete(c->media_pending);
		c->media_pending = p;
		return NULL;
	}
	if (media_start(c, p)) error = "url";
	cJSON_Delete(p);
	return error;
}

static void op_status(struct core *c, int i)
{
	cJSON *m = cJSON_CreateObject();
	cJSON_AddStringToObject(m, "op", "status");
	cJSON_AddBoolToObject(m, "ok", 1);
	cJSON_AddStringToObject(m, "state", state_name[c->state]);
	cJSON_AddNumberToObject(m, "turn", c->turn.open ? (double)c->turn.id : 0);
	cJSON_AddStringToObject(m, "brain", brain_ready(c) ? "agent" : "xiaomi");
	cJSON_AddBoolToObject(m, "microphone_muted", c->mic_muted);
	if (c->volume >= 0) cJSON_AddNumberToObject(m, "volume", c->volume);
	struct media_status st;
	media_player_status(c->mp, &st);
	cJSON *p;
	if (c->bt.playing && !c->media_pending && st.state != MEDIA_PLAYING && st.state != MEDIA_LOADING) {
		p = cJSON_CreateObject();	/* no title: the phone knows it */
		cJSON_AddStringToObject(p, "source", "bluetooth");
		cJSON_AddStringToObject(p, "state", "playing");
		cJSON_AddStringToObject(p, "title", "");
		cJSON_AddNumberToObject(p, "position_ms", 0);
		cJSON_AddNumberToObject(p, "duration_ms", 0);
	} else {
		p = media_state(c);
	}
	cJSON_AddItemToObject(m, "media", p);
	turn_send(c, i, m);
}

static void turn_request(struct core *c, int i, const cJSON *q)
{
	const char *op = cJSON_GetStringValue(cJSON_GetObjectItem(q, "op"));
	const cJSON *t = cJSON_GetObjectItem(q, "turn");
	uint64_t turn = cJSON_IsNumber(t) && t->valuedouble > 0 ? (uint64_t)t->valuedouble : 0;
	const char *error = NULL;
	if (!op) { turn_reply(c, i, "", 0, "op"); return; }
	if (!strcmp(op, "brain")) {
		if (c->brain != i) turn_end(c, "another agent took over");
		c->brain = i;
		cJSON *m = cJSON_CreateObject();
		cJSON_AddStringToObject(m, "op", op);
		cJSON_AddBoolToObject(m, "ok", 1);
		cJSON_AddBoolToObject(m, "active", c->brain_agent);
		turn_send(c, i, m);
		fprintf(stderr, "turn: agent connected%s\n", c->brain_agent ? "" : " (not used: brain = xiaomi)");
		return;
	}
	if (!strcmp(op, "status")) { op_status(c, i); return; }
	if (!strcmp(op, "config")) { op_config(c, i); return; }
	if (!strcmp(op, "config.set")) { turn_reply(c, i, op, 0, op_config_set(c, q)); return; }
	if (!strcmp(op, "watch")) { c->watch[i] = 1; return; }	/* media_watch answers */
	if (turn && (!c->turn.open || turn != c->turn.id || i != c->brain)) {
		turn_reply(c, i, op, turn, "stale");
		return;
	}
	if (turn) c->turn.deadline = now_ms() + TURN_IDLE_MS;
	if (!strcmp(op, "say") || !strcmp(op, "ask_xiaomi")) {
		error = op[0] == 's' ? op_say(c, i, turn, q) : op_ask_xiaomi(c, i, turn, q);
		if (!error) return;	/* answered when it is over */
	} else if (!strcmp(op, "media")) {
		error = op_media(c, q);
	} else if (!turn) {
		error = strcmp(op, "state") && strcmp(op, "done") ? "unknown op" : "turn";
	} else if (!strcmp(op, "done")) {
		stop_all(c);
		turn_end(c, NULL);
		maybe_idle(c);
	} else if (!strcmp(op, "state")) {
		const char *name = cJSON_GetStringValue(cJSON_GetObjectItem(q, "state"));
		int s = ST_ERROR;
		while (s >= 0 && (!name || strcmp(state_name[s], name))) s--;
		if (s != ST_THINK && s != ST_EXECUTE && s != ST_CONFIRM && s != ST_ERROR) error = "state";
		else if (!c->answering && !c->say_pending && !c->listening) set_state(c, s);
	} else {
		error = "unknown op";
	}
	turn_reply(c, i, op, turn, error);
}

static int turn_listen(const char *path)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	if (snprintf(a.sun_path, sizeof a.sun_path, "%s", path) >= (int)sizeof a.sun_path) return -1;
	int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	unlink(path);
	if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof a) || chmod(path, 0666) || listen(fd, 4)) {
		fprintf(stderr, "turn: %s: %s\n", path, strerror(errno));
		if (fd >= 0) close(fd);
		return -1;
	}
	return fd;	/* open to connect, turn_accept decides */
}

static void turn_accept(struct core *c)
{
	int fd = accept4(c->srv, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
	if (fd < 0) return;
	struct ucred cr;
	socklen_t l = sizeof cr;
	if (!getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &l) &&
	    (cr.uid == 0 || (int)cr.uid == config_int(c->cfg, "assistant.allow_uid", AGENT_UID)))
		for (int i = 0; i < MAX_CLIENTS; i++)
			if (c->cl[i] < 0) { c->cl[i] = fd; c->watch[i] = 0; return; }
	fprintf(stderr, "turn: refused a client\n");
	close(fd);
}

static void turn_read(struct core *c, int i)
{
	static char buf[16384];
	ssize_t n = recv(c->cl[i], buf, sizeof buf - 1, 0);
	if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
	if (n > 0) {
		buf[n] = 0;
		cJSON *q = cJSON_Parse(buf);
		turn_request(c, i, q);
		cJSON_Delete(q);
		return;
	}
	close(c->cl[i]);
	c->cl[i] = -1;
	if (c->saying.client == i) c->saying.client = -1;
	if (c->ask.client == i) c->ask.client = -1;
	if (c->brain != i) return;
	c->brain = -1;
	fprintf(stderr, "turn: agent left\n");
	if (!c->turn.open) return;
	int spoken_to = c->turn.final && !c->turn.silent;
	stop_all(c);
	turn_end(c, "agent left");
	if (spoken_to) speech_start(c, "助手连接中断，请再说一次。");
	maybe_idle(c);
}

static void turn_tick(struct core *c)
{
	long long now = now_ms();
	if (c->ask.busy && now >= c->ask.until) {
		if (c->dialog) { c->dialog = 0; c->ops->end(c->be, 1); }
		turn_backend_done(c, 1);
		maybe_idle(c);
	}
	if (c->turn.open && !c->saying.busy && !c->ask.busy && now >= c->turn.deadline) {
		int spoken_to = c->turn.final && !c->turn.silent;
		stop_all(c);
		turn_end(c, "timeout");
		if (c->ev_fd >= 0) net_write_all(c->ev_fd, "cancel\n", 7);
		if (spoken_to) speech_start(c, "助手没有响应，请再说一次。");
		maybe_idle(c);
	}
	if (c->say_active && player_failed(c->pl)) {
		fprintf(stderr, "assistant: TTS playback failed (sound service unavailable)\n");
		speech_fail(c);
	}
	if (c->tts_active && c->say_pending && !c->tts_got_audio && c->tts_first_timeout_ms > 0 &&
	    now - c->tts_started_ms >= c->tts_first_timeout_ms) {
		fprintf(stderr, "assistant: TTS first audio timed out\n");
		speech_lost(c);
	}
	if ((c->say_active || c->say_failed) && !c->say_pending && !c->tts_active && !c->answering && !player_busy(c->pl)) {
		int failed = c->say_failed || player_failed(c->pl);
		c->say_active = c->say_failed = 0;
		turn_said(c, failed);
	}
	if (c->trial.be && !c->say_active && !c->say_failed) trial_end(c);
}

/* ms until turn_tick has something to do, -1: nothing scheduled */
static int turn_timeout(const struct core *c)
{
	long long t = -1, now = now_ms();
	if (c->ask.busy) t = c->ask.until;
	else if (c->turn.open && !c->saying.busy) t = c->turn.deadline;
	if (c->tts_active && !c->tts_got_audio && c->tts_first_timeout_ms > 0 &&
	    (t < 0 || c->tts_started_ms + c->tts_first_timeout_ms < t))
		t = c->tts_started_ms + c->tts_first_timeout_ms;
	return t < 0 ? -1 : t <= now ? 0 : (int)(t - now);
}
