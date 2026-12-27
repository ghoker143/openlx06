/* Writes the switching to the file $POWER_SAVE_LOG. */
#include "../src/powersave.h"
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

int power_save(const char *iface, int on)
{
	(void)iface;
	int fd = open(getenv("POWER_SAVE_LOG"), O_WRONLY | O_CREAT | O_APPEND, 0600);
	if (write(fd, on ? "1" : "0", 1) != 1) abort();
	close(fd);
	return 0;
}
