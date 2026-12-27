/* A deterministic detector for the capture-loop test: a suspect 21 s into the recording, a wake at 22 s and
 * another 0.15 s later. The reported keyword span is relative to the most recent reset. */
#include "rice.h"

struct rice { int elapsed, frame; };

struct rice *rice_new(const char *l1, const char *l2)
{
	static struct rice r;
	(void)l1; (void)l2;
	return &r;
}

void rice_reset(struct rice *r) { r->frame = 0; }
void rice_free(struct rice *r) { (void)r; }
const char *rice_version(const struct rice *r, int level) { (void)r; (void)level; return "test"; }

int rice_process(struct rice *r, const int16_t *pcm, struct rice_event *ev)
{
	(void)pcm;
	r->frame++;
	r->elapsed++;
	if (r->elapsed != 2100 && r->elapsed != 2200 && r->elapsed != 2215) return 0;
	*ev = (struct rice_event){ r->elapsed == 2100 ? RICE_SUSPECT : RICE_WAKEUP, r->frame - 80, r->frame - 1, 0.2f };
	return 1;
}
