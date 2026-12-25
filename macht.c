/* macht: tells femme what your mpris players are playing.
 *
 * every 2 s it asks playerctl about every player. the track that is playing is
 * sent as now-playing. a track played long enough is appended to a queue file
 * and sent from there, so nothing is lost while femme is down or we restart.
 *
 * memory is fixed: no allocation after startup besides stdio's file buffer.
 * playerctl and curl run as short-lived children, so nothing heavy (glib,
 * tls) ever stays resident in this process. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef PLAYERCTL
#define PLAYERCTL "playerctl"
#endif
#ifndef CURL
#define CURL "curl"
#endif
#ifndef DBUS_SEND
#define DBUS_SEND "dbus-send"
#endif

#define INTERVAL_MS 2000
#define MAX_GAP_MS 30000 /* longest poll gap still counted: our own slowest cycle */
#define MAX_PLAYERS 16
#define MAX_MISSES 3     /* polls a player may be absent before its play is forgotten */
#define MAX_TEXT 800     /* femme's limit for names, in bytes */
#define BATCH 50
#define BACKOFF_MAX_MS 300000

extern char **environ;
static volatile sig_atomic_t stop;
static int verbose, allow_video;
static const char *allow_list = "", *deny_list = "";
static const char *deny_default =
	"firefox,librewolf,waterfox,floorp,zen,chromium,chrome,google-chrome,brave,"
	"vivaldi,opera,msedge,microsoft-edge,epiphany,falkon,qutebrowser,midori,"
	"plasma-browser-integration,mpv,vlc,celluloid,totem,smplayer,haruna,kodi,"
	"mplayer,dragonplayer,clapper,showtime,parole,freetube,plexmediaplayer";
static const char *video_ext[] = { "mp4", "m4v", "mkv", "webm", "avi", "mov", "wmv", "flv", "mpg",
	"mpeg", "ts", "m2ts", "ogv", "3gp", "vob", NULL };

static void logmsg(const char *fmt, ...)
{
	char line[1024];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof line, fmt, ap);
	va_end(ap);
	fprintf(stderr, "macht: %s\n", line);
}
#define debug(...) do { if (verbose) logmsg(__VA_ARGS__); } while (0)

static int64_t mono_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t); /* stands still during suspend */
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

/* ---- text buffers ---- */

struct buf { char *p; size_t n, cap; int over; };

static void put(struct buf *b, const char *s, size_t len)
{
	if (b->over || b->n + len >= b->cap) {
		b->over = 1;
		return;
	}
	memcpy(b->p + b->n, s, len);
	b->n += len;
	b->p[b->n] = 0;
}

static void puts0(struct buf *b, const char *s) { put(b, s, strlen(s)); }

static void putf(struct buf *b, const char *fmt, ...)
{
	char tmp[64];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
	va_end(ap);
	if (n < 0 || n >= (int)sizeof tmp)
		b->over = 1;
	else
		put(b, tmp, n);
}

static void put_json(struct buf *b, const char *s)
{
	put(b, "\"", 1);
	for (; *s; s++) {
		unsigned char c = *s;
		if (c == '"' || c == '\\') {
			char e[2] = { '\\', c };
			put(b, e, 2);
		} else if (c < 0x20) {
			putf(b, "\\u%04x", c);
		} else {
			put(b, s, 1);
		}
	}
	put(b, "\"", 1);
}

/* Text inside a double-quoted curl config value. */
static void put_cfg(struct buf *b, const char *s, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (s[i] == '"' || s[i] == '\\')
			put(b, "\\", 1);
		put(b, s + i, 1);
	}
}

/* Copies src the way femme accepts names: control characters become spaces,
 * outer space is trimmed, at most MAX_TEXT bytes, cut on a character boundary. */
static void clean_text(char *dst, const char *src)
{
	const unsigned char *s = (const unsigned char *)src;
	size_t n = 0;
	while (*s && *s <= ' ')
		s++;
	for (; *s && n < MAX_TEXT; s++) {
		if (*s < 0x20 || *s == 0x7f) {
			dst[n++] = ' ';
		} else if (*s == 0xc2 && s[1] >= 0x80 && s[1] <= 0x9f) { /* C1 control */
			dst[n++] = ' ';
			s++;
		} else {
			dst[n++] = *s;
		}
	}
	if (*s && (*s & 0xc0) == 0x80) { /* cut inside a character: drop its start */
		while (n > 0 && ((unsigned char)dst[n - 1] & 0xc0) == 0x80)
			n--;
		if (n > 0 && (unsigned char)dst[n - 1] >= 0xc0)
			n--;
	}
	while (n > 0 && dst[n - 1] == ' ')
		n--;
	dst[n] = 0;
}

/* ---- children ---- */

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

/* ---- femme ---- */

static char cfgmem[1 << 17];
static struct buf cfg = { cfgmem, 0, sizeof cfgmem, 0 };
static char femme_url[1024], token[4096];
static int64_t retry_at;
static int failures;

/* Starts a curl config for one request. Nothing secret ends up in argv. */
static void request(const char *method, const char *path, int max_time)
{
	cfg.n = 0;
	cfg.over = 0;
	cfg.p[0] = 0;
	puts0(&cfg, "url = \"");
	put_cfg(&cfg, femme_url, strlen(femme_url));
	put_cfg(&cfg, path, strlen(path));
	putf(&cfg, "\"\nrequest = %s\n", method);
	puts0(&cfg, "header = \"Authorization: Bearer ");
	put_cfg(&cfg, token, strlen(token));
	puts0(&cfg, "\"\n");
	putf(&cfg, "max-time = %d\nconnect-timeout = 5\n", max_time);
	puts0(&cfg, "silent\nshow-error\noutput = /dev/null\nwrite-out = \"%{http_code}\"\n");
}

static void body_begin(void) { puts0(&cfg, "header = \"Content-Type: application/json\"\ndata-binary = \""); }
static void body_end(void) { puts0(&cfg, "\"\n"); }

/* The HTTP status, or 0 when femme could not be reached. */
static int send_request(int abortable)
{
	if (cfg.over) {
		logmsg("request too large, not sent");
		return 400;
	}
	char out[16];
	char *argv[] = { CURL, "-q", "--config", "-", NULL };
	run(argv, cfg.p, cfg.n, out, sizeof out, 30000, 0, abortable);
	long code = strtol(out, NULL, 10);
	return code >= 100 && code <= 599 ? (int)code : 0;
}

static int success(int code) { return code >= 200 && code < 300; }
/* femme refused this content; sending it again cannot help. */
static int rejected(int code) { return code == 400 || code == 413 || code == 422; }
static int due(void) { return mono_ms() >= retry_at; }

static void reachable(void)
{
	if (failures)
		logmsg("femme answers again");
	failures = 0;
	retry_at = 0;
}

static void unreachable(int code)
{
	int64_t delay = 2000LL << (failures < 8 ? failures : 8);
	if (delay > BACKOFF_MAX_MS)
		delay = BACKOFF_MAX_MS;
	failures++;
	retry_at = mono_ms() + delay;
	if (code == 0)
		logmsg("femme unreachable, retrying in %llds", (long long)delay / 1000);
	else if (code == 401 || code == 403)
		logmsg("femme refused the token (HTTP %d), check FEMME_TOKEN; retrying in %llds", code,
		       (long long)delay / 1000);
	else
		logmsg("femme answered HTTP %d, retrying in %llds", code, (long long)delay / 1000);
}

/* ---- queue ---- */

static char qpath[PATH_MAX], tpath[PATH_MAX], lastpath[PATH_MAX];
static int dirfd_ = -1;
static uint64_t last_key;     /* the latest play we queued, to spot it again after a restart */
static long long last_start;
static char linebuf[1 << 15];
static int one_by_one;        /* after a refused batch: plays left to send singly */

static int write_all(int fd, const char *p, size_t n)
{
	while (n > 0) {
		ssize_t w = write(fd, p, n);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		p += w;
		n -= w;
	}
	return 0;
}

static int enqueue(const char *line, size_t n)
{
	int fd = open(qpath, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
	if (fd < 0) {
		logmsg("cannot open %s: %s", qpath, strerror(errno));
		return -1;
	}
	struct stat st;
	int bad = fstat(fd, &st) || write_all(fd, line, n) || fsync(fd);
	if (bad) {
		logmsg("cannot write %s: %s", qpath, strerror(errno));
		if (ftruncate(fd, st.st_size) == 0) /* no half line left behind */
			fsync(fd);
	}
	close(fd);
	if (!bad)
		fsync(dirfd_);
	return bad ? -1 : 0;
}

/* Cuts an unfinished last line, left by a crash or a full disk. */
static void repair_queue(void)
{
	int fd = open(qpath, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return;
	char b[4096];
	off_t end = lseek(fd, 0, SEEK_END), pos = end, keep = -1;
	while (pos > 0 && keep < 0) {
		size_t k = pos > (off_t)sizeof b ? sizeof b : (size_t)pos;
		if (pread(fd, b, k, pos - k) != (ssize_t)k)
			break;
		for (size_t i = k; i > 0; i--)
			if (b[i - 1] == '\n') {
				keep = pos - k + i;
				break;
			}
		pos -= k;
		if (pos == 0 && keep < 0)
			keep = 0;
	}
	if (keep >= 0 && keep < end) {
		logmsg("dropping an unfinished line at the end of the queue");
		if (ftruncate(fd, keep) == 0)
			fsync(fd);
	}
	close(fd);
}

/* Removes the first n bytes of the queue. */
static int drop_front(off_t n)
{
	int fd = open(qpath, O_RDONLY | O_CLOEXEC);
	struct stat st;
	if (fd < 0 || fstat(fd, &st)) {
		if (fd >= 0)
			close(fd);
		return -1;
	}
	if (n >= st.st_size) {
		close(fd);
		if (unlink(qpath) && errno != ENOENT)
			return -1;
		fsync(dirfd_);
		return 0;
	}
	int out = open(tpath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	int bad = out < 0;
	char b[8192];
	ssize_t r = 0;
	for (off_t pos = n; !bad && (r = pread(fd, b, sizeof b, pos)) > 0; pos += r)
		bad = write_all(out, b, r);
	bad = bad || r < 0 || fsync(out);
	close(fd);
	if (out >= 0)
		close(out);
	if (bad || rename(tpath, qpath)) {
		logmsg("cannot rewrite %s: %s", qpath, strerror(errno));
		unlink(tpath);
		return -1;
	}
	fsync(dirfd_);
	return 0;
}

static int line_ok(const char *s, size_t n) { return n >= 2 && s[0] == '{' && s[n - 1] == '}'; }

/* Sends queued plays, oldest first, until the queue is empty or femme fails. */
static void flush_queue(void)
{
	for (int round = 0; round < 20 && !stop && due(); round++) {
		FILE *f = fopen(qpath, "re");
		if (!f)
			return;
		request("POST", "/v1/scrobbles", 15);
		body_begin();
		put_cfg(&cfg, "{\"scrobbles\":[", 14);
		off_t consumed = 0;
		int count = 0, skipped = 0, limit = one_by_one ? 1 : BATCH;
		while (count < limit) {
			off_t before = ftello(f);
			if (!fgets(linebuf, sizeof linebuf, f))
				break;
			size_t len = strlen(linebuf);
			int whole = len > 0 && linebuf[len - 1] == '\n';
			if (!whole && !feof(f)) { /* too long to be ours: skip it */
				int c;
				while ((c = getc(f)) != EOF && c != '\n')
					;
			}
			off_t after = ftello(f);
			if (whole)
				linebuf[--len] = 0;
			if (!whole || after - before != (off_t)len + 1 || !line_ok(linebuf, len)) {
				skipped++;
				consumed = after;
				continue;
			}
			if (cfg.n + 2 * len + 16 >= cfg.cap)
				break; /* full; this line goes in the next batch */
			if (count)
				put_cfg(&cfg, ",", 1);
			put_cfg(&cfg, linebuf, len);
			count++;
			consumed = after;
		}
		fclose(f);
		if (count == 0) {
			if (consumed == 0 || drop_front(consumed))
				return;
			logmsg("dropped %d damaged line(s) from the queue", skipped);
			continue;
		}
		put_cfg(&cfg, "]}", 2);
		body_end();

		int code = send_request(1);
		if (stop)
			return; /* aborted: the plays stay queued */
		if (success(code)) {
			reachable();
			debug("sent %d play(s)", count);
		} else if (rejected(code) && count > 1) {
			one_by_one = count; /* find the play femme refuses */
			continue;
		} else if (rejected(code)) {
			reachable();
			logmsg("femme refused a play (HTTP %d), dropping it", code);
		} else {
			unreachable(code);
			return;
		}
		if (one_by_one)
			one_by_one--;
		if (drop_front(consumed))
			return;
		if (skipped)
			logmsg("dropped %d damaged line(s) from the queue", skipped);
	}
}

/* ---- players ---- */

struct slot {
	int used, seen, misses, playing, scrobbled;
	char inst[128], name[64];
	char artist[MAX_TEXT + 1], title[MAX_TEXT + 1], album[MAX_TEXT + 1], album_artist[MAX_TEXT + 1];
	uint64_t key;
	long long length_ms, pos_ms, played_ms, start;
	int64_t last_ms, since_ms;
	unsigned gen;
};

static struct slot slots[MAX_PLAYERS];
static unsigned gen_counter;
static char pcout[1 << 16];
static char jsonmem[1 << 15];

/* A player is ignored when a deny entry matches and no allow entry does.
 * Entries are comma separated, case-insensitive name prefixes; "*" matches all. */
static int listed(const char *list, const char *name)
{
	for (const char *p = list; *p;) {
		while (*p == ',' || *p == ' ')
			p++;
		size_t n = strcspn(p, ", ");
		if ((n == 1 && *p == '*') || (n && strncasecmp(name, p, n) == 0))
			return 1;
		p += n;
	}
	return 0;
}

static int player_ok(const char *name)
{
	return listed(allow_list, name) || !(listed(deny_default, name) || listed(deny_list, name));
}

static int is_video(const char *url)
{
	size_t n = strcspn(url, "?#");
	const char *dot = NULL;
	for (size_t i = 0; i < n; i++)
		if (url[i] == '.')
			dot = url + i + 1;
		else if (url[i] == '/')
			dot = NULL;
	if (!dot)
		return 0;
	size_t k = url + n - dot;
	for (const char **e = video_ext; *e; e++)
		if (strlen(*e) == k && strncasecmp(dot, *e, k) == 0)
			return 1;
	return 0;
}

static uint64_t hash(uint64_t h, const char *s)
{
	if (!h)
		h = 14695981039346656037ULL;
	do {
		h ^= (unsigned char)*s;
		h *= 1099511628211ULL;
	} while (*s++);
	return h;
}

/* Microseconds as playerctl prints them, in milliseconds; -1 if unknown. */
static long long parse_us(const char *s)
{
	char *end;
	double v = strtod(s, &end);
	if (end == s || !(v >= 0 && v < 1e14))
		return -1;
	return (long long)(v / 1000);
}

/* femme's rule: longer than 30 s, played half of it or 4 minutes. */
static int played_enough(const struct slot *s)
{
	if (s->length_ms > 0)
		return s->length_ms > 30000 &&
		       s->played_ms * 2 >= (s->length_ms < 480000 ? s->length_ms : 480000);
	return s->played_ms >= 240000;
}

static void put_track(struct buf *b, const struct slot *s, int play)
{
	puts0(b, "{\"artist\":");
	put_json(b, s->artist);
	puts0(b, ",\"title\":");
	put_json(b, s->title);
	if (s->album[0]) {
		puts0(b, ",\"album\":");
		put_json(b, s->album);
	}
	if (s->album_artist[0]) {
		puts0(b, ",\"album_artist\":");
		put_json(b, s->album_artist);
	}
	if (s->length_ms > 0 && s->length_ms <= 86400000)
		putf(b, ",\"duration_ms\":%lld", s->length_ms);
	if (play)
		putf(b, ",\"listened_at\":%lld,\"played_ms\":%lld", s->start,
		     s->played_ms < 86400000 ? s->played_ms : 86400000);
	puts0(b, ",\"client\":");
	put_json(b, s->name);
	puts0(b, "}");
}

static void scrobble(struct slot *s)
{
	struct buf j = { jsonmem, 0, sizeof jsonmem, 0 };
	put_track(&j, s, 1);
	puts0(&j, "\n");
	if (j.over || enqueue(j.p, j.n))
		return; /* tried again next poll */
	s->scrobbled = 1;
	last_key = s->key;
	last_start = s->start;
	FILE *f = fopen(lastpath, "we");
	if (f) {
		fprintf(f, "%016" PRIx64 " %lld\n", last_key, last_start);
		fclose(f);
	}
	logmsg("played: %s - %s", s->artist, s->title);
}

static char dbusout[1 << 15];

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
static void first_artists(const char *inst, char *artist, char *album_artist)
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

/* One player as playerctl reported it: instance, name, status, position,
 * length, artist, title, album, album artist, url. */
static void see(char **f, int64_t now, time_t wall)
{
	char artist[MAX_TEXT + 1], title[MAX_TEXT + 1], album[MAX_TEXT + 1], album_artist[MAX_TEXT + 1];
	if (!player_ok(f[1]) || (!allow_video && is_video(f[9])))
		return;
	clean_text(artist, f[5]);
	clean_text(title, f[6]);
	if (!artist[0] || !title[0])
		return;
	clean_text(album, f[7]);
	clean_text(album_artist, f[8]);

	struct slot *s = NULL, *free_slot = NULL;
	for (int i = 0; i < MAX_PLAYERS && !s; i++)
		if (slots[i].used && strncmp(slots[i].inst, f[0], sizeof slots[i].inst - 1) == 0)
			s = &slots[i];
		else if (!slots[i].used && !free_slot)
			free_slot = &slots[i];
	if (!s && !(s = free_slot))
		return;

	uint64_t key = hash(hash(hash(hash(0, artist), title), album), f[9]);
	long long pos = parse_us(f[3]), length = parse_us(f[4]);
	int playing = strcmp(f[2], "Playing") == 0;
	int fresh = !s->used || s->key != key;
	if (!fresh && pos >= 0 && s->pos_ms >= 0 && pos + 5000 < s->pos_ms && pos < 10000) {
		fresh = 1; /* back at the start: a repeat */
		debug("%s: %s - %s again", f[1], artist, title);
	}
	if (fresh) {
		first_artists(f[0], artist, album_artist); /* the key stays on playerctl's text */
		memset(s, 0, sizeof *s);
		s->used = 1;
		snprintf(s->inst, sizeof s->inst, "%s", f[0]);
		snprintf(s->name, sizeof s->name, "%s", f[1]);
		memcpy(s->artist, artist, sizeof artist);
		memcpy(s->title, title, sizeof title);
		memcpy(s->album, album, sizeof album);
		memcpy(s->album_artist, album_artist, sizeof album_artist);
		s->key = key;
		s->length_ms = -1;
		s->gen = ++gen_counter;
		s->start = wall - (pos > 0 && (length <= 0 || pos <= length) ? pos / 1000 : 0);
		if (key == last_key && llabs(s->start - last_start) <= 10)
			s->start = last_start; /* the same play as before a restart: femme drops the duplicate */
		debug("%s: %s - %s", f[1], artist, title);
	} else if (s->playing && playing) {
		int64_t gap = now - s->last_ms;
		s->played_ms += gap < 0 ? 0 : gap > MAX_GAP_MS ? MAX_GAP_MS : gap;
	}
	if (length > 0)
		s->length_ms = length;
	if (playing && !s->playing)
		s->since_ms = now;
	s->playing = playing;
	s->pos_ms = pos;
	s->last_ms = now;
	s->seen = 1;
	s->misses = 0;
	if (!s->scrobbled && played_enough(s))
		scrobble(s);
}

#define FS "\x1f"
static char format[] = "{{playerInstance}}" FS "{{playerName}}" FS "{{status}}" FS "{{position}}" FS
		       "{{mpris:length}}" FS "{{xesam:artist}}" FS "{{xesam:title}}" FS "{{xesam:album}}" FS
		       "{{xesam:albumArtist}}" FS "{{xesam:url}}\x1e";

static void poll_players(void)
{
	char *argv[] = { PLAYERCTL, "--all-players", "metadata", "--format", format, NULL };
	int rc = run(argv, NULL, 0, pcout, sizeof pcout, 5000, 1, 1);
	if (rc < 0)
		return; /* no answer: keep what we know */
	int64_t now = mono_ms();
	time_t wall = time(NULL);
	for (int i = 0; i < MAX_PLAYERS; i++)
		slots[i].seen = 0;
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
		if (n == 10 && !strchr(f[9], '\x1f'))
			see(f, now, wall);
	}
	for (int i = 0; i < MAX_PLAYERS; i++)
		if (slots[i].used && !slots[i].seen && ++slots[i].misses >= MAX_MISSES) {
			if (!slots[i].scrobbled && played_enough(&slots[i]))
				scrobble(&slots[i]);
			slots[i].used = 0;
		}
}

/* ---- now playing ---- */

static enum { NP_UNKNOWN, NP_NONE, NP_SET } np_state = NP_UNKNOWN;
static int np_slot = -1;
static unsigned np_gen;
static int64_t np_since, np_sent_at, np_life;

static void now_playing(void)
{
	int pick = -1;
	if (np_state == NP_SET && slots[np_slot].used && slots[np_slot].playing && slots[np_slot].gen == np_gen)
		pick = np_slot; /* stay with it while it plays */
	else
		for (int i = 0; i < MAX_PLAYERS; i++)
			if (slots[i].used && slots[i].playing && (pick < 0 || slots[i].since_ms > slots[pick].since_ms))
				pick = i;
	if (!due())
		return;

	if (pick < 0) {
		if (np_state == NP_NONE)
			return;
		request("DELETE", "/v1/now-playing", 15);
		int code = send_request(1);
		if (stop)
			return;
		if (success(code) || rejected(code)) {
			reachable();
			np_state = NP_NONE;
			debug("cleared now-playing");
		} else {
			unreachable(code);
		}
		return;
	}

	struct slot *s = &slots[pick];
	int64_t now = mono_ms();
	if (np_state == NP_SET && np_slot == pick && np_gen == s->gen && np_since == s->since_ms &&
	    now - np_sent_at < np_life - 30000)
		return;
	struct buf j = { jsonmem, 0, sizeof jsonmem, 0 };
	put_track(&j, s, 0);
	request("PUT", "/v1/now-playing", 15);
	body_begin();
	put_cfg(&cfg, j.p, j.n);
	body_end();
	int code = send_request(1);
	if (stop)
		return;
	if (success(code) || rejected(code)) {
		reachable();
		if (rejected(code))
			logmsg("femme refused now-playing %s - %s (HTTP %d)", s->artist, s->title, code);
		else
			debug("now playing: %s - %s", s->artist, s->title);
		np_state = NP_SET;
		np_slot = pick;
		np_gen = s->gen;
		np_since = s->since_ms;
		np_sent_at = now;
		/* femme lets it lapse after the track's length, 10 minutes if unknown */
		np_life = s->length_ms > 0 ? s->length_ms : 600000;
		if (np_life > 6 * 3600000LL)
			np_life = 6 * 3600000LL;
		if (np_life < 60000)
			np_life = 60000;
	} else {
		unreachable(code);
	}
}

/* ---- setup ---- */

static void on_signal(int sig)
{
	(void)sig;
	stop = 1;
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

static int read_token(const char *path)
{
	FILE *f = fopen(path, "re");
	if (!f) {
		logmsg("cannot read %s: %s", path, strerror(errno));
		return -1;
	}
	size_t n = fread(token, 1, sizeof token - 1, f);
	fclose(f);
	token[n] = 0;
	return 0;
}

static void usage(FILE *to)
{
	fputs("usage: macht [options]\n"
	      "Sends what your MPRIS players play to femme.\n\n"
	      "  -u, --url URL          femme's address (FEMME_URL)\n"
	      "  -t, --token-file FILE  read the API token from FILE (FEMME_TOKEN_FILE);\n"
	      "                         FEMME_TOKEN holds the token itself\n"
	      "  -a, --allow LIST       players to accept even if denied (MPRIS_ALLOW)\n"
	      "  -d, --deny LIST        more players to ignore (MPRIS_DENY)\n"
	      "      --video            send video files too (MPRIS_VIDEO=1)\n"
	      "  -v, --verbose          log every track and request\n"
	      "  -h, --help\n\n"
	      "LIST is comma separated player names, matched as case-insensitive\n"
	      "prefixes; \"*\" is every player. Browsers and video players are denied\n"
	      "by default.\n",
	      to);
}

int main(int argc, char **argv)
{
	int fd;
	while ((fd = open("/dev/null", O_RDWR)) >= 0 && fd < 3)
		; /* children need stdin, stdout and stderr to exist */
	if (fd > 2)
		close(fd);

	const char *url = getenv("FEMME_URL"), *token_file = NULL, *e;
	if ((e = getenv("MPRIS_ALLOW")))
		allow_list = e;
	if ((e = getenv("MPRIS_DENY")))
		deny_list = e;
	if ((e = getenv("MPRIS_VIDEO")) && *e && strcmp(e, "0") != 0)
		allow_video = 1;

	static const struct option opts[] = {
		{ "url", required_argument, 0, 'u' },	  { "token-file", required_argument, 0, 't' },
		{ "allow", required_argument, 0, 'a' }, { "deny", required_argument, 0, 'd' },
		{ "video", no_argument, 0, 'V' },	  { "verbose", no_argument, 0, 'v' },
		{ "help", no_argument, 0, 'h' },	  { 0, 0, 0, 0 },
	};
	for (int c; (c = getopt_long(argc, argv, "u:t:a:d:vh", opts, NULL)) != -1;)
		switch (c) {
		case 'u': url = optarg; break;
		case 't': token_file = optarg; break;
		case 'a': allow_list = optarg; break;
		case 'd': deny_list = optarg; break;
		case 'V': allow_video = 1; break;
		case 'v': verbose = 1; break;
		case 'h': usage(stdout); return 0;
		default: usage(stderr); return 2;
		}
	if (optind < argc) {
		usage(stderr);
		return 2;
	}

	if (!url || (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0) ||
	    strlen(url) >= sizeof femme_url || strcspn(url, " \t\r\n\"\\") != strlen(url)) {
		logmsg("set FEMME_URL (or --url) to femme's address, like https://femme.example");
		return 2;
	}
	snprintf(femme_url, sizeof femme_url, "%s", url);
	for (size_t n = strlen(femme_url); n > 0 && femme_url[n - 1] == '/'; n--)
		femme_url[n - 1] = 0;

	if (token_file) {
		if (read_token(token_file))
			return 2;
	} else if ((e = getenv("FEMME_TOKEN")) && *e) {
		snprintf(token, sizeof token, "%s", e);
	} else if ((e = getenv("FEMME_TOKEN_FILE")) && *e) {
		if (read_token(e))
			return 2;
	}
	{
		char *t = token;
		while (*t == ' ' || *t == '\t' || *t == '\r' || *t == '\n')
			t++;
		memmove(token, t, strlen(t) + 1);
		size_t n = strlen(token);
		while (n > 0 && (token[n - 1] == ' ' || token[n - 1] == '\t' || token[n - 1] == '\r' || token[n - 1] == '\n'))
			token[--n] = 0;
		if (!n || strcspn(token, "\r\n") != n) {
			logmsg("set FEMME_TOKEN, FEMME_TOKEN_FILE or --token-file to a femme API token");
			return 2;
		}
	}

	char dir[PATH_MAX - 32]; /* room for the file names below */
	const char *state = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
	if (!home || !*home) {
		struct passwd *pw = getpwuid(getuid());
		home = pw ? pw->pw_dir : NULL;
	}
	if (state && state[0] == '/')
		snprintf(dir, sizeof dir, "%s/macht", state);
	else if (home)
		snprintf(dir, sizeof dir, "%s/.local/state/macht", home);
	else {
		logmsg("no HOME to keep the queue in");
		return 1;
	}
	if (mkdirs(dir) || (dirfd_ = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		logmsg("cannot create %s: %s", dir, strerror(errno));
		return 1;
	}
	char lockpath[PATH_MAX];
	snprintf(qpath, sizeof qpath, "%s/queue.jsonl", dir);
	snprintf(tpath, sizeof tpath, "%s/queue.jsonl.tmp", dir);
	snprintf(lastpath, sizeof lastpath, "%s/last", dir);
	snprintf(lockpath, sizeof lockpath, "%s/lock", dir);

	int lock = open(lockpath, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB)) {
		if (errno == EWOULDBLOCK)
			logmsg("already running");
		else
			logmsg("cannot lock %s: %s", lockpath, strerror(errno));
		return 1;
	}
	repair_queue();
	FILE *lf = fopen(lastpath, "re");
	if (lf) {
		if (fscanf(lf, "%" SCNx64 " %lld", &last_key, &last_start) != 2)
			last_key = 0;
		fclose(lf);
	}

	struct sigaction sa = { 0 };
	sa.sa_handler = on_signal; /* no SA_RESTART: sleeps and polls wake up */
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);

	logmsg("watching MPRIS players for %s", femme_url);
	while (!stop) {
		int64_t next = mono_ms() + INTERVAL_MS;
		poll_players();
		if (stop)
			break;
		now_playing();
		flush_queue();
		struct timespec ts = { next / 1000, (next % 1000) * 1000000 };
		while (!stop && clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR)
			;
	}

	for (int i = 0; i < MAX_PLAYERS; i++)
		if (slots[i].used && !slots[i].scrobbled && played_enough(&slots[i]))
			scrobble(&slots[i]);
	if (np_state != NP_NONE) {
		request("DELETE", "/v1/now-playing", 5);
		int code = send_request(0);
		if (!success(code))
			logmsg("could not clear now-playing (HTTP %d)", code);
	}
	logmsg("stopped");
	return 0;
}
