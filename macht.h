/* What the core (macht.c) and a platform (unix.c, windows.c) give each other. */
#ifndef MACHT_H
#define MACHT_H

#include <signal.h>
#include <stddef.h>
#include <stdint.h>

#define MAX_TEXT 800 /* femme's limit for names, in bytes */

#ifdef _WIN32
#define NULL_DEVICE "NUL"
#define CURL_WRITE_OUT "%{http_code} %{errormsg}" /* curl's own stderr goes nowhere */
#else
#define NULL_DEVICE "/dev/null"
#define CURL_WRITE_OUT "%{http_code}"
#endif

#ifdef __MINGW_PRINTF_FORMAT
#define PRINTF_LIKE __attribute__((format(__MINGW_PRINTF_FORMAT, 1, 2)))
#else
#define PRINTF_LIKE __attribute__((format(printf, 1, 2)))
#endif

/* One player as a platform sees it. Text is raw; the core cleans it. */
struct track {
	const char *inst;  /* unique among the players running now */
	const char *name;  /* matched by MPRIS_ALLOW and MPRIS_DENY, sent as the client */
	const char *artist, *title, *album, *album_artist;
	const char *url;   /* "" if unknown */
	long long pos_ms, length_ms; /* -1 if unknown */
	int playing, video;
};

extern volatile sig_atomic_t stop;
extern int verbose;

/* core */
void logmsg(const char *fmt, ...) PRINTF_LIKE;
void clean_text(char *dst, const char *src);
void see(const struct track *t);
void finish(void); /* last plays to the queue, now-playing cleared; once */

/* platform */
extern const char plat_players_name[]; /* for the log: what we watch */
int plat_init(void);                       /* logging and signals, before anything else */
int plat_state_dir(char *dir, size_t size); /* where the queue lives, created */
void plat_log(const char *line);
int64_t mono_ms(void);                     /* stands still while the machine sleeps */
void plat_sleep_until(int64_t when);       /* in mono_ms time; returns early on stop */
int plat_lock(const char *path);           /* 0 locked, 1 another macht has it, -1 error */
int plat_players(void);                    /* see() for every player; -1 if none could be asked */
void plat_first_artists(const char *inst, char *artist, char *album_artist);
int plat_curl(const char *config, size_t len, char *out, size_t outcap, int abortable);
int plat_sync(int fd);
void plat_sync_dir(void);
int plat_truncate(int fd, long long len);
int plat_replace(const char *from, const char *to);

#endif
