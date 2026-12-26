/* Linux and other Unixes: players from playerctl (MPRIS on D-Bus), children
 * through posix_spawn. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "macht.h"

#ifndef PLAYERCTL
#define PLAYERCTL "playerctl"
#endif
#ifndef CURL
#define CURL "curl"
#endif
#ifndef DBUS_SEND
#define DBUS_SEND "dbus-send"
#endif

extern char **environ;
const char plat_players_name[] = "MPRIS players";
static int dir_fd = -1;

void plat_log(const char *line) { fprintf(stderr, "macht: %s\n", line); }

int64_t mono_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t); /* stands still during suspend */
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static void on_signal(int sig)
{
	(void)sig;
	stop = 1;
}

int plat_init(void)
{
	int fd;
	while ((fd = open("/dev/null", O_RDWR)) >= 0 && fd < 3)
		; /* children need stdin, stdout and stderr to exist */
	if (fd > 2)
		close(fd);
	struct sigaction sa = { 0 };
	sa.sa_handler = on_signal; /* no SA_RESTART: sleeps and polls wake up */
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
	return 0;
}

static int mkdirs(char *path)
{
	for (char *p = path + 1; *p; p++)
		if (*p == '/') {
			*p = 0;
			int bad = mkdir(path, 0700) && errno != EEXIST;
			*p = '/';
			if (bad)
				return -1;
		}
	return mkdir(path, 0700) && errno != EEXIST ? -1 : 0;
}

int plat_state_dir(char *dir, size_t size)
{
	const char *state = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
	if (!home || !*home) {
		struct passwd *pw = getpwuid(getuid());
		home = pw ? pw->pw_dir : NULL;
	}
	if (state && state[0] == '/')
		snprintf(dir, size, "%s/macht", state);
	else if (home)
		snprintf(dir, size, "%s/.local/state/macht", home);
	else {
		logmsg("no HOME to keep the queue in");
		return -1;
	}
	if (mkdirs(dir) || (dir_fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		logmsg("cannot create %s: %s", dir, strerror(errno));
		return -1;
	}
	return 0;
}

int plat_lock(const char *path)
{
	int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (fd < 0)
		return -1;
	if (flock(fd, LOCK_EX | LOCK_NB) == 0)
		return 0; /* held until we exit */
	int busy = errno == EWOULDBLOCK;
	close(fd);
	return busy ? 1 : -1;
}

int plat_sync(int fd) { return fsync(fd); }
void plat_sync_dir(void) { fsync(dir_fd); }
int plat_truncate(int fd, long long len) { return ftruncate(fd, len); }
int plat_replace(const char *from, const char *to) { return rename(from, to); }

void plat_sleep_until(int64_t when)
{
	struct timespec ts = { when / 1000, (when % 1000) * 1000000 };
	while (!stop && clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR)
		;
}

/* Runs argv with `in` on stdin and up to outcap-1 bytes of its stdout in out.
 * Returns the exit status, or -1 if it did not run, timed out or was aborted. */
static int run(char *const argv[], const char *in, size_t inlen, char *out, size_t outcap,
	       int timeout_ms, int quiet, int abortable)
{
	int ip[2], op[2];
	size_t n = 0;
	out[0] = 0;
	if (pipe2(ip, O_CLOEXEC))
		return -1;
	if (pipe2(op, O_CLOEXEC)) {
		close(ip[0]);
		close(ip[1]);
		return -1;
	}

	posix_spawn_file_actions_t fa;
	posix_spawnattr_t at;
	sigset_t def, none;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, ip[0], 0);
	posix_spawn_file_actions_adddup2(&fa, op[1], 1);
	if (quiet)
		posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
	posix_spawnattr_init(&at);
	sigemptyset(&def);
	sigaddset(&def, SIGPIPE); /* we ignore it; the child must not inherit that */
	sigemptyset(&none);
	posix_spawnattr_setsigdefault(&at, &def);
	posix_spawnattr_setsigmask(&at, &none);
	posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
	pid_t pid;
	int err = posix_spawnp(&pid, argv[0], &fa, &at, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	posix_spawnattr_destroy(&at);
	close(ip[0]);
	close(op[1]);
	static char failing[PATH_MAX]; /* say it once, not every 2 s */
	if (err) {
		if (strcmp(failing, argv[0]) != 0)
			logmsg("cannot run %s: %s", argv[0], strerror(err));
		snprintf(failing, sizeof failing, "%s", argv[0]);
		close(ip[1]);
		close(op[0]);
		return -1;
	}
	if (strcmp(failing, argv[0]) == 0)
		failing[0] = 0;

	int infd = ip[1], outfd = op[0], dead = 0;
	size_t off = 0;
	int64_t deadline = mono_ms() + timeout_ms;
	fcntl(infd, F_SETFL, O_NONBLOCK);
	if (inlen == 0) {
		close(infd);
		infd = -1;
	}
	while (outfd >= 0) {
		int64_t left = deadline - mono_ms();
		if ((abortable && stop) || left <= 0) {
			if (left <= 0)
				logmsg("%s took too long, killed it", argv[0]);
			dead = 1;
			break;
		}
		struct pollfd p[2] = { { outfd, POLLIN, 0 }, { infd, POLLOUT, 0 } };
		if (poll(p, infd >= 0 ? 2 : 1, left > 1000 ? 1000 : (int)left) < 0) {
			if (errno == EINTR)
				continue;
			dead = 1;
			break;
		}
		if (infd >= 0 && p[1].revents) {
			ssize_t w = write(infd, in + off, inlen - off);
			if (w > 0)
				off += w;
			else if (w < 0 && errno != EAGAIN && errno != EINTR)
				off = inlen; /* the child stopped reading */
			if (off >= inlen) {
				close(infd);
				infd = -1;
			}
		}
		if (p[0].revents) {
			char sink[512];
			int keep = n + 1 < outcap;
			ssize_t r = read(outfd, keep ? out + n : sink, keep ? outcap - 1 - n : sizeof sink);
			if (r > 0) {
				if (keep)
					n += r;
			} else if (r == 0 || (errno != EINTR && errno != EAGAIN)) {
				close(outfd);
				outfd = -1;
			}
		}
	}
	if (infd >= 0)
		close(infd);
	if (outfd >= 0)
		close(outfd);
	out[n] = 0;

	int status = 0;
	if (dead)
		kill(pid, SIGKILL);
	for (;;) {
		pid_t r = waitpid(pid, &status, dead ? 0 : WNOHANG);
		if (r == pid)
			break;
		if (r < 0 && errno != EINTR)
			return -1;
		if (r == 0) {
			if (mono_ms() >= deadline || (abortable && stop)) {
				kill(pid, SIGKILL);
				dead = 1;
			} else {
				poll(NULL, 0, 10);
			}
		}
	}
	if (dead)
		return -1;
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

int plat_curl(const char *config, size_t len, char *out, size_t outcap, int abortable)
{
	char *argv[] = { CURL, "-q", "--config", "-", NULL };
	return run(argv, config, len, out, outcap, 30000, 0, abortable);
}

/* ---- players ---- */

static char pcout[1 << 16], dbusout[1 << 15];

/* Microseconds as playerctl prints them, in milliseconds; -1 if unknown. */
static long long parse_us(const char *s)
{
	char *end;
	double v = strtod(s, &end);
	if (end == s || !(v >= 0 && v < 1e14))
		return -1;
	return (long long)(v / 1000);
}

#define FS "\x1f"
static char format[] = "{{playerInstance}}" FS "{{playerName}}" FS "{{status}}" FS "{{position}}" FS
		       "{{mpris:length}}" FS "{{xesam:artist}}" FS "{{xesam:title}}" FS "{{xesam:album}}" FS
		       "{{xesam:albumArtist}}" FS "{{xesam:url}}\x1e";

int plat_players(void)
{
	char *argv[] = { PLAYERCTL, "--all-players", "metadata", "--format", format, NULL };
	if (run(argv, NULL, 0, pcout, sizeof pcout, 5000, 1, 1) < 0)
		return -1;
	for (char *p = pcout, *end; (end = strchr(p, '\x1e')); p = end + 1) {
		*end = 0;
		while (*p == '\n')
			p++;
		char *f[10];
		int n = 0;
		for (char *q = p;;) {
			f[n++] = q;
			if (n == 10 || !(q = strchr(q, '\x1f')))
				break;
			*q++ = 0;
		}
		if (n < 10 || strchr(f[9], '\x1f'))
			continue;
		struct track t = {
			.inst = f[0], .name = f[1], .playing = strcmp(f[2], "Playing") == 0,
			.pos_ms = parse_us(f[3]), .length_ms = parse_us(f[4]),
			.artist = f[5], .title = f[6], .album = f[7], .album_artist = f[8], .url = f[9],
		};
		if (t.length_ms == 0)
			t.length_ms = -1;
		see(&t);
	}
	return 0;
}

/* The first string of `key` in dbus-send's dump of the Metadata dict. */
static int first_value(const char *out, const char *key, char *dst)
{
	char pat[64], tmp[MAX_TEXT * 4];
	snprintf(pat, sizeof pat, "string \"%s\"\n", key);
	const char *p = strstr(out, pat);
	if (!p)
		return 0;
	for (p += strlen(pat); *p; p++) { /* line by line, until the dict entry ends */
		const char *end = strchr(p, '\n');
		if (!end)
			end = p + strlen(p);
		while (*p == ' ')
			p++;
		if (*p == ')')
			return 0;
		const char *s = strstr(p, "string \"");
		if (s && s < end) {
			s += 8;
			size_t n = end - s;
			if (n > 0 && s[n - 1] == '"')
				n--;
			if (n >= sizeof tmp)
				n = sizeof tmp - 1;
			memcpy(tmp, s, n);
			tmp[n] = 0;
			clean_text(dst, tmp);
			return dst[0] != 0;
		}
		if (!*end)
			return 0;
		p = end;
	}
	return 0;
}

/* playerctl joins lists with ", ", which also occurs inside one name
 * ("Tyler, The Creator"). When it shows up, ask the player for the list
 * itself and keep only the first artist. Once per track, not per poll. */
void plat_first_artists(const char *inst, char *artist, char *album_artist)
{
	if (!strstr(artist, ", ") && !strstr(album_artist, ", "))
		return;
	char dest[512], value[MAX_TEXT + 1];
	snprintf(dest, sizeof dest, "--dest=org.mpris.MediaPlayer2.%s", inst);
	char *argv[] = { DBUS_SEND, "--session", "--print-reply", dest, "/org/mpris/MediaPlayer2",
		"org.freedesktop.DBus.Properties.Get", "string:org.mpris.MediaPlayer2.Player",
		"string:Metadata", NULL };
	if (run(argv, NULL, 0, dbusout, sizeof dbusout, 3000, 1, 1) != 0)
		return; /* keep what playerctl said */
	if (first_value(dbusout, "xesam:artist", value))
		memcpy(artist, value, sizeof value);
	if (first_value(dbusout, "xesam:albumArtist", value))
		memcpy(album_artist, value, sizeof value);
}
