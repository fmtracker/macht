/* macht: tells femme what your media players are playing.
 *
 * Every 2 s the platform (unix.c: playerctl and MPRIS; windows.c: the
 * system media sessions) reports every player. The track that is playing is
 * sent as now-playing. A track played long enough is appended to a queue file
 * and sent from there, so nothing is lost while femme is down or we restart.
 *
 * Memory is fixed: no allocation after startup besides stdio's file buffer.
 * HTTP goes through short-lived curl children, so no TLS library stays
 * resident in this process. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "macht.h"

#ifdef _WIN32
#define O_CLOEXEC _O_NOINHERIT
#define FOPEN_R "rb"
#define FOPEN_W "wb"
#else
#define O_BINARY 0
#define FOPEN_R "re"
#define FOPEN_W "we"
#endif

#define INTERVAL_MS 2000
#define MAX_GAP_MS 30000 /* longest poll gap still counted: our own slowest cycle */
#define MAX_PLAYERS 16
#define MAX_MISSES 3     /* polls a player may be absent before its play is forgotten */
#define BATCH 50
#define BACKOFF_MAX_MS 300000

volatile sig_atomic_t stop;
int verbose;
static int allow_video, listing;
static const char *allow_list = "", *deny_list = "";
static const char *deny_default =
	/* browsers */
	"firefox,librewolf,waterfox,floorp,zen,chromium,chrome,google-chrome,brave,"
	"vivaldi,opera,msedge,microsoft-edge,epiphany,falkon,qutebrowser,midori,"
	"plasma-browser-integration,"
	"308046b0af4a39cb," /* Firefox on Windows */
	/* video players */
	"mpv,vlc,celluloid,totem,smplayer,haruna,kodi,mplayer,dragonplayer,clapper,"
	"showtime,parole,freetube,plexmediaplayer,zunevideo" /* Films & TV */;
static const char *video_ext[] = { "mp4", "m4v", "mkv", "webm", "avi", "mov", "wmv", "flv", "mpg",
	"mpeg", "ts", "m2ts", "ogv", "3gp", "vob", NULL };

void logmsg(const char *fmt, ...)
{
	char line[1024];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof line, fmt, ap);
	va_end(ap);
	plat_log(line);
}
#define debug(...) do { if (verbose) logmsg(__VA_ARGS__); } while (0)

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
void clean_text(char *dst, const char *src)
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

/* ---- femme ---- */

static char cfgmem[1 << 17];
static struct buf cfg = { cfgmem, 0, sizeof cfgmem, 0 };
static char femme_url[1024], token[4096], curl_error[256];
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
	puts0(&cfg, "silent\nshow-error\noutput = " NULL_DEVICE "\nwrite-out = \"" CURL_WRITE_OUT "\"\n");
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
	char out[256], *rest;
	plat_curl(cfg.p, cfg.n, out, sizeof out, abortable);
	long code = strtol(out, &rest, 10);
	while (*rest == ' ')
		rest++;
	snprintf(curl_error, sizeof curl_error, "%s", rest);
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
	long long s = delay / 1000;
	if (code == 0 && curl_error[0])
		logmsg("femme unreachable (%s), retrying in %llds", curl_error, s);
	else if (code == 0)
		logmsg("femme unreachable, retrying in %llds", s);
	else if (code == 401 || code == 403)
		logmsg("femme refused the token (HTTP %d), check FEMME_TOKEN; retrying in %llds", code, s);
	else
		logmsg("femme answered HTTP %d, retrying in %llds", code, s);
}

/* ---- queue ---- */

static char qpath[PATH_MAX], tpath[PATH_MAX], lastpath[PATH_MAX];
static uint64_t last_key;     /* the latest play we queued, to spot it again after a restart */
static long long last_start;
static char linebuf[1 << 15];
static int one_by_one;        /* after a refused batch: plays left to send singly */

static int write_all(int fd, const char *p, size_t n)
{
	while (n > 0) {
		int w = write(fd, p, n > 65536 ? 65536 : (unsigned)n);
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

static int read_at(int fd, char *b, size_t n, long long pos)
{
	if (lseek(fd, pos, SEEK_SET) < 0)
		return -1;
	return read(fd, b, n);
}

static int enqueue(const char *line, size_t n)
{
	int fd = open(qpath, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_BINARY, 0600);
	if (fd < 0) {
		logmsg("cannot open %s: %s", qpath, strerror(errno));
		return -1;
	}
	struct stat st;
	int bad = fstat(fd, &st) || write_all(fd, line, n) || plat_sync(fd);
	if (bad) {
		logmsg("cannot write %s: %s", qpath, strerror(errno));
		if (plat_truncate(fd, st.st_size) == 0) /* no half line left behind */
			plat_sync(fd);
	}
	close(fd);
	if (!bad)
		plat_sync_dir();
	return bad ? -1 : 0;
}

/* Cuts an unfinished last line, left by a crash or a full disk. */
static void repair_queue(void)
{
	int fd = open(qpath, O_RDWR | O_CLOEXEC | O_BINARY);
	if (fd < 0)
		return;
	char b[4096];
	long long end = lseek(fd, 0, SEEK_END), pos = end, keep = -1;
	while (pos > 0 && keep < 0) {
		size_t k = pos > (long long)sizeof b ? sizeof b : (size_t)pos;
		if (read_at(fd, b, k, pos - k) != (int)k)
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
		if (plat_truncate(fd, keep) == 0)
			plat_sync(fd);
	}
	close(fd);
}

/* Removes the first n bytes of the queue. */
static int drop_front(long long n)
{
	int fd = open(qpath, O_RDONLY | O_CLOEXEC | O_BINARY);
	struct stat st;
	if (fd < 0 || fstat(fd, &st)) {
		if (fd >= 0)
			close(fd);
		return -1;
	}
	if (n >= (long long)st.st_size) {
		close(fd);
		if (unlink(qpath) && errno != ENOENT)
			return -1;
		plat_sync_dir();
		return 0;
	}
	int out = open(tpath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_BINARY, 0600);
	int bad = out < 0, r = 0;
	char b[8192];
	for (long long pos = n; !bad && (r = read_at(fd, b, sizeof b, pos)) > 0; pos += r)
		bad = write_all(out, b, r);
	bad = bad || r < 0 || plat_sync(out);
	close(fd);
	if (out >= 0)
		close(out);
	if (bad || plat_replace(tpath, qpath)) {
		logmsg("cannot rewrite %s: %s", qpath, strerror(errno));
		unlink(tpath);
		return -1;
	}
	plat_sync_dir();
	return 0;
}

static int line_ok(const char *s, size_t n) { return n >= 2 && s[0] == '{' && s[n - 1] == '}'; }

/* Sends queued plays, oldest first, until the queue is empty or femme fails. */
static void flush_queue(void)
{
	for (int round = 0; round < 20 && !stop && due(); round++) {
		FILE *f = fopen(qpath, FOPEN_R);
		if (!f)
			return;
		request("POST", "/v1/scrobbles", 15);
		body_begin();
		put_cfg(&cfg, "{\"scrobbles\":[", 14);
		long long consumed = 0;
		int count = 0, skipped = 0, limit = one_by_one ? 1 : BATCH;
		while (count < limit) {
			long long before = ftello(f);
			if (!fgets(linebuf, sizeof linebuf, f))
				break;
			size_t len = strlen(linebuf);
			int whole = len > 0 && linebuf[len - 1] == '\n';
			if (!whole && !feof(f)) { /* too long to be ours: skip it */
				int c;
				while ((c = getc(f)) != EOF && c != '\n')
					;
			}
			long long after = ftello(f);
			if (whole)
				linebuf[--len] = 0;
			if (!whole || after - before != (long long)len + 1 || !line_ok(linebuf, len)) {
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
static int64_t poll_now;
static long long poll_wall;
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
		else if (url[i] == '/' || url[i] == '\\')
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
	FILE *f = fopen(lastpath, FOPEN_W);
	if (f) {
		fprintf(f, "%016" PRIx64 " %lld\n", last_key, last_start);
		fclose(f);
	}
	logmsg("played: %s - %s", s->artist, s->title);
}

/* One player, as the platform reported it in this poll. */
void see(const struct track *t)
{
	char artist[MAX_TEXT + 1], title[MAX_TEXT + 1], album[MAX_TEXT + 1], album_artist[MAX_TEXT + 1];
	clean_text(artist, t->artist);
	clean_text(title, t->title);
	clean_text(album, t->album);
	clean_text(album_artist, t->album_artist);
	const char *why = !player_ok(t->name)                             ? "denied"
			  : !allow_video && (t->video || is_video(t->url)) ? "video"
			  : !artist[0] || !title[0]                        ? "no artist or title"
									   : NULL;
	if (listing) {
		if (!why)
			plat_first_artists(t->inst, artist, album_artist);
		printf("%-24s %-11s %s - %s%s%s%s\n", t->name, t->playing ? "playing" : "not playing",
		       artist, title, why ? "  (ignored: " : "", why ? why : "", why ? ")" : "");
		listing++;
		return;
	}
	if (why)
		return;

	struct slot *s = NULL, *free_slot = NULL;
	for (int i = 0; i < MAX_PLAYERS && !s; i++)
		if (slots[i].used && strncmp(slots[i].inst, t->inst, sizeof slots[i].inst - 1) == 0)
			s = &slots[i];
		else if (!slots[i].used && !free_slot)
			free_slot = &slots[i];
	if (!s && !(s = free_slot))
		return;

	uint64_t key = hash(hash(hash(hash(0, artist), title), album), t->url);
	long long pos = t->pos_ms, length = t->length_ms;
	int fresh = !s->used || s->key != key;
	if (!fresh && s->playing && t->playing && pos >= 0 && s->pos_ms >= 0 && pos + 5000 < s->pos_ms &&
	    pos < 10000) {
		fresh = 1; /* back at the start while playing: a repeat */
		debug("%s: %s - %s again", t->name, artist, title);
	}
	if (fresh) {
		plat_first_artists(t->inst, artist, album_artist); /* the key stays on the raw text */
		memset(s, 0, sizeof *s);
		s->used = 1;
		snprintf(s->inst, sizeof s->inst, "%s", t->inst);
		snprintf(s->name, sizeof s->name, "%s", t->name);
		memcpy(s->artist, artist, sizeof artist);
		memcpy(s->title, title, sizeof title);
		memcpy(s->album, album, sizeof album);
		memcpy(s->album_artist, album_artist, sizeof album_artist);
		s->key = key;
		s->length_ms = -1;
		s->gen = ++gen_counter;
		s->start = poll_wall - (pos > 0 && (length <= 0 || pos <= length) ? pos / 1000 : 0);
		if (key == last_key && llabs(s->start - last_start) <= 10)
			s->start = last_start; /* the same play as before a restart: femme drops the duplicate */
		debug("%s: %s - %s", t->name, s->artist, s->title);
	} else if (s->playing && t->playing) {
		int64_t gap = poll_now - s->last_ms;
		s->played_ms += gap < 0 ? 0 : gap > MAX_GAP_MS ? MAX_GAP_MS : gap;
	}
	if (length > 0)
		s->length_ms = length;
	if (t->playing && !s->playing)
		s->since_ms = poll_now;
	s->playing = t->playing;
	s->pos_ms = pos;
	s->last_ms = poll_now;
	s->seen = 1;
	s->misses = 0;
	if (!s->scrobbled && played_enough(s))
		scrobble(s);
}

static void poll_players(void)
{
	poll_now = mono_ms();
	poll_wall = time(NULL);
	for (int i = 0; i < MAX_PLAYERS; i++)
		slots[i].seen = 0;
	if (plat_players() < 0)
		return; /* no answer: keep what we know */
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

void finish(void)
{
	static int done;
	if (done || !qpath[0])
		return;
	done = 1;
	for (int i = 0; i < MAX_PLAYERS; i++)
		if (slots[i].used && !slots[i].scrobbled && played_enough(&slots[i]))
			scrobble(&slots[i]);
	if (np_state != NP_NONE) {
		request("DELETE", "/v1/now-playing", 5);
		int code = send_request(0);
		if (!success(code))
			logmsg("could not clear now-playing (HTTP %d)", code);
	}
}

/* ---- setup ---- */

static int read_token(const char *path)
{
	FILE *f = fopen(path, FOPEN_R);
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
	fprintf(to,
		"usage: macht [options]\n"
		"Sends what your media players play to femme.\n\n"
		"  -u, --url URL          femme's address (FEMME_URL)\n"
		"  -t, --token-file FILE  read the API token from FILE (FEMME_TOKEN_FILE);\n"
		"                         FEMME_TOKEN holds the token itself\n"
		"  -a, --allow LIST       players to accept even if denied (MPRIS_ALLOW)\n"
		"  -d, --deny LIST        more players to ignore (MPRIS_DENY)\n"
		"      --video            send video files too (MPRIS_VIDEO=1)\n"
		"  -l, --list             show the players macht sees now, and exit\n"
		"  -v, --verbose          log every track and request\n"
		"  -h, --help\n\n"
		"LIST is comma separated player names as --list shows them, matched as\n"
		"case-insensitive prefixes; \"*\" is every player. Browsers and video\n"
		"players are denied by default.\n");
}

int main(int argc, char **argv)
{
	if (plat_init())
		return 1;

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
		{ "video", no_argument, 0, 'V' },	  { "list", no_argument, 0, 'l' },
		{ "verbose", no_argument, 0, 'v' },	  { "help", no_argument, 0, 'h' },
		{ 0, 0, 0, 0 },
	};
	for (int c; (c = getopt_long(argc, argv, "u:t:a:d:lvh", opts, NULL)) != -1;)
		switch (c) {
		case 'u': url = optarg; break;
		case 't': token_file = optarg; break;
		case 'a': allow_list = optarg; break;
		case 'd': deny_list = optarg; break;
		case 'V': allow_video = 1; break;
		case 'l': listing = 1; break;
		case 'v': verbose = 1; break;
		case 'h': usage(stdout); return 0;
		default: usage(stderr); return 2;
		}
	if (optind < argc) {
		usage(stderr);
		return 2;
	}
	if (listing) {
		int rc = plat_players();
		if (rc == 0 && listing == 1)
			printf("no players\n");
		fflush(stdout);
		return rc < 0 ? 1 : 0;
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

	char dir[PATH_MAX - 32], lockpath[PATH_MAX]; /* room for the file names below */
	if (plat_state_dir(dir, sizeof dir))
		return 1;
	snprintf(lockpath, sizeof lockpath, "%s/lock", dir);
	switch (plat_lock(lockpath)) {
	case 0: break;
	case 1: logmsg("already running"); return 1;
	default: logmsg("cannot lock %s", lockpath); return 1;
	}
	snprintf(qpath, sizeof qpath, "%s/queue.jsonl", dir);
	snprintf(tpath, sizeof tpath, "%s/queue.jsonl.tmp", dir);
	snprintf(lastpath, sizeof lastpath, "%s/last", dir);
	repair_queue();
	FILE *lf = fopen(lastpath, FOPEN_R);
	if (lf) {
		if (fscanf(lf, "%" SCNx64 " %lld", &last_key, &last_start) != 2)
			last_key = 0;
		fclose(lf);
	}

	logmsg("watching %s for %s", plat_players_name, femme_url);
	while (!stop) {
		int64_t next = mono_ms() + INTERVAL_MS;
		poll_players();
		if (stop)
			break;
		now_playing();
		flush_queue();
		plat_sleep_until(next);
	}
	finish();
	logmsg("stopped");
	return 0;
}
