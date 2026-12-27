/* One media stream played through lx06-sound's "media" class.
 * One dedicated worker thread fetches/decodes and owns the sound connection so
 * the main assistant loop stays non-blocking. */
#pragma once
#include <stdint.h>

enum media_state { MEDIA_IDLE, MEDIA_LOADING, MEDIA_PLAYING, MEDIA_PAUSED, MEDIA_STOPPED, MEDIA_ERROR };
struct media_source { char id[33], uri[513], title[65]; };
struct media_status {
	enum media_state state;
	char id[33], title[65];
	uint32_t position_ms, duration_ms;	/* duration 0: unknown */
};

struct media_player;

struct media_player *media_player_new(const char *sound_socket);
void media_player_free(struct media_player *m);
/* Start a stream at about start_ms (HTTP byte range). auth and token are sent only to Xiaomi's resource host.
 * Returns 0, or -1 when a stream is already active. */
int media_player_play(struct media_player *m, const struct media_source *source, uint32_t start_ms,
		      const char *auth, const char *token);
/* Pause/resume the active stream. 0 on success, -1 when the state does not allow it. */
int media_player_pause(struct media_player *m);
int media_player_resume(struct media_player *m);
/* Stop and release the active stream. 0 on success, -1 when idle/terminal. */
int media_player_stop(struct media_player *m);
/* Snapshot current state (including monotonic progress). */
void media_player_status(struct media_player *m, struct media_status *out);
/* Readable when the worker changed state or finished. */
int media_player_fd(struct media_player *m);
void media_player_drain(struct media_player *m);
/* Join a finished worker. Returns 1 and the exit code (0 natural, -1 error,
 * -2 aborted) when a thread was reaped, otherwise 0. */
int media_player_reap(struct media_player *m, int *exit_code);
