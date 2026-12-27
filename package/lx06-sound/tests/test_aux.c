#define main aux_main
#include "../src/lx06-aux.c"
#undef main
#include <stdlib.h>
#include <sys/stat.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, #x); exit(1); } } while (0)

static void wait_prompt(const char *log, const char *file)
{
	char want[1024], got[1024];
	snprintf(want, sizeof want, "-s\n/test/sound.sock\n-c\nvoice\n%s\n", file);
	for (int i = 0; i < 200; i++) {
		FILE *f = fopen(log, "r");
		if (f) {
			size_t n = fread(got, 1, sizeof got - 1, f);
			fclose(f);
			got[n] = 0;
			if (!strcmp(got, want)) return;
		}
		usleep(10000);
	}
	CHECK(0 && "prompt child did not start");
}

int main(void)
{
	int fds[2];
	CHECK(!pipe2(fds, O_NONBLOCK | O_CLOEXEC));
	struct input_event events[] = {
		{ .type = EV_SW, .code = SW_LINEIN_INSERT, .value = 1 },
		{ .type = EV_KEY, .code = KEY_PLAYPAUSE, .value = 1 },
	};
	CHECK(write(fds[1], events, sizeof events) == sizeof events);
	CHECK(jack_state(fds[0], 0) == 1 && jack_state(fds[0], 1) == 1);
	events[0].value = 0;
	CHECK(write(fds[1], events, sizeof events) == sizeof events);
	CHECK(jack_state(fds[0], 1) == 0);
	close(fds[0]); close(fds[1]);
	char dir[512], bin[600], log[600], on[600], off[600], path[4096];
	snprintf(dir, sizeof dir, "%s/aux-test-XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
	CHECK(mkdtemp(dir));
	snprintf(bin, sizeof bin, "%s/lx06-play", dir);
	snprintf(log, sizeof log, "%s/log", dir);
	snprintf(on, sizeof on, "%s/aux_on.opus", dir);
	snprintf(off, sizeof off, "%s/aux_off.opus", dir);
	FILE *f = fopen(bin, "w");
	CHECK(f);
	fputs("#!/bin/sh\nprintf '%s\\n' \"$@\" > \"$AUX_TEST_LOG\"\nexec sleep 60\n", f);
	CHECK(!fclose(f) && !chmod(bin, 0700));
	f = fopen(on, "w"); CHECK(f && !fclose(f));
	f = fopen(off, "w"); CHECK(f && !fclose(f));
	snprintf(path, sizeof path, "%s:%s", dir, getenv("PATH") ? getenv("PATH") : "/bin");
	CHECK(!setenv("PATH", path, 1) && !setenv("AUX_TEST_LOG", log, 1));
	jack_prompt("/test/sound.sock", on);
	pid_t first = prompt_pid;
	CHECK(first > 0);
	wait_prompt(log, on);
	jack_prompt("/test/sound.sock", off);
	CHECK(prompt_pid > 0 && prompt_pid != first);
	CHECK(waitpid(first, NULL, WNOHANG) == -1 && errno == ECHILD);
	wait_prompt(log, off);
	pid_t second = prompt_pid;
	stop_prompt();
	CHECK(!prompt_pid && waitpid(second, NULL, WNOHANG) == -1 && errno == ECHILD);
	jack_prompt("/test/sound.sock", "/no/such/prompt.opus");
	CHECK(!prompt_pid);
	unlink(bin); unlink(log); unlink(on); unlink(off); rmdir(dir);
	puts("aux switch and nonblocking prompt replacement/cleanup tests passed");
	return 0;
}
