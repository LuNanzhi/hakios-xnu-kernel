#include <fcntl.h>
#include <unistd.h>

int
main(void)
{
	static const char marker[] = "natrium runtime: libSystem calls passed\n";
	int fd = open("/dev/console", O_WRONLY);

	if (fd < 0) {
		return 71;
	}
	ssize_t written = write(fd, marker, sizeof(marker) - 1);
	int closed = close(fd);
	return written == (ssize_t)(sizeof(marker) - 1) && closed == 0 ? 73 : 72;
}
