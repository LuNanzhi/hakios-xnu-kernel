#include "init.h"

#define SYS_wait4       7
#define SYS_unlink      10
#define SYS_mount       167
#define SYS_mkdir       136
#define SYS_posix_spawn 244
#define SYS_select      93
#define SYS_kill        37
#define SYS_proc_info   336
#define SYS_rename      128
#define SYS_chown       16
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

static int
marker(const char *path)
{
	long fd = syscall6(SYS_open, (long)path, 0, 0, 0, 0, 0);
	if (fd < 0) {
		return 0;
	}
	syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
	return 1;
}

static long
gpt_sample(const char *path, long size, uint64_t expected)
{
	static uint8_t table[3 * 4096];
	long fd = syscall6(SYS_open, (long)path, 0, 0, 0, 0, 0);
	if (fd < 0) {
		return fd;
	}
	long got = syscall6(SYS_read, fd, (long)table, size, 0, 0, 0);
	long eof = syscall6(SYS_read, fd, (long)table + size - 1, 1, 0, 0, 0);
	syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
	if (got < 0) {
		return got;
	}
	if (got != size || eof != 0 || fnv1a(FNV1A_START, table, got) != expected) {
		return -EIO;
	}
	return 0;
}

static long
block_sample(const char *path, uint64_t expected)
{
	/* Deliberately cross native-sector boundaries at an unaligned byte offset. */
	static uint8_t sample[9000];
	long fd = syscall6(SYS_open, (long)path, 0, 0, 0, 0, 0);
	if (fd < 0) {
		return fd;
	}
	long got = syscall6(153 /* pread */, fd, (long)sample, sizeof(sample), 1, 0, 0);
	syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
	if (got < 0) {
		return got;
	}
	if (got != sizeof(sample) || fnv1a(FNV1A_START, sample, got) != expected) {
		return -EIO;
	}
	long writable = syscall6(SYS_open, (long)path, O_WRONLY, 0, 0, 0, 0);
	if (writable >= 0) {
		syscall6(SYS_close, writable, 0, 0, 0, 0, 0);
		return -EIO;
	}
	return 0;
}

static long
runtime_smoke(void)
{
	static const char mountpoint[] = "/System/Cryptexes/OS";
	static const char cache[] = "/System/Cryptexes/OS/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64";
	const char *probe[] = { "/bin/natrium-libsystem-probe", NULL };
	char data[16];
	long result = syscall6(SYS_mount, (long)"apfs", (long)mountpoint, 1 /* MNT_RDONLY */,
	    (long)"/dev/natrium-apfs", 0, 0);
	if (!report("Darwin cryptex mount", result)) {
		return result;
	}
	long fd = syscall6(SYS_open, (long)cache, 0, 0, 0, 0, 0);
	if (fd < 0) {
		result = fd;
	} else {
		long got = syscall6(SYS_read, fd, (long)data, sizeof(data), 0, 0, 0);
		syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
		if (got != sizeof(data) || !bytes_same(data, "dyld_v1", 7)) {
			result = got < 0 ? got : -EIO;
		}
	}
	if (report("ARM64 cache header", result)) {
		result = spawn_and_wait(probe, 73);
		report("libSystem exit 73", result);
	}
	/* The shared region can hold the cache vnodes after the probe exits. */
	return result;
}

static long
write_timezone(int offset)
{
	/* A minimal TZif file with one UTC offset and one abbreviation. */
	unsigned char tz[54] = {
		[0] = 'T', [1] = 'Z', [2] = 'i', [3] = 'f', [39] = 1, [43] = 4,
		[50] = 'T', [51] = 'S', [52] = 'T',
	};
	tz[46] = (unsigned char)(offset >> 8);
	tz[47] = (unsigned char)offset;
	const char *localtime = "/private/var/db/timezone/localtime";
	long fd = syscall6(SYS_open, (long)localtime, O_WRONLY | 0x200 /* O_CREAT */ |
	    0x400 /* O_TRUNC */, 0644, 0, 0, 0);
	if (fd < 0) {
		return fd;
	}
	long wrote = syscall6(SYS_write, fd, (long)tz, sizeof(tz), 0, 0, 0);
	long closed = syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
	if (wrote != (long)sizeof(tz) || closed != 0) {
		return wrote < 0 ? wrote : (closed ? closed : -EIO);
	}
	return 0;
}

static int
same_string(const char *a, const char *b)
{
	while (*a && *b && *a == *b) { a++; b++; }
	return *a == *b;
}

static long
find_notifyd(void)
{
	for (int pid = 2; pid < 128; pid++) {
		char info[256];
		long got = syscall6(SYS_proc_info, 2, pid, 3 /* PROC_PIDTBSDINFO */, 0,
		    (long)info, sizeof(info));
		if (got > 64 && same_string(info + 48, "notifyd")) { return pid; }
	}
	return -EINVAL;
}

static long
notifyd_status(void)
{
	long pid = find_notifyd();
	if (pid < 0) { return pid; }
	long result = syscall6(SYS_kill, pid, 30 /* Darwin SIGUSR1 */, 0, 0, 0, 0);
	if (result) { return result; }
	struct { long seconds; int micros; } interval = {1, 0};
	(void)syscall6(SYS_select, 0, 0, 0, 0, (long)&interval, 0);
	char path[80] = "/var/run/notifyd_";
	size_t at = 17;
	at = append_number(path, at, sizeof(path), pid);
	append(path, at, sizeof(path), ".status");
	long fd = syscall6(SYS_open, (long)path, 0, 0, 0, 0, 0);
	if (fd < 0) { return fd; }
	char buf[8192];
	long got = syscall6(SYS_read, fd, (long)buf, sizeof(buf) - 1, 0, 0, 0);
	(void)syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
	if (got <= 0) { return got < 0 ? got : -EIO; }
	for (long i = 0; i + 25 < got; i++) {
		if (i < 5 || !bytes_same(buf + i - 5, "name:", 5) ||
		    !bytes_same(buf + i, "com.apple.system.timezone", 25) || buf[i + 25] != '\n') { continue; }
		long end = i;
		unsigned lines = 0;
		while (end < got && lines < 24) {
			if (buf[end++] == '\n') {
				lines++;
				if (end < got && buf[end] == '\n') break;
				if (end + 5 <= got && bytes_same(buf + end, "name:", 5)) break;
			}
		}
		char entry[2048];
		long len = end - i < (long)sizeof(entry) - 1 ? end - i : (long)sizeof(entry) - 1;
		for (long j = 0; j < len; j++) { entry[j] = buf[i + j]; }
		entry[len] = 0;
		say("natrium smoke: notifyd timezone status: ");
		say(entry);
		/* Name the process behind every client of this notification. */
		long at = i;
		while (at < end) {
			long eol = at;
			while (eol < end && buf[eol] != '\n') { eol++; }
			if (eol > at && buf[at] >= '0' && buf[at] <= '9') {
				long comma = at;
				while (comma < eol && buf[comma] != ',') { comma++; }
				if (comma < eol) {
					long q = comma + 1;
					long pid = 0;
					unsigned digits = 0;
					while (q < eol && buf[q] >= '0' && buf[q] <= '9') {
						pid = pid * 10 + (buf[q] - '0');
						q++;
						digits++;
					}
					if (digits && pid > 0 && pid < 1024) {
						char info[256];
						long info_len = syscall6(SYS_proc_info, 2, pid, 3 /* PROC_PIDTBSDINFO */, 0,
						    (long)info, sizeof(info));
						char line[128];
						size_t pos = append(line, 0, sizeof(line),
						    "natrium smoke: notifyd timezone client pid=");
						pos = append_number(line, pos, sizeof(line), (uint64_t)pid);
						pos = append(line, pos, sizeof(line), " name=");
						if (info_len > 64) {
							unsigned k = 0;
							for (; k < 31 && k + 48 < (unsigned)info_len && info[48 + k]; k++) {
								if (pos + 1 < sizeof(line)) { line[pos++] = info[48 + k]; }
							}
						} else {
							for (const char *u = "?"; *u; u++) {
								if (pos + 1 < sizeof(line)) { line[pos++] = *u; }
							}
						}
						pos = append(line, pos, sizeof(line), " token=");
						long tq = q;
						while (tq < eol && buf[tq] != ',') { tq++; }
						unsigned token = 0;
						if (tq < eol) {
							long r = tq + 1;
							while (r < eol && buf[r] >= '0' && buf[r] <= '9') {
								token = token * 10u + (unsigned)(buf[r] - '0');
								r++;
							}
						}
						pos = append_number(line, pos, sizeof(line), token);
						if (pos >= sizeof(line)) { pos = sizeof(line) - 1; }
						line[pos] = 0;
						say(line);
					}
				}
			}
			at = eol + 1;
		}
		return 0;
	}
	return -EINVAL;
}

static void
list_processes(void)
{
	for (long pid = 1; pid < 64; pid++) {
		char info[256];
		long got = syscall6(SYS_proc_info, 2, pid, 3 /* PROC_PIDTBSDINFO */, 0,
		    (long)info, sizeof(info));
		if (got <= 64) { continue; }
		char line[96];
		size_t at = append(line, 0, sizeof(line), "natrium smoke: process pid=");
		at = append_number(line, at, sizeof(line), (uint64_t)pid);
		at = append(line, at, sizeof(line), " name=");
		for (unsigned k = 0; k < 31 && info[48 + k]; k++) {
			char one[2] = { info[48 + k], 0 };
			at = append(line, at, sizeof(line), one);
		}
		append(line, at, sizeof(line), "\n");
		say(line);
	}
}

static long
native_logd_fixture(void)
{
	static const char *const owned[] = {
		"/private/var/db/diagnostics", "/private/var/db/diagnostics/timesync", "/private/var/db/uuidtext",
	};
	long result = syscall6(SYS_mkdir, (long)"/private/var/db/timezone", 0755, 0, 0, 0, 0);
	if (result) {
		return result;
	}
	for (unsigned i = 0; i < sizeof(owned) / sizeof(owned[0]); i++) {
		result = syscall6(SYS_mkdir, (long)owned[i], 0755, 0, 0, 0, 0);
		if (result) {
			return result;
		}
		result = syscall6(SYS_chown, (long)owned[i], 272, 272, 0, 0, 0);
		if (result) {
			return result;
		}
	}
	/* Match init/init.c: these directories were just created on empty ramfs,
	 * so there are no legacy logs for logd_helper to convert. */
	static const char *const markers[] = {
		"/private/var/db/diagnostics/.migrated",
		"/private/var/db/diagnostics/timesync/.migrated",
		"/private/var/db/uuidtext/.migrated",
	};
	for (unsigned i = 0; i < sizeof(markers) / sizeof(markers[0]); i++) {
		long fd = syscall6(SYS_open, (long)markers[i], O_WRONLY | O_CREAT_EXCL, 0644, 0, 0, 0);
		if (fd < 0) return fd;
		result = syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
		if (result) return result;
		result = syscall6(SYS_chown, (long)markers[i], 272, 272, 0, 0, 0);
		if (result) return result;
	}
	say("natrium smoke: fresh log directories marked PASS\n");
	result = write_timezone(0);
	if (result) {
		return result;
	}
	int is_child = 0;
	long pid = syscall_fork(&is_child);
	if (pid < 0 || !is_child) {
		return pid < 0 ? pid : 0;
	}
	static const long delays[] = { 65, 30, 30 };
	for (unsigned i = 0; i < sizeof(delays) / sizeof(delays[0]); i++) {
		struct { long seconds; int micros; } interval = { delays[i], 0 };
		result = syscall6(SYS_select, 0, 0, 0, 0, (long)&interval, 0);
		if (!report("native logd stimulus wait", result)) {
			break;
		}
		if (i == 0 || (i == 2 && marker("/etc/natrium-backboard"))) {
			say(i == 0 ? "natrium smoke: early process sample\n" : "natrium smoke: late process sample\n");
			list_processes();
		}
		if (!report("notifyd status snapshot", notifyd_status())) { break; }
		if (!report("native logd timezone file written", write_timezone((i + 1) * 3600))) {
			break;
		}
		if (!report("notifyd status after write", notifyd_status())) { break; }

	}
	syscall6(SYS_exit, 0, 0, 0, 0, 0, 0);
	return -EIO;
}

static long
bootstrap_var(void)
{
	long result = syscall6(SYS_mount, (long)"ramfs", (long)"/private/var", 0,
	    (long)"ramfs", 0, 0);
	if (result) {
		return result;
	}
	static const char *const folders[] = {
		"/private/var/run", "/private/var/log", "/private/var/log/com.apple.xpc.launchd",
		"/private/var/tmp", "/private/var/db",
		"/private/var/mobile", "/private/var/mobile/Library", "/private/var/mobile/Library/Preferences",
		"/private/var/root", "/private/var/root/Library", "/private/var/root/Library/Preferences",
		"/private/var/db/timed", "/private/var/db/analyticsd",
	};
	for (unsigned i = 0; i < sizeof(folders) / sizeof(folders[0]); i++) {
		result = syscall6(SYS_mkdir, (long)folders[i], 0755, 0, 0, 0, 0);
		if (result) {
			return result;
		}
	}
	for (unsigned i = 5; i < 8; i++) {
		(void)syscall6(SYS_chown, (long)folders[i], 501, 501, 0, 0, 0);
	}
	(void)syscall6(SYS_chown, (long)"/private/var/db/timed", 266, 266, 0, 0, 0);
	(void)syscall6(SYS_chown, (long)"/private/var/db/analyticsd", 263, 263, 0, 0, 0);
	if (marker("/etc/natrium-backboard")) {
		static const char *const mobile[] = {
			"/private/var/mobile/Library/Caches", "/private/var/mobile/Library/Logs",
			"/private/var/mobile/Library/BackBoard",
		};
		for (unsigned i = 0; i < sizeof(mobile) / sizeof(mobile[0]); i++) {
			result = syscall6(SYS_mkdir, (long)mobile[i], 0755, 0, 0, 0, 0);
			if (result) return result;
			result = syscall6(SYS_chown, (long)mobile[i], 501, 501, 0, 0, 0);
			if (result) return result;
		}
	}
	return 0;
}

void
natrium_smoke(void)
{
	if (marker("/etc/natrium-runtime-smoke")) {
		say("natrium runtime: BEGIN\n");
		long result = runtime_smoke();
		if (report("Darwin runtime", result) && marker("/etc/natrium-launchd-test") &&
		    report("writable var", bootstrap_var())) {
			if (marker("/etc/natrium-native-logd-test")) {
				report("native logd fixture", native_logd_fixture());
			}
			const char *args[] = { "/sbin/launchd", NULL };
			const char *env[] = { "PATH=/usr/bin:/bin:/usr/sbin:/sbin", NULL };
			say("natrium bootstrap: handing PID 1 to Apple launchd\n");
			result = syscall6(59 /* execve */, (long)"/sbin/apple-launchd", (long)args, (long)env, 0, 0, 0);
			report("Apple launchd exec", result);
		}
	}
	if (!marker("/etc/natrium-smoke")) {
		return;
	}

	const char *child[] = { "/sbin/launchd", "echo", "natrium smoke child", NULL };
	const char *probe[] = { "/bin/natrium-dyld-probe", NULL };
	say("natrium smoke: BEGIN\n");
	int passed = report("spawn+wait", spawn_and_wait(child, 0));
	passed &= report("ramfs write+read+unlink", ram_file());
	passed &= report("dylinker entry", spawn_and_wait(probe, 42));
	if (marker("/etc/natrium-xnu-ufs")) {
		passed &= report("XNU UFS LUN 0 GPT", gpt_sample("/dev/natrium-gpt0", 2 * 4096, 0x74dc915ad780a813ull));
		passed &= report("XNU UFS LUN 4 GPT", gpt_sample("/dev/natrium-gpt4", 3 * 4096, 0x6ab274ec11da7b29ull));
		passed &= report("XNU UFS recovery block", block_sample("/dev/natrium-recovery", 0xb77ca628fafd30d0ull));
		passed &= report("XNU UFS boot block", block_sample("/dev/natrium-boot", 0x55aa2ced2163aae3ull));
	}
	passed &= report("four workers for 8s", load_workers());
	say(passed ? "natrium smoke: COMPLETE PASS\n" : "natrium smoke: COMPLETE FAIL\n");
}
