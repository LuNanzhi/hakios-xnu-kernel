#include "init.h"
#include "../../include/board/input.h"

#define SYS_wait4       7
#define SYS_unlink      10
#define SYS_mount       167
#define SYS_posix_spawn 244
#define O_CREAT_EXCL    (0x200 | 0x800)
#define EINTR           4
#define EIO             5
#define EINVAL          22
#define ETIMEDOUT       60

static int
report(const char *test, long result)
{
	char line[96];
	size_t at = append(line, 0, sizeof(line), "natrium smoke: ");
	at = append(line, at, sizeof(line), test);
	at = append(line, at, sizeof(line), result ? " FAIL " : " PASS");
	if (result) {
		at = append(line, at, sizeof(line), result < 0 ? "errno=" : "status=");
		at = append_number(line, at, sizeof(line), result < 0 ? -result : result);
	}
	append(line, at, sizeof(line), "\n");
	say(line);
	return result == 0;
}

static long
wait_exit(long pid, int expected)
{
	int status = 0;
	long result;

	do {
		result = syscall6(SYS_wait4, pid, (long)&status, 0, 0, 0, 0);
	} while (result == -EINTR);
	if (result < 0) {
		return result;
	}
	if (status == (expected << 8)) {
		return 0;
	}
	return status ? status : -EINVAL;
}

static long
spawn_and_wait(const char **args, int expected)
{
	char *env[] = { NULL };
	int pid = 0;
	long result = syscall6(SYS_posix_spawn, (long)&pid, (long)args[0], 0,
	    (long)args, (long)env, 0);
	return result ? result : wait_exit(pid, expected);
}

static long
ram_file(void)
{
	const char *path = "/tmp/natrium-smoke";
	static const char content[] = "natrium ramfs";
	char buf[sizeof(content) + 1];
	long result = syscall6(SYS_mount, (long)"ramfs", (long)"/tmp", 0, (long)"ramfs", 0, 0);
	if (result) {
		return result;
	}
	long fd = syscall6(SYS_open, (long)path, O_WRONLY | O_CREAT_EXCL, 0600, 0, 0, 0);
	if (fd < 0) {
		return fd;
	}
	long written = syscall6(SYS_write, fd, (long)content, sizeof(content), 0, 0, 0);
	result = syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
	if (written != sizeof(content)) {
		result = written < 0 ? written : -EIO;
	}
	if (!result) {
		fd = syscall6(SYS_open, (long)path, 0, 0, 0, 0, 0);
		if (fd < 0) {
			result = fd;
		} else {
			long got = syscall6(SYS_read, fd, (long)buf, sizeof(buf), 0, 0, 0);
			result = syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
			if (got != sizeof(content) || !bytes_same(buf, content, sizeof(content))) {
				result = got < 0 ? got : -EIO;
			}
		}
	}
	long removed = syscall6(SYS_unlink, (long)path, 0, 0, 0, 0, 0);
	return result ? result : removed;
}

static int
worker(void)
{
	const int64_t start = now_us();
	volatile uint64_t value = 1;

	if (!start) {
		return ETIMEDOUT;
	}
	for (unsigned batch = 0; batch < 65536; batch++) {
		for (unsigned i = 0; i < 65536; i++) {
			value = value * 1664525 + 1013904223;
		}
		if (now_us() - start >= 8000000) {
			return 0;
		}
	}
	return ETIMEDOUT;
}

static long
load_workers(void)
{
	long pids[4];
	long result = 0;
	unsigned started = 0;
	uint64_t active = 0;

	if (!sysctl_number("hw.activecpu", &active) || active != 4) {
		return -EINVAL;
	}
	for (; started < sizeof(pids) / sizeof(pids[0]); started++) {
		int in_child;
		long pid = syscall_fork(&in_child);
		if (in_child) {
			syscall6(SYS_exit, worker(), 0, 0, 0, 0, 0);
			__builtin_trap();
		}
		if (pid < 0) {
			result = pid;
			break;
		}
		pids[started] = pid;
	}
	for (unsigned i = 0; i < started; i++) {
		long child_result = wait_exit(pids[i], 0);
		if (!result && child_result) {
			result = child_result;
		}
	}
	return result;
}

static void
touch_sample(const char *phase, const struct hakios_touch *event)
{
	char line[112];
	size_t at = append(line, 0, sizeof(line), "natrium touch: ");
	at = append(line, at, sizeof(line), phase);
	at = append(line, at, sizeof(line), " slot=");
	at = append_number(line, at, sizeof(line), event->finger);
	at = append(line, at, sizeof(line), " x=");
	at = append_number(line, at, sizeof(line), event->x);
	at = append(line, at, sizeof(line), " y=");
	at = append_number(line, at, sizeof(line), event->y);
	append(line, at, sizeof(line), "\n");
	say(line);
}

static long
touch_gesture(void)
{
	long fd = syscall6(SYS_open, (long)HAKIOS_TOUCH_DEVICE, 0, 0, 0, 0, 0);
	if (fd < 0) {
		return fd;
	}
	say("natrium touch: READY - swipe with one finger and lift\n");
	struct hakios_touch start = { 0 }, move = { 0 };
	int down = 0, moved = 0;
	long result;
	for (;;) {
		struct hakios_touch event;
		result = syscall6(SYS_read, fd, (long)&event, sizeof(event), 0, 0, 0);
		if (result == -EINTR) {
			continue;
		}
		if (result != sizeof(event)) {
			result = result < 0 ? result : -EIO;
			break;
		}
		if (event.type < HAKIOS_TOUCH_DOWN || event.type > HAKIOS_TOUCH_UP ||
		    event.x > 65535u || event.y > 65535u || !event.time) {
			continue;
		}
		if (!down && event.type == HAKIOS_TOUCH_DOWN) {
			start = event;
			down = 1;
			continue;
		}
		if (!down || event.finger != start.finger || event.time < start.time) {
			continue;
		}
		if (event.type == HAKIOS_TOUCH_MOVE) {
			move = event;
			moved |= event.x != start.x || event.y != start.y;
		}
		if (event.type == HAKIOS_TOUCH_UP) {
			if (moved && event.time >= move.time && event.x == move.x && event.y == move.y) {
				touch_sample("DOWN", &start);
				touch_sample("MOVE", &move);
				touch_sample("UP", &event);
				result = 0;
				break;
			}
			down = moved = 0;
		}
	}
	syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
	return result;
}

static long
touch_two_fingers(void)
{
	long fd = syscall6(SYS_open, (long)HAKIOS_TOUCH_DEVICE, 0, 0, 0, 0, 0);
	if (fd < 0) {
		return fd;
	}
	struct hakios_touch last[10] = { 0 };
	unsigned held = 0, moved = 0, pair = 0;
	long result;
	say("natrium touch: MULTITOUCH READY - slide two fingers together, then lift both\n");
	for (;;) {
		struct hakios_touch event;
		result = syscall6(SYS_read, fd, (long)&event, sizeof(event), 0, 0, 0);
		if (result == -EINTR) {
			continue;
		}
		if (result != sizeof(event)) {
			result = result < 0 ? result : -EIO;
			break;
		}
		if (event.type < HAKIOS_TOUCH_DOWN || event.type > HAKIOS_TOUCH_UP) {
			continue;
		}
		if (event.finger >= 10 || event.x > 65535u || event.y > 65535u || !event.time) {
			result = -EINVAL;
			break;
		}
		unsigned bit = 1u << event.finger;
		struct hakios_touch *previous = &last[event.finger];
		if (event.type == HAKIOS_TOUCH_DOWN) {
			if (held & bit) {
				result = -EINVAL;
				break;
			}
			held |= bit;
			moved &= ~bit;
			*previous = event;
			touch_sample("MULTI DOWN", &event);
			if (!pair && __builtin_popcount(held) == 2) {
				pair = held;
				moved &= ~pair;
			}
			continue;
		}
		if (!(held & bit)) {
			continue;
		}
		if (event.time < previous->time) {
			result = -EINVAL;
			break;
		}
		if (event.type == HAKIOS_TOUCH_MOVE) {
			if (event.x != previous->x || event.y != previous->y) {
				moved |= bit;
			}
			*previous = event;
			continue;
		}
		if (event.x != previous->x || event.y != previous->y) {
			result = -EINVAL;
			break;
		}
		touch_sample("MULTI LAST", previous);
		touch_sample("MULTI UP", &event);
		held &= ~bit;
		if (pair && !(held & pair)) {
			if ((moved & pair) == pair) {
				result = 0;
				break;
			}
			pair = 0;
		}
	}
	syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
	return result;
}

void
natrium_smoke(void)
{
	long fd = syscall6(SYS_open, (long)"/etc/natrium-smoke", 0, 0, 0, 0, 0);
	if (fd < 0) {
		return;
	}
	syscall6(SYS_close, fd, 0, 0, 0, 0, 0);

	const char *child[] = { "/sbin/launchd", "echo", "natrium smoke child", NULL };
	const char *probe[] = { "/bin/natrium-dyld-probe", NULL };
	say("natrium smoke: BEGIN\n");
	int passed = report("spawn+wait", spawn_and_wait(child, 0));
	passed &= report("ramfs write+read+unlink", ram_file());
	passed &= report("dylinker entry", spawn_and_wait(probe, 42));
	passed &= report("four workers for 8s", load_workers());
	say(passed ? "natrium smoke: COMPLETE PASS\n" : "natrium smoke: COMPLETE FAIL\n");
	fd = syscall6(SYS_open, (long)"/etc/natrium-touch-smoke", 0, 0, 0, 0, 0);
	if (fd >= 0) {
		syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
		if (report("touch gesture", touch_gesture())) {
			report("two-finger gesture", touch_two_fingers());
		}
	}
}
