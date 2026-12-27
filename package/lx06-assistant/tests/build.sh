#!/bin/sh
# The host build of lx06-assistant and lx06-sound the tests run against (also package/lx06-agent), into $OUT.
set -eu
CC=${CC:-cc}

# shellcheck disable=SC2086
"$CC" -std=gnu11 -O2 -Wall -Wextra -Werror ${CFLAGS:-} \
	-fsanitize=address,undefined -fno-omit-frame-pointer -o "$OUT/lx06-assistant" \
	package/lx06-assistant/src/assistant.c package/lx06-assistant/src/aivs.c \
	package/lx06-assistant/src/ot.c package/lx06-assistant/src/wyoming.c package/lx06-assistant/src/openai.c \
	package/lx06-assistant/src/ws.c package/lx06-assistant/src/net.c \
	package/lx06-assistant/src/play.c package/lx06-assistant/src/config.c \
	package/lx06-assistant/src/media_player.c package/lx06-assistant/src/oggopus.c \
	-lcjson -lopus -lmpg123 -lssl -lcrypto -lcurl -lasound -lpthread -lm
# the speaker output server the player talks to (ALSA "null" device on the host)
"$CC" -std=gnu11 -O2 -Wall -Wextra -Werror ${CFLAGS:-} \
	-o "$OUT/lx06-sound" package/lx06-sound/src/sound.c -lcjson -lspeexdsp -lasound -lm
"$CC" -std=gnu11 -O2 -Wall -Wextra -Werror ${CFLAGS:-} -Ipackage/lx06-assistant/src -o "$OUT/lx06-play" \
	package/lx06-sound/src/lx06-play.c package/lx06-assistant/src/oggopus.c -lopus
