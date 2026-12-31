/*
 * dczen - a calm focus timer
 * SPDX-License-Identifier: MIT
 *
 * A large clock for periods of work and breaks, and what the weeks have been.
 *
 * The clock is a small file, so it goes on when dczen is closed, and dcos and other
 * programs can show it. Every change is made with that file locked. What has been
 * worked is a line of text in a log that is only added to. Only libc is used; the
 * process sleeps in ppoll(), and only the cells that changed are sent.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <langinfo.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

#define DCKIT_IMPLEMENTATION
#include "dckit.h"

#define VERSION     "0.1.3"
#define MAX_ROWS    300
#define MAX_COLS    600
#define MAX_MINUTES 180
#define FORGET      7200 /* seconds after which a new row of rounds begins */
#define NOTICE_TIME 5
#define LEN(a)      ((int)(sizeof(a) / sizeof *(a)))

extern char **environ;

enum { WORK, BREAK, LONG };
enum { READY, RUNS, PAUSED };
static const char *const phase_name[] = { "work", "break", "long break" };
static const char *const phase_title[] = { "Work", "Break", "Long break" };
static const char *const phase_key[] = { "work", "break", "long_break" };
static const char *const state_name[] = { "ready", "runs", "paused" };

static struct {
	int minutes[3], rounds;
	int auto_break, auto_work, seconds, sound, notify;
} set = { { 25, 5, 15 }, 4, 1, 0, 1, 1, 1 };

/* What the file "now" has. Times are in seconds. */
struct now {
	int phase, state, round; /* round: periods of work done since a long break */
	double length, left;     /* left: at the moment "at" */
	double at, awake;        /* by the clock on the wall, and without sleep */
	double began;
	char boot[64];
};
static struct now now_;

static char own_config[PATH_MAX], now_path[PATH_MAX], lock_path[PATH_MAX], log_path[PATH_MAX];
static char notice[200];
static double notice_until;
static int alarm_due; /* a period ended just now */

static int imin(int a, int b) { return a < b ? a : b; }
static int imax(int a, int b) { return a > b ? a : b; }

static double seconds(clockid_t id)
{
	struct timespec ts;
	clock_gettime(id, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}
static double wall(void) { return seconds(CLOCK_REALTIME); }
static double awake(void) { return seconds(CLOCK_MONOTONIC); }

__attribute__((format(printf, 1, 2)))
static void say(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(notice, sizeof notice, fmt, ap);
	va_end(ap);
	notice_until = awake() + NOTICE_TIME;
}

static const char *clock_of(double t, char out[8])
{
	time_t s = (time_t)t;
	struct tm tm;
	strftime(out, 8, "%H:%M", localtime_r(&s, &tm));
	return out;
}

/* 1:05, hours and minutes. */
static const char *span(double s, char out[24])
{
	int m = (int)(s / 60 + .5);
	snprintf(out, 24, "%d:%02d", m / 60, m % 60);
	return out;
}

/* ------------------------------------------------------------------- days */

/* Days since 1970-01-01, which was a Thursday. After Howard Hinnant. */
static int day_number(int y, int m, int d)
{
	y -= m <= 2;
	int era = y / 400, yoe = y - era * 400;
	int doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
	return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}

static int day_of(double t)
{
	time_t s = (time_t)t;
	struct tm tm;
	localtime_r(&s, &tm);
	return day_number(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
}

static struct tm date_of(int day)
{
	time_t s = (time_t)day * 86400;
	struct tm tm;
	gmtime_r(&s, &tm);
	return tm;
}

static int monday_of(int day) { return day - (day + 3) % 7; }

/* The number of the week in ISO 8601: that of its Thursday. */
static int week_number(int monday) { return date_of(monday + 3).tm_yday / 7 + 1; }

enum { FIRST_DAY = 10957, DAYS = 36525 }; /* the years 2000-2099 */
static struct { int seconds, periods; } days[DAYS];
static int first_day; /* that has something, or 0 */
static struct stat log_was;

static void read_log(void)
{
	char line[256];
	struct stat st = { 0 };
	FILE *f;

	if (!*log_path || stat(log_path, &st))
		memset(&st, 0, sizeof st);
	if (st.st_size == log_was.st_size && st.st_ino == log_was.st_ino &&
	    st.st_mtim.tv_sec == log_was.st_mtim.tv_sec && st.st_mtim.tv_nsec == log_was.st_mtim.tv_nsec)
		return;
	log_was = st;
	memset(days, 0, sizeof days);
	first_day = 0;
	f = S_ISREG(st.st_mode) ? fopen(log_path, "re") : NULL;
	while (f && fgets(line, sizeof line, f)) {
		int y, m, d, s, k;
		char how[8];
		if (sscanf(line, "%4d-%2d-%2dT%*s %d %7s", &y, &m, &d, &s, how) != 5 || y < 2000 ||
		    y > 2099 || m < 1 || m > 12 || d < 1 || d > 31 || s < 0 || s > 86400)
			continue;
		k = day_number(y, m, d);
		if (k >= FIRST_DAY + DAYS || days[k - FIRST_DAY].seconds > 10 * 86400)
			continue;
		days[k - FIRST_DAY].seconds += s;
		days[k - FIRST_DAY].periods += !strcmp(how, "full");
		if (!first_day || k < first_day)
			first_day = k;
	}
	if (f)
		fclose(f);
}

static int write_log(double began, double worked, int full)
{
	char line[80], when[40];
	time_t s = (time_t)began;
	struct tm tm;
	int fd, n, bad;

	if (!*log_path)
		return -1;
	strftime(when, sizeof when, "%Y-%m-%dT%H:%M:%S%z", localtime_r(&s, &tm));
	n = snprintf(line, sizeof line, "%s %d %s\n", when, (int)(worked + .5), full ? "full" : "part");
	fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
	if (fd < 0)
		return -1;
	bad = write(fd, line, (size_t)n) != n;
	return close(fd) || bad ? -1 : 0;
}

/* -------------------------------------------------------------- the clock */

static const char *boot_id(void)
{
	static char id[64];
	FILE *f = *id ? NULL : fopen("/proc/sys/kernel/random/boot_id", "re");
	if (f) {
		if (fgets(id, sizeof id, f))
			id[strcspn(id, "\n")] = 0;
		fclose(f);
	}
	return id;
}

/* WSL turns its machine off when its last window is closed, and Windows goes on. */
static int is_wsl(void)
{
	static int is = -1;
	char s[256] = "";
	FILE *f = is < 0 ? fopen("/proc/sys/kernel/osrelease", "re") : NULL;
	if (is < 0)
		is = f && fgets(s, sizeof s, f) && strcasestr(s, "microsoft");
	if (f)
		fclose(f);
	return is;
}

/* Work goes on only when the machine is awake; a break is a break also then. */
static double left_of(const struct now *n)
{
	double gone;
	if (n->state != RUNS)
		return n->left;
	gone = n->phase == WORK && !strcmp(n->boot, boot_id()) ? awake() - n->awake : wall() - n->at;
	return fmin(n->left - fmax(gone, 0), n->length);
}

static double worked(const struct now *n)
{
	return n->phase == WORK && n->state != READY ? fmin(fmax(n->length - left_of(n), 0), n->length) : 0;
}

/* Counts from now on. */
static void anchor(struct now *n)
{
	n->left = left_of(n);
	n->at = wall();
	n->awake = awake();
	snprintf(n->boot, sizeof n->boot, "%s", boot_id());
}

static void put_phase(struct now *n, int phase, int state)
{
	n->phase = phase;
	n->state = READY;
	n->length = n->left = set.minutes[phase] * 60;
	anchor(n);
	n->began = n->at;
	n->state = state;
}

static void put_first(struct now *n)
{
	n->round = 0;
	put_phase(n, WORK, READY);
	n->at = 0; /* nothing has ended */
}

static void load_now(struct now *n)
{
	char v[64];
	int ok = 0;

	memset(n, 0, sizeof *n);
	if (*now_path && dk_get(now_path, "phase", v, sizeof v)) {
		for (int i = 0; i < 3; i++)
			if (!strcmp(v, phase_key[i]))
				n->phase = i, ok++;
		dk_get(now_path, "state", v, sizeof v);
		for (int i = 0; i < 3; i++)
			if (!strcmp(v, state_name[i]))
				n->state = i, ok++;
#define NUMBER(field, low, high) \
		ok += dk_get(now_path, #field, v, sizeof v) && \
		      (n->field = strtod(v, NULL), n->field >= (low) && n->field <= (high))
		NUMBER(length, 1, MAX_MINUTES * 60);
		NUMBER(left, -1, MAX_MINUTES * 60);
		NUMBER(at, 0, 4e9);
		NUMBER(awake, 0, 4e9);
		NUMBER(began, 0, 4e9);
#undef NUMBER
		dk_get(now_path, "boot", n->boot, sizeof n->boot);
		dk_get(now_path, "round", v, sizeof v);
		n->round = imin(imax(atoi(v), 0), 99);
	}
	if (ok != 7)
		put_first(n);
}

static int save_now(const struct now *n)
{
	char tmp[PATH_MAX + 8];
	FILE *f;
	int bad;

	if (!*now_path)
		return -1;
	snprintf(tmp, sizeof tmp, "%s.new", now_path);
	f = fopen(tmp, "we");
	if (!f)
		return -1;
	fprintf(f, "phase = %s\nstate = %s\nleft = %.3f\nlength = %.0f\nround = %d\nrounds = %d\n"
	        "began = %.3f\nat = %.3f\nawake = %.3f\nboot = %s\n",
	        phase_key[n->phase], state_name[n->state], n->left, n->length, n->round, set.rounds,
	        n->began, n->at, n->awake, n->boot);
	bad = ferror(f);
	return fclose(f) || bad || rename(tmp, now_path) ? -1 : 0;
}

/* What has been worked goes to the log. Less than a minute is not worth it. */
static void record(const struct now *n, int full)
{
	double s = full ? n->length : worked(n);
	if (n->phase == WORK && (full || s >= 60) && write_log(n->began, s, full))
		say("The log could not be written: %s", *log_path ? strerror(errno) : "no home directory");
}

/* To what comes after this one, which ended at that time. */
static void next_phase(struct now *n, int done, double end, int state)
{
	if (n->phase == WORK) {
		n->round += done;
		put_phase(n, done && n->round >= set.rounds ? LONG : BREAK, state);
	} else {
		if (n->phase == LONG)
			n->round = 0;
		put_phase(n, WORK, state);
	}
	n->at = n->began = end;
}

/* Brings the clock to this moment. dry: only a look, nothing is recorded. */
static int advance(struct now *n, int dry)
{
	int changed = 0;

	if (n->state == RUNS && n->phase == WORK && strcmp(n->boot, boot_id()) && !is_wsl()) {
		put_first(n); /* nobody knows how much of it was worked */
		say("The machine was started again, so the clock was stopped");
		return 1;
	}
	while (n->state == RUNS) {
		double left = left_of(n), t = wall(), end = t + left;
		int was = n->phase, on;
		char b[8];
		if (left > 0)
			break;
		if (was == WORK && !dry)
			record(n, 1);
		/* Work does not begin by itself when nobody has been here. */
		on = was == WORK ? set.auto_break : set.auto_work && t - end < 60;
		next_phase(n, 1, was == WORK || !on ? end : t, on ? RUNS : READY);
		changed = 1;
		if (!dry) {
			alarm_due |= t - end < 10;
			say("%s ended at %s", was == WORK ? "Work" : "The break", clock_of(end, b));
		}
	}
	if (n->state == READY && n->at > 0 && wall() - n->at > FORGET) {
		put_first(n);
		changed = 1;
	}
	/* The settings may have changed. */
	if (n->state == READY && n->length != set.minutes[n->phase] * 60)
		n->left = n->length = set.minutes[n->phase] * 60;
	return changed;
}

enum { A_LOOK, A_START, A_PAUSE, A_TOGGLE, A_SKIP, A_STOP, A_MORE, A_LESS };

static void act(struct now *n, int action)
{
	switch (action) {
	case A_TOGGLE:
		act(n, n->state == RUNS ? A_PAUSE : A_START);
		break;
	case A_START:
		if (n->state == READY)
			put_phase(n, n->phase, RUNS);
		else if (n->state == PAUSED)
			anchor(n), n->state = RUNS;
		break;
	case A_PAUSE:
		if (n->state == RUNS)
			anchor(n), n->state = PAUSED;
		break;
	case A_SKIP:
		record(n, 0);
		next_phase(n, 0, wall(), RUNS);
		break;
	case A_STOP:
		record(n, 0);
		put_first(n);
		break;
	case A_MORE:
	case A_LESS:
		anchor(n);
		if (action == A_MORE && n->length + 60 <= MAX_MINUTES * 60)
			n->length += 60, n->left += 60;
		else if (action == A_LESS && n->left > 60 && n->length > 60)
			n->length -= 60, n->left -= 60;
		break;
	}
}

/* Everything that changes the clock. Another dczen may be doing the same. */
static void clock_do(int action)
{
	int fd = *lock_path ? open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0644) : -1;
	int changed;

	if (fd >= 0) {
		while (flock(fd, LOCK_EX) && errno == EINTR)
			;
		load_now(&now_);
	} else if (!now_.length) {
		put_first(&now_);
	}
	changed = advance(&now_, 0);
	if (action != A_LOOK) {
		act(&now_, action);
		changed = 1;
	}
	if (changed && save_now(&now_) && action != A_LOOK)
		say("The clock could not be saved, so it stops when dczen is closed");
	if (fd >= 0)
		close(fd);
	read_log();
}

/* What a day has with the work that is going on. */
static double day_seconds(int day)
{
	double s = day >= FIRST_DAY && day < FIRST_DAY + DAYS ? days[day - FIRST_DAY].seconds : 0;
	double w = worked(&now_);
	return w > 0 && day_of(now_.began) == day ? s + w : s;
}
static int day_periods(int day)
{
	return day >= FIRST_DAY && day < FIRST_DAY + DAYS ? days[day - FIRST_DAY].periods : 0;
}
static double week_seconds(int monday)
{
	double s = 0;
	for (int i = 0; i < 7; i++)
		s += day_seconds(monday + i);
	return s;
}
static int week_periods(int monday)
{
	int n = 0;
	for (int i = 0; i < 7; i++)
		n += day_periods(monday + i);
	return n;
}

static int make_dirs(char *path) /* those that the file is in */
{
	for (char *p = path + 1; *p; p++)
		if (*p == '/') {
			*p = 0;
			int bad = mkdir(path, 0755) && errno != EEXIST;
			*p = '/';
			if (bad)
				return -1;
		}
	return 0;
}

static void data_path(char *out, const char *var, const char *sub, const char *file)
{
	const char *x = getenv(var), *h = getenv("HOME");
	int n = x && *x == '/' ? snprintf(out, PATH_MAX, "%s/dczen/%s", x, file) :
	        h && *h == '/' ? snprintf(out, PATH_MAX, "%s/%s/dczen/%s", h, sub, file) : 0;
	if (n <= 0 || n >= PATH_MAX || make_dirs(out))
		*out = 0;
}

/* The desktop is told, if it has a way. */
static void notify(void)
{
	char text[64], *argv[] = { "notify-send", "-a", "dczen", "dczen", text, NULL };
	posix_spawn_file_actions_t to;
	pid_t pid;

	snprintf(text, sizeof text, now_.state == RUNS ? "%s has begun" : "Ready for %s",
	         now_.state == RUNS ? phase_title[now_.phase] : phase_name[now_.phase]);
	posix_spawn_file_actions_init(&to);
	for (int fd = 0; fd < 3; fd++)
		posix_spawn_file_actions_addopen(&to, fd, "/dev/null", O_RDWR, 0);
	posix_spawnp(&pid, argv[0], &to, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&to);
}

/* ----------------------------------------------------------------- screen */

#define BOLD 1
#define REV  2 /* without colors only */
#define KEEP 0xff000000u /* keep the background that is there */

struct cell { uint32_t ch, fg, bg; int attr; };
static struct cell *front, *back;
static int R, C;
static char *out;
static size_t out_n, out_cap;
static struct termios saved;
static int in_tui;
static int theme_pick = DK_NO_THEME, depth = -1, full_depth, unicode = -1, mouse = -1, paint = 1;
static const struct dk_theme *theme;
static volatile sig_atomic_t quit, resized = 1, suspend;
static sigset_t wait_mask;

static uint32_t role(int r) { return theme->c[r]; }

static void tui_leave(void)
{
	static const char end[] = "\033[?1000l\033[?1006l\033[0m\033[?25h\033[?7h\033[?1049l";
	if (!in_tui)
		return;
	in_tui = 0;
	/* Also called from a signal handler: only write() and tcsetattr(). */
	if (write(STDOUT_FILENO, end, sizeof end - 1) < 0)
		return;
	tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved);
}

static void *grow(void *p, size_t n, size_t size)
{
	p = reallocarray(p, n ? n : 1, size);
	if (!p) {
		tui_leave();
		fputs("dczen: out of memory\n", stderr);
		exit(1);
	}
	return p;
}

static void emit(const char *s, size_t n)
{
	if (out_n + n > out_cap) {
		out_cap = 2 * (out_n + n) + 4096;
		out = grow(out, out_cap, 1);
	}
	memcpy(out + out_n, s, n);
	out_n += n;
}

__attribute__((format(printf, 1, 2)))
static void emitf(const char *fmt, ...)
{
	char b[128];
	va_list ap;
	int n;
	va_start(ap, fmt);
	n = vsnprintf(b, sizeof b, fmt, ap);
	va_end(ap);
	emit(b, (size_t)imin(n, (int)sizeof b - 1));
}

static void flush_out(void)
{
	size_t done = 0;
	while (done < out_n) {
		ssize_t r = write(STDOUT_FILENO, out + done, out_n - done);
		if (r < 0) {
			struct pollfd p = { STDOUT_FILENO, POLLOUT, 0 };
			if (errno == EINTR)
				continue;
			if (errno != EAGAIN || poll(&p, 1, 1000) <= 0)
				break;
			continue;
		}
		done += (size_t)r;
	}
	out_n = 0;
}

/* One character of our own texts, which are valid UTF-8. */
static uint32_t decode(const char **s)
{
	const unsigned char *p = (const unsigned char *)*s;
	int more = *p >= 0xf0 ? 3 : *p >= 0xe0 ? 2 : *p >= 0xc0 ? 1 : 0;
	uint32_t c = more ? *p & (0x3fu >> more) : *p;
	for (int i = 1; i <= more; i++) {
		if ((p[i] & 0xc0) != 0x80) {
			*s += i;
			return '?';
		}
		c = c << 6 | (p[i] & 0x3f);
	}
	*s += more + 1;
	return c;
}

static const uint32_t ansi[16] = {
	0x000000, 0xaa0000, 0x00aa00, 0xaa5500, 0x0000aa, 0xaa00aa, 0x00aaaa, 0xaaaaaa,
	0x555555, 0xff5555, 0x55ff55, 0xffff55, 0x5555ff, 0xff55ff, 0x55ffff, 0xffffff
};

static int to_16(uint32_t c)
{
	int best = 0;
	for (int i = 1; i < 16; i++)
		if (dk_distance(c, ansi[i]) < dk_distance(c, ansi[best]))
			best = i;
	return best;
}

static void emit_color(uint32_t c, int bg)
{
	char b[32];
	if (!depth)
		return;
	if (bg && c == role(DK_BG) && !paint) {
		emitf("\033[49m");
	} else if (!bg && theme->kind == DK_TERMINAL && (c == role(DK_TEXT) || c == role(DK_BRIGHT))) {
		emitf("\033[39m"); /* readable on a light terminal, too */
	} else if (depth == 4) {
		int i = to_16(c);
		emitf("\033[%dm", (bg ? 40 : 30) + (i < 8 ? i : i + 52));
	} else {
		emitf("\033[%sm", dk_sgr(b, sizeof b, c, bg, depth));
	}
}

/* The same picture without Unicode. */
static void to_ascii(struct cell *c)
{
	uint32_t ch = c->ch;
	if (ch < 128)
		return;
	if (ch == 0x2580 && depth >= 8) {
		c->bg = dk_mix(c->fg, c->bg, .5);
		c->ch = ' ';
	} else if (ch >= 0x2581 && ch <= 0x2587) {
		c->ch = " .:-=+*"[ch - 0x2581];
	} else {
		c->ch = ch == 0x2580 ? '"' : ch == 0x2588 || ch == 0x25cf ? '#' : ch == 0x25cb ? 'o' :
		        ch == 0x2500 || ch == 0x2013 ? '-' : ch == 0x00b7 ? '.' : ch == 0x2191 ? '^' :
		        ch == 0x2193 ? 'v' : ch == 0x2501 || ch == 0x2578 ? '=' : '?';
	}
}

static void set_cell(int y, int x, uint32_t ch, uint32_t fg, uint32_t bg, int attr)
{
	struct cell *c;
	if (y < 0 || y >= R || x < 0 || x >= C)
		return;
	c = &back[y * C + x];
	c->ch = ch;
	c->fg = fg;
	if (bg != KEEP)
		c->bg = bg;
	c->attr = attr;
}

static void fill(int y, int x, int w, uint32_t bg)
{
	for (int i = 0; i < w; i++)
		set_cell(y, x + i, ' ', role(DK_TEXT), bg, 0);
}

/* All our characters are one column wide. Returns the column after the text. */
static int put(int y, int x, uint32_t fg, int attr, const char *s)
{
	while (*s)
		set_cell(y, x++, decode(&s), fg, KEEP, attr);
	return x;
}

static int width(const char *s)
{
	int n = 0;
	for (; *s; n++)
		decode(&s);
	return n;
}

static void put_mid(int y, uint32_t fg, int attr, const char *s) { put(y, (C - width(s)) / 2, fg, attr, s); }
static void put_end(int y, int end, uint32_t fg, int attr, const char *s) { put(y, end - width(s), fg, attr, s); }

static int put_char(char *o, uint32_t c)
{
	if (c < 0x80)
		return o[0] = (char)c, 1;
	if (c < 0x800)
		return o[0] = (char)(0xc0 | c >> 6), o[1] = (char)(0x80 | (c & 0x3f)), 2;
	o[0] = (char)(0xe0 | c >> 12);
	o[1] = (char)(0x80 | (c >> 6 & 0x3f));
	o[2] = (char)(0x80 | (c & 0x3f));
	return 3;
}

static void present(void)
{
	uint32_t fg = 1u << 25, bg = 1u << 25; /* unknown */
	int attr = 0, cy = -1, cx = -1, any = 0;

	for (int y = 0; y < R; y++)
		for (int x = 0; x < C; x++) {
			struct cell c = back[y * C + x], *f = &front[y * C + x];
			char b[4];
			if (!unicode)
				to_ascii(&c);
			if (!depth)
				c.fg = c.bg = 0;
			if (c.ch == ' ' && !c.attr)
				c.fg = c.bg; /* invisible, do not send it */
			if (!memcmp(&c, f, sizeof c))
				continue;
			*f = c;
			if (!any++)
				emitf("\033[?2026h");
			if (cy != y || cx != x)
				emitf("\033[%d;%dH", y + 1, x + 1);
			if (c.attr != attr) {
				emitf("\033[0%s%sm", c.attr & BOLD ? ";1" : "", c.attr & REV && !depth ? ";7" : "");
				attr = c.attr;
				fg = bg = 1u << 25;
			}
			if (c.fg != fg && c.ch != ' ')
				emit_color(fg = c.fg, 0);
			if (c.bg != bg)
				emit_color(bg = c.bg, 1);
			emit(b, (size_t)put_char(b, c.ch));
			cy = y;
			cx = x + 1;
		}
	if (any)
		emitf("\033[0m\033[?2026l");
	if (alarm_due) {
		alarm_due = 0;
		if (set.sound)
			emitf("\a");
		if (set.notify)
			notify();
	}
	if (out_n)
		flush_out();
}

static void resize(void)
{
	struct winsize ws;

	resized = 0;
	R = 24;
	C = 80;
	if (!ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) && ws.ws_row && ws.ws_col) {
		R = imin(ws.ws_row, MAX_ROWS);
		C = imin(ws.ws_col, MAX_COLS);
	}
	front = grow(front, (size_t)(R * C), sizeof *front);
	back = grow(back, (size_t)(R * C), sizeof *back);
	memset(front, 0xff, (size_t)(R * C) * sizeof *front);
	emitf("\033[0m\033[2J");
}

static void tui_enter(void)
{
	struct termios t;

	if (tcgetattr(STDIN_FILENO, &saved)) {
		fputs("dczen: standard input is not a terminal\n", stderr);
		exit(1);
	}
	t = saved;
	t.c_iflag &= ~(tcflag_t)(IXON | ICRNL | INLCR | ISTRIP);
	t.c_lflag &= ~(tcflag_t)(ICANON | ECHO | IEXTEN);
	t.c_cc[VMIN] = 0;
	t.c_cc[VTIME] = 0;
	in_tui = 1;
	tcsetattr(STDIN_FILENO, TCSAFLUSH, &t);
	emitf("\033[?1049h\033[?25l\033[?7l");
	if (mouse)
		emitf("\033[?1000h\033[?1006h");
	resized = 1;
}

/*
 * In a tab of dcos the shared choice means the theme that dcos has, also when that was
 * chosen for dcos only. dcos tells its text and background, as terminals do, and the theme
 * is known from them. It says nothing in the theme "terminal", or if it leaves the background
 * alone; then the theme is the shared one.
 */
static int in_dcos, outer = -1, asked, told_text = -1, colors_asked;

static int theme_of(int pick) { return pick == DK_SHARED && outer >= 0 ? outer : dk_choice_theme(pick); }

static const char *theme_name(char *o, size_t size)
{
	if (theme_pick != DK_SHARED || outer < 0)
		return dk_choice_name(theme_pick, o, size);
	snprintf(o, size, "of dcos (%s)", dk_theme_get(outer)->name);
	return o;
}

static void use_theme(int pick)
{
	static int keep = -1; /* what the user wants for the background */
	if (keep < 0)
		keep = paint;
	theme_pick = pick;
	theme = dk_theme_get(theme_of(pick));
	paint = keep && theme->kind != DK_TERMINAL;
	depth = theme->kind == DK_TERMINAL && full_depth ? 4 : full_depth;
}

static void follow(int to)
{
	if (to == outer)
		return;
	outer = to;
	if (theme_pick == DK_SHARED)
		use_theme(theme_pick);
}

/*
 * A color is set and the terminal is asked which one it has now: is it the same one? Over ssh
 * nothing else tells of the 24 bit colors, and dcos has them only if its own terminal does.
 */
#define ASK_COLOR "\033[0;38;2;1;2;3m\033P$qm\033\\\033[0m"

static int all_colors(const char *s)
{
	return strstr(s, "8;2;1;2;3") || strstr(s, "8:2::1:2:3") || strstr(s, "8:2:1:2:3");
}

/* Not all terminals know the question, but they do know the one after it. */
static int ask_terminal(void)
{
	static const char ask[] = ASK_COLOR "\033[c";
	struct termios was, t;
	struct pollfd p = { STDIN_FILENO, POLLIN, 0 };
	char b[256] = "";
	size_t n = 0;
	ssize_t r;

	if (tcgetattr(STDIN_FILENO, &was))
		return 0;
	t = was;
	t.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
	t.c_cc[VMIN] = 0;
	t.c_cc[VTIME] = 0;
	tcsetattr(STDIN_FILENO, TCSADRAIN, &t);
	if (write(STDOUT_FILENO, ask, sizeof ask - 1) > 0)
		while (n < sizeof b - 1 && poll(&p, 1, 1000) > 0 && (r = read(STDIN_FILENO, b + n, sizeof b - 1 - n)) > 0) {
			b[n += (size_t)r] = 0;
			const char *last = strstr(b, "\033[?");
			if (last && strchr(last, 'c'))
				break;
		}
	tcsetattr(STDIN_FILENO, TCSADRAIN, &was);
	return all_colors(b);
}

static void ask_dcos(void)
{
	if (!in_dcos || !full_depth)
		return;
	if (colors_asked)
		emitf(ASK_COLOR);
	if (asked > 2)
		follow(-1);
	else
		asked++;
	emitf("\033]10;?\033\\\033]11;?\033\\");
	flush_out();
}

/* 10;rgb:d6d6/dede/ebeb and then 11 with the background */
static void on_answer(const char *s)
{
	unsigned what, r, g, b;
	int c, now = dk_choice_theme(DK_SHARED);

	if (!strncmp(s, "1$r", 3)) {
		int bits = all_colors(s) ? 24 : 8;
		if (bits != full_depth && colors_asked) {
			full_depth = bits;
			use_theme(theme_pick);
			resized = 1; /* draw all of it */
		}
		return;
	}
	if (sscanf(s, "%2u;rgb:%4x/%4x/%4x", &what, &r, &g, &b) != 4)
		return;
	c = (int)(r >> 8 << 16 | g >> 8 << 8 | b >> 8);
	if (what == 10)
		told_text = c;
	if (what != 11)
		return;
	asked = 0;
	for (int i = -1; i < dk_theme_count(); i++) { /* the shared one first, as two may look the same */
		const struct dk_theme *t = dk_theme_get(i < 0 ? now : i);
		if ((int)t->c[DK_BG] == c && (int)t->c[DK_TEXT] == told_text) {
			follow(i < 0 ? now : i);
			return;
		}
	}
	follow(-1);
}

/* ------------------------------------------------------- the large digits */

/*
 * A digit is lines and arcs in a box of 1 x TALL, y down. How near a point is to them
 * tells how much of it is ink, so the edges are smooth in every size. The straight lines
 * are as wide as whole pixels and begin at one, as they would have a blurred side otherwise.
 */
#define TALL  1.7
#define THICK .1   /* half of a line */
#define GAP   .46

/* 'l' x y x y, 'a' x y r from to, in degrees, 'o' x y, half of the width and height, how square */
struct stroke { char kind; double a, b, c, d, e; };
static const struct stroke digits[10][4] = {
	{ { 'o', .5, .85, .5, .85, 2.3 } },
	{ { 'l', .2, .34, .62, 0, 0 }, { 'l', .62, 0, .62, 1.7, 0 } },
	{ { 'a', .5, .5, .5, 185, 400 }, { 'l', .883, .821, 0, 1.7, 0 }, { 'l', 0, 1.7, 1, 1.7, 0 } },
	{ { 'a', .5, .41, .41, 200, 450 }, { 'a', .5, 1.26, .44, 270, 515 } },
	{ { 'l', .74, 0, 0, 1.22, 0 }, { 'l', 0, 1.22, 1, 1.22, 0 }, { 'l', .74, 0, .74, 1.7, 0 } },
	{ { 'l', .9, 0, .17, 0, 0 }, { 'l', .17, 0, .1, .82, 0 }, { 'a', .48, 1.18, .52, 224, 510 } },
	{ { 'a', .5, 1.2, .5, 0, 360 }, { 'l', .7, 0, .06, .96, 0 } },
	{ { 'l', 0, 0, 1, 0, 0 }, { 'l', 1, 0, .34, 1.7, 0 } },
	{ { 'a', .5, .41, .41, 0, 360 }, { 'a', .5, 1.26, .44, 0, 360 } },
	{ { 'a', .5, .5, .5, 0, 360 }, { 'l', .3, 1.7, .94, .74, 0 } }
};

static double stroke_distance(const struct stroke *s, double x, double y)
{
	if (s->kind == 'l') {
		double dx = s->c - s->a, dy = s->d - s->b;
		double t = ((x - s->a) * dx + (y - s->b) * dy) / (dx * dx + dy * dy);
		t = fmin(fmax(t, 0), 1);
		return hypot(x - s->a - t * dx, y - s->b - t * dy);
	}
	if (s->kind == 'o') { /* near the line this is as good as exact */
		double u = fmax(fabs(x - s->a) / s->c, 1e-6), v = fmax(fabs(y - s->b) / s->d, 1e-6);
		double f = pow(pow(u, s->e) + pow(v, s->e), 1 / s->e);
		return fabs(f - 1) / hypot(pow(u / f, s->e - 1) / s->c, pow(v / f, s->e - 1) / s->d);
	}
	double a = atan2(y - s->b, x - s->a) * 180 / M_PI, from = s->d * M_PI / 180, to = s->e * M_PI / 180;
	while (a < s->d)
		a += 360;
	if (a <= s->e)
		return fabs(hypot(x - s->a, y - s->b) - s->c);
	return fmin(hypot(x - s->a - s->c * cos(from), y - s->b - s->c * sin(from)),
	            hypot(x - s->a - s->c * cos(to), y - s->b - s->c * sin(to)));
}

/* The scale is whole. The height is made so, too, by drawing a little higher or lower. */
static double tall(double scale) { return round(TALL * scale); }
static double to_pixel(double v, double scale) { return round(v * scale) / scale; }

static double glyph_distance(char c, double x, double y, double scale)
{
	double d = 9, down = tall(scale) / TALL;
	y *= scale / down;
	if (c == ':')
		return fmin(hypot(x, y - to_pixel(.5, down)), hypot(x, y - to_pixel(1.2, down))) - .04; /* a little larger */
	for (int i = 0; i < 4 && digits[c - '0'][i].kind; i++) {
		struct stroke s = digits[c - '0'][i];
		if (c == '1' || c == '4') { /* the others have their straight lines at the sides */
			s.a = to_pixel(s.a, scale);
			s.b = to_pixel(s.b, down);
			s.c = to_pixel(s.c, scale);
			s.d = to_pixel(s.d, down);
		}
		d = fmin(d, stroke_distance(&s, x, y));
	}
	return d;
}

static double thickness(double scale) { return fmax(round(2 * THICK * scale), 1) / 2 / scale; }
static double gap_of(double scale) { return to_pixel(GAP - 2 * THICK, scale) + 2 * thickness(scale); }

/* Of the text in units of a digit, with the lines. */
static double big_width(const char *s, double scale)
{
	double w = 2 * thickness(scale) - gap_of(scale);
	for (; *s; s++)
		w += (*s == ':' ? 0 : 1) + gap_of(scale);
	return w;
}

/* One of the colors 16-255 of the terminal. */
static uint32_t palette(int i)
{
	static const uint8_t step[6] = { 0, 95, 135, 175, 215, 255 };
	if (i >= 232)
		return (uint32_t)(8 + 10 * (i - 232)) * 0x10101u;
	i -= 16;
	return (uint32_t)(step[i / 36] << 16 | step[i / 6 % 6] << 8 | step[i % 6]);
}

/*
 * The color of an edge that has this much ink. Among 256 colors most of the shades between
 * two are missing, and the nearest ones are gray or of another hue. So only those are taken
 * that are really between the two. If there are none, the edge is sharp.
 */
static uint32_t shade(uint32_t bg, uint32_t c, double ink)
{
	static uint32_t from = 1u << 25, to, got[240];
	static double at[240];
	static int n;

	if (depth != 8)
		return dk_mix(bg, c, ink);
	if (from != bg || to != c) {
		uint32_t a = palette(dk_256(bg)), b = palette(dk_256(c));
		double len = 0;
		from = bg;
		to = c;
		n = 2;
		at[0] = 0, got[0] = bg;
		at[1] = 1, got[1] = c;
		for (int s = 0; s < 24; s += 8)
			len += pow((int)(b >> s & 255) - (int)(a >> s & 255), 2);
		for (int i = 16; i < 256 && len > 0; i++) {
			uint32_t x = palette(i);
			double t = 0, off = 0;
			for (int s = 0; s < 24; s += 8)
				t += ((int)(x >> s & 255) - (int)(a >> s & 255)) * ((int)(b >> s & 255) - (int)(a >> s & 255)) / len;
			for (int s = 0; s < 24; s += 8)
				off += pow((int)(x >> s & 255) - (int)(a >> s & 255) - t * ((int)(b >> s & 255) - (int)(a >> s & 255)), 2);
			if (t > .15 && t < .85 && off < fmin(.012, .1 * t * t) * len)
				at[n] = t, got[n++] = x;
		}
	}
	int best = 0;
	for (int i = 1; i < n; i++)
		if (fabs(at[i] - ink) < fabs(at[best] - ink))
			best = i;
	return got[best];
}

static int big_rows(double scale) { return (int)ceil(tall(scale) / 2 + thickness(scale) * scale); }

/*
 * A cell from the ink in its quarters: the two shades and the block that are nearest to it.
 * With few colors there is only ink or none.
 */
static void put_quarters(int y, int x, const double ink[4], uint32_t c)
{
	/* bits: upper left, upper right, lower left, lower right */
	static const uint16_t block[16] = { ' ', 0x2598, 0x259d, 0x2580, 0x2596, 0x258c, 0x259e, 0x259b,
	                                    0x2597, 0x259a, 0x2590, 0x259c, 0x2584, 0x2599, 0x259f, 0x2588 };
	int best = 0;
	double least = 9, in = 0, off = 0;
	if (depth < 8) {
		for (int i = 0; i < 4; i++)
			best |= (ink[i] > .5) << i;
		if (best)
			set_cell(y, x, block[best], c, KEEP, 0);
		return;
	}
	for (int m = 0; m < 8; m++) { /* the others are these with the shades changed */
		double sum[2] = { 0, 0 }, bad = 0;
		int n[2] = { 0, 0 };
		for (int i = 0; i < 4; i++)
			sum[m >> i & 1] += ink[i], n[m >> i & 1]++;
		for (int i = 0; i < 2; i++)
			sum[i] /= imax(n[i], 1);
		for (int i = 0; i < 4; i++)
			bad += (ink[i] - sum[m >> i & 1]) * (ink[i] - sum[m >> i & 1]);
		if (bad < least - 1e-4)
			least = bad, best = m, off = sum[0], in = sum[1];
	}
	uint32_t bg = role(DK_BG), one = shade(bg, c, in), two = shade(bg, c, off);
	set_cell(y, x, one == two ? ' ' : block[best], one, two, 0);
}

/* scale: half rows, which are as wide as a column, for a unit. */
static void draw_big(int y0, const char *s, double scale, uint32_t top, uint32_t bottom)
{
	const char *term = getenv("TERM");
	int quarters = unicode && !(term && !strcmp(term, "linux")); /* the font of the console has only halves */
	double w = big_width(s, scale) * scale, thick = thickness(scale), gap = gap_of(scale);
	int cols = (int)round(w), rows = big_rows(scale), x0 = (C - cols) / 2;

	for (int r = 0; r < rows; r++)
		for (int k = 0; k < cols; k++) {
			double ink[4], px = (k + .5) / scale - thick;
			const char *g = s;
			for (; g[1]; g++) { /* the glyph that is nearest */
				double gw = *g == ':' ? 0 : 1;
				if (px < gw + gap / 2)
					break;
				px -= gw + gap;
			}
			uint32_t c = dk_mix(top, bottom, (double)r / rows), bg = role(DK_BG);
			if (quarters) {
				double far = (thick - glyph_distance(*g, px, (2 * r + 1) / scale - thick, scale)) * scale;
				if (far < -1.7)
					continue; /* no edge is near */
				for (int i = 0; i < 4; i++) {
					double qx = px + (i % 2 ? .25 : -.25) / scale;
					ink[i] = far > 1.7;
					for (int h = 0; h < 2 && far <= 1.7; h++)
						ink[i] += fmin(fmax(.5 + 2 * scale * (thick - glyph_distance(*g, qx, (2 * r + i / 2 + .25 + .5 * h) / scale - thick, scale)), 0), 1) / 2;
				}
				if (ink[0] + ink[1] + ink[2] + ink[3] > .04)
					put_quarters(y0 + r, x0 + k, ink, c);
				continue;
			}
			for (int h = 0; h < 2; h++) {
				double py = (2 * r + h + .5) / scale - thick;
				ink[h] = fmin(fmax(.5 + (thick - glyph_distance(*g, px, py, scale)) * scale, 0), 1);
			}
			if (ink[0] <= .02 && ink[1] <= .02)
				continue;
			if (depth >= 8) {
				uint32_t u = shade(bg, c, ink[0]), l = shade(bg, c, ink[1]);
				set_cell(y0 + r, x0 + k, u == l ? ' ' : 0x2580, u, l, 0);
			} else {
				int u = ink[0] > .5, l = ink[1] > .5;
				if (u || l)
					set_cell(y0 + r, x0 + k, u && l ? 0x2588 : u ? 0x2580 : 0x2584, c, KEEP, 0);
			}
		}
}

/* ------------------------------------------------------------ the picture */

enum { V_CLOCK, V_WEEKS };
enum { M_NONE, M_THEME, M_HELP };
static int view, mode, pick_was;
static int chosen;      /* the Monday of a week in the view of weeks, or 0 for this one */
static int weeks_y, weeks_n, weeks_first; /* the list, for the mouse */

static uint32_t phase_color(void)
{
	return now_.state == PAUSED ? role(DK_DIM) : role(now_.phase == WORK ? DK_ACCENT : DK_GOOD);
}

/* A line with a precision of half a column. track: the color of the rest, or that of the background. */
static void draw_bar(int y, int x, int w, double f, uint32_t fg, uint32_t track)
{
	int n = (int)(fmin(fmax(f, 0), 1) * w * 2 + .5);
	if (f > 0 && !n)
		n = 1;
	for (int i = 0; i < w; i++, n -= 2)
		if (n > 0)
			set_cell(y, x + i, n > 1 ? 0x2501 : 0x2578, fg, KEEP, 0);
		else if (track != role(DK_BG))
			set_cell(y, x + i, 0x2500, track, KEEP, 0);
}

static int hint(int x, const char *key, const char *what)
{
	if (x + width(key) + width(what) + 2 > C)
		return C;
	x = put(R - 1, x, role(DK_ACCENT), BOLD, key);
	return put(R - 1, x + 1, role(DK_DIM), 0, what) + 2;
}

static void draw_footer(void)
{
	int x = 1;
	if (mode == M_THEME) {
		char name[80];
		x = put(R - 1, x, role(DK_ACCENT), BOLD, "Theme ");
		x = put(R - 1, x, role(DK_BRIGHT), BOLD, theme_name(name, sizeof name)) + 2;
		x = hint(x, "↑↓", "next");
		x = hint(x, "Enter", theme_pick < 0 ? "keep" : "only here");
		if (theme_pick >= 0)
			x = hint(x, "s", "for all");
		hint(x, "Esc", "cancel");
		return;
	}
	if (*notice) {
		put(R - 1, x, role(DK_WARN), 0, notice);
		return;
	}
	if (view == V_WEEKS) {
		x = hint(x, "↑↓", "week");
		x = hint(x, "Esc", "clock");
	} else {
		x = hint(x, "Space", now_.state == RUNS ? "pause" : now_.state == PAUSED ? "go on" : "start");
		x = hint(x, "n", now_.phase == WORK ? "to the break" : "to work");
		if (now_.state != READY || now_.round)
			x = hint(x, "x", "stop");
		x = hint(x, "+-", "minutes");
		x = hint(x, "w", "weeks");
	}
	x = hint(x, "?", "help");
	hint(x, "q", "quit");
}

/* Today and this week on one line. */
static void draw_today(int y)
{
	int today = day_of(wall()), monday = monday_of(today), x, n = day_periods(today);
	double most = 3600; /* a short beginning is not a full bar */
	char a[24], b[24], left[64];

	snprintf(left, sizeof left, "Today %s · %d period%s", span(day_seconds(today), a), n, n == 1 ? "" : "s");
	span(week_seconds(monday), b);
	int w = width(left) + 4 + 7 + 2 + 5 + (int)strlen(b);
	if (w > C - 2) {
		put_mid(y, role(DK_DIM), 0, left);
		return;
	}
	x = put(y, (C - w) / 2, role(DK_DIM), 0, left) + 4;
	for (int i = 0; i < 7; i++)
		most = fmax(most, day_seconds(monday + i));
	for (int i = 0; i < 7; i++) {
		double s = day_seconds(monday + i);
		set_cell(y, x++, s > 0 ? 0x2581 + (uint32_t)(s / most * 7) : 0x00b7,
		         role(s <= 0 ? DK_FAINT : monday + i == today ? DK_ACCENT : DK_COOL), KEEP, 0);
	}
	x = put(y, x + 2, role(DK_DIM), 0, "Week ");
	put(y, x, role(DK_DIM), 0, b);
}

static void draw_clock(void)
{
	double left = fmax(left_of(&now_), 0), scale;
	int s = (int)ceil(left - .001), rows, y, bar, today = R >= 11;
	char t[16], info[80], b[8];
	uint32_t c = phase_color(), low = now_.state == RUNS && depth > 8 ? dk_mix(c, role(now_.phase == WORK ? DK_ACCENT2 : DK_S8), .55) : c;

	if (set.seconds || s < 60)
		snprintf(t, sizeof t, "%d:%02d", s / 60, s % 60);
	else
		snprintf(t, sizeof t, "%d", (s + 59) / 60);
	/* name, air, the digits, air, bar, air, a line; and at the bottom today and the keys */
	int room = R - 6 - 1 - 2 * today;
	scale = fmin((C - 4) * .74 / big_width(t, 20), room * 2 / (TALL + 2 * THICK));
	scale = floor(fmin(scale, 26));
	while (scale >= 5 && (big_rows(scale) > room || big_width(t, scale) * scale > C - 2))
		scale--; /* rounded up */
	int large = scale >= 5;
	rows = large ? big_rows(scale) : 1;
	int air = large || R >= 12, block = rows + 3 + 3 * air;
	y = imax((R - 1 - 2 * today - block) / 2, 0);

	snprintf(info, sizeof info, "%s%s", phase_title[now_.phase],
	         now_.state == PAUSED ? ", paused" : now_.state == READY && now_.at > 0 ? ", ready" : "");
	put_mid(y, c, BOLD, info);
	y += 1 + air;
	if (large)
		draw_big(y, t, scale, c, low);
	else
		put_mid(y, role(DK_BRIGHT), BOLD, t);
	y += rows + air;
	bar = imin(imax(large ? (int)round(big_width(t, scale) * scale) : 0, 24), C - 2);
	draw_bar(y, (C - bar) / 2, bar, 1 - left / now_.length, c, role(DK_LINE));
	y += 1 + air;

	/* The rounds, and when it ends. */
	info[0] = 0;
	if (now_.state == RUNS)
		snprintf(info, sizeof info, "until %s", clock_of(wall() + left, b));
	int dots = set.rounds <= 12 ? 2 * set.rounds - 1 : 0, w = dots + (*info && dots ? 3 : 0) + width(info), x = (C - w) / 2;
	for (int i = 0; i < set.rounds && dots; i++, x += 2) {
		int done = i < now_.round, here = i == now_.round && now_.phase == WORK && now_.state != READY;
		set_cell(y, x, done || (here && depth) ? 0x25cf : 0x25cb,
		         here ? c : role(done ? DK_GOOD : DK_FAINT), KEEP, here ? BOLD : 0);
	}
	put(y, x + (dots ? 2 : 0), role(DK_DIM), 0, info);
	if (today)
		draw_today(R - 3);
}

static const char *day_name(int day, char out_[16])
{
	struct tm tm = date_of(day);
	strftime(out_, 16, "%b %e", &tm);
	return out_;
}

static void week_name(int monday, char *o, size_t size)
{
	char a[16], b[16];
	snprintf(o, size, "%-6s – %s", day_name(monday, a), day_name(monday + 6, b));
}

static void draw_weeks(void)
{
	static const char *const names[] = { "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun" };
	int today = day_of(wall()), this_week = monday_of(today), y = 0, in = imax((C - 90) / 2, 1), end = C - in;
	int week = chosen ? chosen : this_week, bar = end - in - 9 - 18;
	int first = first_day ? imin(monday_of(first_day), this_week) : this_week, count = (this_week - first) / 7 + 1;
	double most = 1, most_week = 1;
	char t[64], u[24];

	for (int d = first; d < this_week + 7; d++)
		most = fmax(most, day_seconds(d));
	for (int d = first; d <= this_week; d += 7)
		most_week = fmax(most_week, week_seconds(d));
	week_name(week, t, sizeof t);
	int x = put(y, in, role(DK_BRIGHT), BOLD, week == this_week ? "This week" : t);
	snprintf(t, sizeof t, "week %d", week_number(week));
	put(y, x + 2, role(DK_DIM), 0, t);
	int n = week_periods(week);
	snprintf(t, sizeof t, "%s · %d period%s", span(week_seconds(week), u), n, n == 1 ? "" : "s");
	put_end(y, end, role(DK_ACCENT), BOLD, t);
	y += 2;
	for (int i = 0; i < 7; i++, y++) {
		int d = week + i, is = d == today;
		double s = day_seconds(d);
		snprintf(t, sizeof t, "%s %2d", names[i], date_of(d).tm_mday);
		put(y, in, role(is ? DK_BRIGHT : d > today ? DK_FAINT : DK_DIM), is ? BOLD : 0, t);
		if (bar > 3)
			draw_bar(y, in + 8, bar, s / most, role(is ? DK_ACCENT : DK_COOL), role(DK_BG));
		if (s > 0) {
			snprintf(t, sizeof t, "%s  %3d", span(s, u), day_periods(d));
			put_end(y, end, role(DK_TEXT), 0, t);
		}
	}
	/* All weeks, the newest first, and the chosen one in sight. */
	y++;
	for (int i = in; i < end; i++)
		set_cell(y, i, 0x2500, role(DK_LINE), KEEP, 0);
	weeks_y = ++y;
	weeks_n = imax(imin(count, R - 1 - y), 0);
	int at = (this_week - week) / 7;
	if (at < weeks_first)
		weeks_first = at;
	if (at >= weeks_first + weeks_n)
		weeks_first = at - weeks_n + 1;
	weeks_first = imax(imin(weeks_first, count - weeks_n), 0);
	for (int i = 0; i < weeks_n; i++, y++) {
		int d = this_week - 7 * (weeks_first + i), on = d == week;
		double s = week_seconds(d);
		if (on)
			for (int k = in - 1; k <= end; k++)
				set_cell(y, k, ' ', role(DK_SEL_FG), role(DK_SEL_BG), REV);
		week_name(d, t, sizeof t);
		put(y, in, role(on ? DK_SEL_FG : DK_DIM), on ? BOLD | REV : 0, t);
		if (bar > 14)
			draw_bar(y, in + 18, bar - 10, s / most_week, role(d == this_week ? DK_ACCENT : DK_COOL),
			         role(DK_BG));
		snprintf(t, sizeof t, "%s  %3d", span(s, u), week_periods(d));
		put_end(y, end, role(on ? DK_SEL_FG : DK_TEXT), on ? REV : 0, t);
	}
}

static void draw_help(void)
{
	static const char *const text[][2] = {
		{ "Space", "start, pause, go on" },
		{ "n", "end this one and begin the next" },
		{ "x", "stop, and begin again from the first round" },
		{ "+ -", "a minute more or less" },
		{ "", "before the start it is kept for later too" },
		{ "w Tab", "weeks, or back to the clock" },
		{ "c", "show the seconds or only the minutes" },
		{ "m", "sound at the end, or none" },
		{ "t", "choose a color theme" },
		{ "q", "quit; the clock goes on" },
		{ "", "" },
		{ "Mouse", "click the clock to start or pause it" },
	};
	int n = LEN(text), w = imin(60, C), h = imin(n + 4, R), x = (C - w) / 2, y = imax((R - h) / 2, 0);

	for (int i = 0; i < h; i++)
		fill(y + i, x, w, role(DK_PANEL));
	put(y + 1, x + 3, role(DK_BRIGHT), BOLD, "dczen " VERSION);
	for (int i = 0; i < n && i + 3 < h; i++) {
		put(y + 3 + i, x + 3, role(DK_ACCENT), BOLD, text[i][0]);
		put(y + 3 + i, x + 12, role(DK_TEXT), 0, text[i][1]);
	}
}

static void render(void)
{
	if (resized)
		resize();
	for (int y = 0; y < R; y++)
		fill(y, 0, C, role(DK_BG));
	if (view == V_WEEKS)
		draw_weeks();
	else
		draw_clock();
	fill(R - 1, 0, C, role(DK_BG));
	draw_footer();
	if (mode == M_HELP)
		draw_help();
	present();
}

/* ------------------------------------------------------------------ input */

enum { K_UP = 256, K_DOWN, K_LEFT, K_RIGHT, K_PGUP, K_PGDN, K_HOME, K_END, K_ESC, K_IGNORE };

static void keep(const char *key, const char *value)
{
	if (!*own_config || dk_set(own_config, key, value))
		say("Not saved: %s", *own_config ? strerror(errno) : "no home directory");
}

static void choose_week(int step)
{
	int this_week = monday_of(day_of(wall())), first = first_day ? monday_of(first_day) : this_week;
	int to = (chosen ? chosen : this_week) - 7 * step;
	chosen = imax(imin(to, this_week), imin(first, this_week));
	if (chosen == this_week)
		chosen = 0; /* it stays the newest one */
}

static void on_mouse(int b, int y, int press)
{
	if (!press || mode == M_THEME)
		return;
	if (mode == M_HELP)
		mode = M_NONE;
	else if (view == V_WEEKS && (b == 64 || b == 65))
		choose_week(b == 64 ? -1 : 1);
	else if (view == V_WEEKS && !b && y >= weeks_y && y < weeks_y + weeks_n)
		chosen = 0, choose_week(weeks_first + y - weeks_y);
	else if (view == V_CLOCK && !b && R >= 11 && y == R - 3)
		view = V_WEEKS;
	else if (view == V_CLOCK && !b && y < R - 1)
		clock_do(A_TOGGLE);
}

static void more(int action)
{
	char v[16];
	if (now_.state != READY) {
		clock_do(action);
		return;
	}
	int *m = &set.minutes[now_.phase];
	*m = imin(imax(*m + (action == A_MORE ? 1 : -1), 1), MAX_MINUTES);
	snprintf(v, sizeof v, "%d", *m);
	keep(phase_key[now_.phase], v);
	clock_do(A_LOOK);
}

static void on_key(int k)
{
	char msg[160];

	if (k == K_IGNORE)
		return;
	*notice = 0;
	if (mode == M_HELP) {
		mode = M_NONE;
		return;
	}
	if (mode == M_THEME) {
		if (k == K_DOWN || k == K_RIGHT || k == 'j' || k == 't') {
			use_theme(dk_choice_next(theme_pick, 1));
		} else if (k == K_UP || k == K_LEFT || k == 'k' || k == 'T') {
			use_theme(dk_choice_next(theme_pick, -1));
		} else if (k == '\r' || k == '\n' || k == 's') {
			int to = dk_choice_save(own_config, theme_pick, k == 's', msg, sizeof msg);
			say("Theme %s", msg);
			if (to != DK_NO_THEME)
				use_theme(to);
			mode = M_NONE;
		} else if (k == K_ESC || k == 'q') {
			use_theme(pick_was);
			mode = M_NONE;
		}
		return;
	}
	switch (k) {
	case 'q': quit = 1; return;
	case '?': mode = M_HELP; return;
	case 't': mode = M_THEME; pick_was = theme_pick; return;
	case 'w': case '\t': view = view == V_WEEKS ? V_CLOCK : V_WEEKS; chosen = 0; return;
	case 'm':
		set.sound = !set.sound;
		keep("sound", set.sound ? "yes" : "no");
		if (!*notice)
			say(set.sound ? "A sound at the end" : "No sound at the end");
		return;
	case 'c':
		set.seconds = !set.seconds;
		keep("seconds", set.seconds ? "yes" : "no");
		return;
	}
	if (view == V_WEEKS) {
		switch (k) {
		case K_UP: case 'k': choose_week(-1); break;
		case K_DOWN: case 'j': choose_week(1); break;
		case K_PGUP: choose_week(-imax(weeks_n - 1, 1)); break;
		case K_PGDN: choose_week(imax(weeks_n - 1, 1)); break;
		case K_HOME: chosen = 0; break;
		case K_END: choose_week(DAYS / 7); break;
		case K_ESC: view = V_CLOCK; break;
		}
		return;
	}
	switch (k) {
	case ' ': case '\r': case '\n': case 'p': clock_do(A_TOGGLE); break;
	case 'n': clock_do(A_SKIP); break;
	case 'x': clock_do(A_STOP); break;
	case '+': case '=': case K_UP: more(A_MORE); break;
	case '-': case K_DOWN: more(A_LESS); break;
	}
}

/* Takes one key from the buffer. Returns its length, 0 = incomplete. */
static int parse_key(const char *b, int n, int *key)
{
	int i = 2, m[3], num;

	*key = (unsigned char)b[0];
	if (b[0] != 27)
		return 1;
	*key = K_ESC;
	if (n == 1)
		return 0;
	if (b[1] != '[' && b[1] != 'O')
		return 1;
	while (i < n && b[i] >= '0' && b[i] <= '?')
		i++;
	if (i >= n)
		return 0;
	*key = K_IGNORE;
	num = atoi(b + 2);
	switch (b[i]) {
	case 'A': *key = K_UP; break;
	case 'B': *key = K_DOWN; break;
	case 'C': *key = K_RIGHT; break;
	case 'D': *key = K_LEFT; break;
	case 'H': *key = K_HOME; break;
	case 'F': *key = K_END; break;
	case 'P': *key = '?'; break; /* F1 */
	case '~':
		*key = num == 11 ? '?' : num == 5 ? K_PGUP : num == 6 ? K_PGDN : num == 1 || num == 7 ? K_HOME :
		       num == 4 || num == 8 ? K_END : K_IGNORE;
		break;
	case 'M': case 'm':
		if (b[2] == '<' && sscanf(b + 3, "%d;%d;%d", m, m + 1, m + 2) == 3)
			on_mouse(m[0], m[2] - 1, b[i] == 'M');
		break;
	}
	return i + 1;
}

/*
 * Takes what the terminal answers out of the keys. An answer may come in pieces, and its
 * letters must not be taken for keys. Returns how many bytes are left.
 */
static int take_answers(char *b, int n)
{
	static char text[64];
	static int len = -1; /* of the answer that is coming; -1 = none */
	int left = 0;

	for (int i = 0; i < n; i++) {
		if (len < 0) {
			if (in_dcos && b[i] == 27 && i + 1 < n && (b[i + 1] == ']' || (b[i + 1] == 'P' && colors_asked)))
				len = 0, i++;
			else
				b[left++] = b[i];
		} else if (b[i] == 7 || b[i] == '\\') {
			text[len] = 0;
			len = -1;
			on_answer(text);
		} else if (b[i] != 27 && ++len < LEN(text)) {
			text[len - 1] = b[i];
		} else if (b[i] != 27) {
			len = -1; /* not an answer to us */
		}
	}
	return left;
}

static void read_keys(void)
{
	char b[1024];
	int n = 0;

	for (;;) {
		struct pollfd p = { STDIN_FILENO, POLLIN, 0 };
		ssize_t r = read(STDIN_FILENO, b + n, sizeof b - 1 - (size_t)n);
		int at = 0, key, len;

		if (r <= 0) {
			/* Readable but nothing to read: the terminal is gone. */
			if (!r || (errno != EINTR && errno != EAGAIN))
				quit = 1;
			return;
		}
		n = take_answers(b, n + (int)r);
		b[n] = 0;
		while (at < n && !quit && (len = parse_key(b + at, n - at, &key))) {
			on_key(key);
			at += len;
		}
		memmove(b, b + at, (size_t)(n - at));
		n -= at;
		if (!n || quit)
			return;
		/* A lone Esc, or the rest of a sequence is still on its way. */
		if (poll(&p, 1, 30) <= 0) {
			if (n == 1)
				on_key(K_ESC);
			return;
		}
	}
}

/* ------------------------------------------------------------------- main */

static void on_signal(int sig)
{
	if (sig == SIGWINCH)
		resized = 1;
	else if (sig == SIGTSTP)
		suspend = 1;
	else
		quit = 1;
}

static void on_crash(int sig)
{
	tui_leave();
	signal(sig, SIG_DFL);
	raise(sig);
}

static void setup_signals(void)
{
	static const int handled[] = { SIGWINCH, SIGTSTP, SIGINT, SIGTERM, SIGHUP, SIGQUIT };
	static const int crash[] = { SIGSEGV, SIGBUS, SIGABRT, SIGFPE };
	struct sigaction sa;
	sigset_t block;

	memset(&sa, 0, sizeof sa);
	sigemptyset(&sa.sa_mask);
	sigemptyset(&block);
	sa.sa_handler = on_signal;
	for (int i = 0; i < LEN(handled); i++) {
		sigaction(handled[i], &sa, NULL);
		sigaddset(&block, handled[i]);
	}
	sa.sa_handler = on_crash;
	for (int i = 0; i < LEN(crash); i++)
		sigaction(crash[i], &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
	/* They are delivered only while ppoll() sleeps, so none is missed. */
	sigprocmask(SIG_BLOCK, &block, &wait_mask);
	for (int i = 0; i < LEN(handled); i++)
		sigdelset(&wait_mask, handled[i]);
}

static void describe(char *o, size_t size)
{
	int s = (int)ceil(fmax(left_of(&now_), 0));
	char b[8];
	if (now_.state == READY)
		snprintf(o, size, "No clock runs");
	else if (now_.state == PAUSED)
		snprintf(o, size, "%s is paused, %d:%02d left", phase_title[now_.phase], s / 60, s % 60);
	else
		snprintf(o, size, "%s until %s, %d:%02d left", phase_title[now_.phase],
		         clock_of(wall() + s, b), s / 60, s % 60);
}

static void run(void)
{
	setup_signals();
	clock_do(A_LOOK);
	tui_enter();
	ask_dcos();
	render();
	while (!quit) {
		struct pollfd p = { STDIN_FILENO, POLLIN, 0 };
		double left = left_of(&now_), wait = 1;
		struct timespec ts;
		int r;

		/* Wake just after the second changes. The rest is looked at once a second. */
		if (now_.state == RUNS && left > 0)
			wait = left - floor(left) + .004;
		ts.tv_sec = (time_t)wait;
		ts.tv_nsec = (long)((wait - (double)ts.tv_sec) * 1e9);
		r = ppoll(&p, 1, &ts, &wait_mask);
		if (quit)
			break;
		if (suspend) {
			suspend = 0;
			tui_leave();
			raise(SIGSTOP);
			tui_enter();
		}
		while (waitpid(-1, NULL, WNOHANG) > 0) /* notify-send */
			;
		/* Another dc program may have saved a theme for all. */
		if (theme_pick == DK_SHARED && mode != M_THEME && dk_changed())
			use_theme(theme_pick);
		if (!r)
			ask_dcos();
		if (r > 0 && p.revents & (POLLERR | POLLNVAL))
			break;
		clock_do(A_LOOK);
		if (r > 0)
			read_keys();
		if (*notice && awake() >= notice_until)
			*notice = 0;
		if (!quit)
			render();
	}
	tui_leave();
	if (now_.state != READY) {
		char t[100];
		describe(t, sizeof t);
		puts(t);
	}
}

static void print_status(int json)
{
	char t[100];
	load_now(&now_);
	advance(&now_, 1); /* the one with the screen records it and tells of it */
	if (!json) {
		describe(t, sizeof t);
		puts(t);
		return;
	}
	read_log();
	int today = day_of(wall());
	printf("{\"version\": \"%s\", \"phase\": \"%s\", \"state\": \"%s\", \"left\": %d, \"length\": %.0f, "
	       "\"round\": %d, \"rounds\": %d, \"today\": {\"seconds\": %.0f, \"periods\": %d}, "
	       "\"week\": {\"seconds\": %.0f, \"periods\": %d}}\n",
	       VERSION, phase_key[now_.phase], state_name[now_.state], (int)ceil(left_of(&now_)), now_.length,
	       now_.round, set.rounds, day_seconds(today), day_periods(today),
	       week_seconds(monday_of(today)), week_periods(monday_of(today)));
}

static void print_weeks(int n)
{
	int monday = monday_of(day_of(wall()));
	char a[24], name[64];
	load_now(&now_);
	advance(&now_, 1);
	read_log();
	puts("Week                   Mon   Tue   Wed   Thu   Fri   Sat   Sun   Total  Periods");
	for (int i = 0; i < n && (!i || (first_day && monday + 6 >= first_day)); i++, monday -= 7) {
		struct tm tm = date_of(monday + 3);
		snprintf(name, sizeof name, "%d-W%02d", tm.tm_year + 1900, week_number(monday));
		printf("%s ", name);
		strftime(name, sizeof name, "%m-%d", &(struct tm){ .tm_mon = date_of(monday).tm_mon, .tm_mday = date_of(monday).tm_mday });
		printf(" %s   ", name);
		for (int d = 0; d < 7; d++)
			printf(" %5s", day_seconds(monday + d) > 0 ? span(day_seconds(monday + d), a) : "-");
		printf("  %6s  %7d\n", span(week_seconds(monday), a), week_periods(monday));
	}
}

static void usage(FILE *f)
{
	fputs(
"Usage: dczen [options] [command]\n"
"A calm focus timer: a large clock, periods of work, breaks, and the weeks.\n\n"
"  -w, --work MIN        minutes of work, 1-180 (default 25)\n"
"  -b, --break MIN       minutes of a break (default 5)\n"
"  -l, --long-break MIN  minutes of the break after the last round (default 15)\n"
"  -r, --rounds N        periods of work before a long break, 1-12 (default 4)\n"
"  -t, --theme NAME      shared, or a theme of the dc programs, such as nord\n"
"      --colors N        0, 16, 256 or 24bit; normally detected\n"
"      --ascii           draw without Unicode\n"
"      --unicode         draw with Unicode whatever the locale\n"
"      --no-mouse        leave the mouse to the terminal\n"
"  -h, --help            show this help\n"
"  -V, --version         show the version\n\n"
"Commands, which end at once:\n"
"  start, pause, toggle  the clock; toggle does the one that is possible\n"
"  skip                  end this period and begin the next\n"
"  stop                  stop, and begin again from the first round\n"
"  status [--json]       what the clock says; ends with 1 if none runs\n"
"  weeks [N]             the last N weeks as a table (default 10)\n\n"
"Press ? in the program for the keys. The clock goes on when dczen is closed.\n"
"The settings are in ~/.config/dczen/config. NO_COLOR is honored.\n", f);
}

static void bad(const char *what, const char *value)
{
	fprintf(stderr, "dczen: %s: %s\nTry 'dczen --help'.\n", what, value);
	exit(2);
}

static int number(const char *s, int high, const char *what)
{
	char *end;
	long v = strtol(s, &end, 10);
	if (end == s || *end || v < 1 || v > high)
		bad(what, s);
	return (int)v;
}

/* A mistake in the file is told, and the usual value is used. */
static void read_settings(void)
{
	static const struct { const char *key; int *to, high; } numbers[] = {
		{ "work", &set.minutes[WORK], MAX_MINUTES }, { "break", &set.minutes[BREAK], MAX_MINUTES },
		{ "long_break", &set.minutes[LONG], MAX_MINUTES }, { "rounds", &set.rounds, 12 }
	};
	static const struct { const char *key; int *to; } yes[] = {
		{ "auto_break", &set.auto_break }, { "auto_work", &set.auto_work }, { "seconds", &set.seconds },
		{ "sound", &set.sound }, { "notify", &set.notify }
	};
	char v[64], *end;

	if (!*own_config)
		return;
	for (int i = 0; i < LEN(numbers); i++)
		if (dk_get(own_config, numbers[i].key, v, sizeof v)) {
			long n = strtol(v, &end, 10);
			if (end == v || *end || n < 1 || n > numbers[i].high)
				say("In the settings %s is not from 1 to %d", numbers[i].key, numbers[i].high);
			else
				*numbers[i].to = (int)n;
		}
	for (int i = 0; i < LEN(yes); i++)
		if (dk_get(own_config, yes[i].key, v, sizeof v)) {
			if (dk_switch(v) < 0)
				say("In the settings %s is not yes or no", yes[i].key);
			else
				*yes[i].to = dk_switch(v);
		}
}

int main(int argc, char **argv)
{
	enum { O_COLORS = 1000, O_ASCII, O_UNICODE, O_NOMOUSE, O_JSON };
	static const struct option options[] = {
		{ "work", 1, 0, 'w' }, { "break", 1, 0, 'b' }, { "long-break", 1, 0, 'l' }, { "rounds", 1, 0, 'r' },
		{ "theme", 1, 0, 't' }, { "colors", 1, 0, O_COLORS }, { "ascii", 0, 0, O_ASCII },
		{ "unicode", 0, 0, O_UNICODE }, { "no-mouse", 0, 0, O_NOMOUSE }, { "json", 0, 0, O_JSON },
		{ "help", 0, 0, 'h' }, { "version", 0, 0, 'V' }, { 0, 0, 0, 0 }
	};
	static const char *const commands[] = { "start", "pause", "toggle", "skip", "stop" };
	static const int actions[] = { A_START, A_PAUSE, A_TOGGLE, A_SKIP, A_STOP };
	struct dk_config shared;
	int o, colors = -1, json = 0, action = A_LOOK;

	dk_load(&shared); /* first, because -t may name a theme of the user */
	dk_own_path(own_config, sizeof own_config, "dczen");
	read_settings();
	while ((o = getopt_long(argc, argv, "w:b:l:r:t:hV", options, NULL)) != -1) {
		switch (o) {
		case 'w': set.minutes[WORK] = number(optarg, MAX_MINUTES, "bad number of minutes"); break;
		case 'b': set.minutes[BREAK] = number(optarg, MAX_MINUTES, "bad number of minutes"); break;
		case 'l': set.minutes[LONG] = number(optarg, MAX_MINUTES, "bad number of minutes"); break;
		case 'r': set.rounds = number(optarg, 12, "bad number of rounds"); break;
		case 't':
			theme_pick = dk_choice_find(optarg);
			if (theme_pick == DK_NO_THEME)
				bad("unknown theme", optarg);
			break;
		case O_COLORS:
			colors = !strcmp(optarg, "0") ? 0 : !strcmp(optarg, "16") ? 4 : !strcmp(optarg, "256") ? 8 :
			         !strcmp(optarg, "24bit") ? 24 : -1;
			if (colors < 0)
				bad("unknown number of colors", optarg);
			break;
		case O_ASCII: unicode = 0; break;
		case O_UNICODE: unicode = 1; break;
		case O_NOMOUSE: mouse = 0; break;
		case O_JSON: json = 1; break;
		case 'h': usage(stdout); return 0;
		case 'V': puts("dczen " VERSION); return 0;
		default: fputs("Try 'dczen --help'.\n", stderr); return 2;
		}
	}
	const char *command = optind < argc ? argv[optind++] : NULL;
	int weeks = 10;
	if (command && !strcmp(command, "weeks") && optind < argc)
		weeks = number(argv[optind++], DAYS / 7, "bad number of weeks");
	if (optind < argc)
		bad("unexpected argument", argv[optind]);
	if (json && (!command || strcmp(command, "status")))
		bad("only for the command status", "--json");
	for (int i = 0; command && i < LEN(commands); i++)
		if (!strcmp(command, commands[i]))
			action = actions[i];
	if (command && action == A_LOOK && strcmp(command, "status") && strcmp(command, "weeks"))
		bad("unknown command", command);

	data_path(now_path, "XDG_STATE_HOME", ".local/state", "now");
	data_path(lock_path, "XDG_STATE_HOME", ".local/state", "lock");
	data_path(log_path, "XDG_DATA_HOME", ".local/share", "log");
	if (command && !strcmp(command, "status")) {
		print_status(json);
		return now_.state != RUNS;
	}
	if (command && !strcmp(command, "weeks")) {
		print_weeks(weeks);
		return 0;
	}
	if (command) {
		char t[100];
		if (!*now_path) {
			fputs("dczen: the clock could not be saved\n", stderr);
			return 1;
		}
		*notice = 0;
		clock_do(action);
		if (strstr(notice, " could not be ")) {
			fprintf(stderr, "dczen: %s\n", notice);
			return 1;
		}
		describe(t, sizeof t);
		puts(t);
		return 0;
	}

	if (!isatty(STDOUT_FILENO)) {
		fputs("dczen: standard output is not a terminal\n", stderr);
		return 1;
	}
	if (theme_pick == DK_NO_THEME)
		theme_pick = dk_choice_own(own_config);
	paint = shared.background != 0;
	if (mouse < 0)
		mouse = shared.mouse != 0;
	setlocale(LC_CTYPE, "");
	if (unicode < 0)
		unicode = shared.ascii != 1 && !strcasecmp(nl_langinfo(CODESET), "UTF-8");
	depth = colors >= 0 ? colors : dk_color_bits();
	if (depth && colors < 0 && shared.color >= 0)
		depth = shared.color;
	in_dcos = getenv("DCOS") != NULL;
	colors_asked = colors < 0 && shared.color < 0 && depth >= 8;
	if (colors_asked && depth == 8 && !in_dcos && ask_terminal())
		depth = 24;
	full_depth = depth;
	use_theme(theme_pick);
	run();
	return 0;
}
