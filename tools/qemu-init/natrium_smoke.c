#include "init.h"

#define SYS_wait4       7
#define SYS_unlink      10
#define SYS_mount       167
#define SYS_mkdir       136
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
	};
	for (unsigned i = 0; i < sizeof(folders) / sizeof(folders[0]); i++) {
		result = syscall6(SYS_mkdir, (long)folders[i], 0755, 0, 0, 0, 0);
		if (result) {
			return result;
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
			const char *args[] = { "/sbin/launchd", NULL };
			const char *env[] = { "PATH=/usr/bin:/bin:/usr/sbin:/sbin",
			    "DYLD_INSERT_LIBRARIES=/usr/lib/natrium-task-ports.dylib", NULL };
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
