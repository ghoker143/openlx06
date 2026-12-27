/* Answer playback through lx06-sound (a client thread sends the queued PCM); MP3 is decoded with libmpg123. */
#pragma once
#include <stddef.h>
#include <stdint.h>

struct player;

/* socket = lx06-sound socket, cls = its priority class ("voice" for answers and prompts) */
struct player *player_new(const char *socket, const char *cls);
void player_free(struct player *p);
/* queue s16le PCM (channels interleaved) */
void player_pcm(struct player *p, int rate, int channels, const int16_t *pcm, size_t frames);
/* feed an MP3 stream; consecutive calls continue the same stream until player_end.
 * Returns 0 on accepted data, -1 on decoder/feed failure. */
int player_mp3(struct player *p, const void *data, size_t len);
/* no more data for this stream: play out what is queued, then signal player_fd */
void player_end(struct player *p);
/* drop everything queued and stop now (barge-in); signals player_fd */
void player_stop(struct player *p);
/* pause/resume the active stream; return 0 if there was a stream in that state */
int player_pause(struct player *p);
int player_resume(struct player *p);
int player_paused(struct player *p);
int player_busy(struct player *p);
/* last stream failed because the sound service disconnected or could not be reached */
int player_failed(struct player *p);
void player_clear_failed(struct player *p);
/* readable after a stream finished playing; read it with player_ack */
int player_fd(struct player *p);
void player_ack(struct player *p);
