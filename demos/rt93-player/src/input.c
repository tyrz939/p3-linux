/* SPDX-License-Identifier: MIT */
/*
 * Keys, from the keyboards of the machine (evdev) and from the terminal the player was started
 * in, which may be at the other end of an SSH connection.
 *
 * A keyboard is grabbed, because otherwise the console behind the picture gets its keys as well:
 * a login prompt, or this very program a second time if it was started there. It is grabbed
 * once no key is held, or the console would never see that Enter was let go.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include <linux/input.h>

#include "player.h"

#define GRAB_POLLS	120	/* 2 s */
#define ESC_POLLS	6	/* 0.1 s without more: it was the key and not a sequence */

/* struct input_event, whatever the C library makes of time_t. */
struct event {
	unsigned long sec, usec;
	uint16_t type, code;
	int32_t value;
};

/* ================================================================= evdev */

#define LONG_BITS	(8 * sizeof(unsigned long))
struct key_bits {
	unsigned long w[KEY_CNT / LONG_BITS + 1];
};

static bool has(const struct key_bits *k, uint32_t key)
{
	return k->w[key / LONG_BITS] >> key % LONG_BITS & 1;
}

static bool held(int fd, struct key_bits *k)
{
	*k = (struct key_bits){ 0 };
	if (ioctl(fd, (int)EVIOCGKEY(sizeof(*k)), k) < 0)
		return true;	/* fail closed: never grab without a confirmed all-clear */
	for (size_t i = 0; i < sizeof(k->w) / sizeof(k->w[0]); i++)
		if (k->w[i])
			return true;
	return false;
}

/* `repeat`: does it go on while the key is held? */
static enum act from_key(uint32_t code, bool *repeat)
{
	*repeat = false;
	switch (code) {
	case KEY_UP: case KEY_K:		*repeat = true; return ACT_UP;
	case KEY_DOWN: case KEY_J:		*repeat = true; return ACT_DOWN;
	case KEY_PAGEUP:			*repeat = true; return ACT_PAGE_UP;
	case KEY_PAGEDOWN:			*repeat = true; return ACT_PAGE_DOWN;
	case KEY_MINUS: case KEY_KPMINUS:	*repeat = true; return ACT_VOL_DOWN;
	case KEY_EQUAL: case KEY_KPPLUS:	*repeat = true; return ACT_VOL_UP;
	case KEY_LEFT:				*repeat = true; return ACT_TRACK_LEFT;
	case KEY_RIGHT:				*repeat = true; return ACT_TRACK_RIGHT;
	case KEY_HOME:				return ACT_HOME;
	case KEY_END:				return ACT_END;
	case KEY_ENTER: case KEY_KPENTER:	return ACT_PLAY;
	case KEY_SPACE:				return ACT_PAUSE;
	case KEY_LEFTBRACE: case KEY_P:		return ACT_PREV;
	case KEY_RIGHTBRACE: case KEY_N:	return ACT_NEXT;
	case KEY_COMMA:				return ACT_BACK;
	case KEY_DOT:				return ACT_FORWARD;
	case KEY_L:				return ACT_LOOP;
	case KEY_M:				return ACT_MUTE;
	case KEY_S:				return ACT_SOLO;
	case KEY_Q: case KEY_ESC:		return ACT_QUIT;
	default:
		if (code >= KEY_1 && code <= KEY_9)
			return (enum act)(ACT_MUTE_1 + (code - KEY_1));
		return ACT_NONE;
	}
}

static void dev_close(struct input *in, uint32_t i)
{
	close(in->dev[i].fd);
	in->dev[i].fd = -1;
	in->dev[i].grabbed = in->dev[i].ctrl = false;
}

/* One device per call: to find a new keyboard costs a frame next to nothing. */
static void dev_scan(struct input *in)
{
	const uint32_t i = in->scan++ % INPUT_DEVICES;
	struct key_bits k = { 0 };
	char path[32];
	int fd;

	if (in->dev[i].fd >= 0)
		return;
	snprintf(path, sizeof(path), "/dev/input/event%u", i);
	if (in->dev[i].ignored) {	/* until it is gone: opening a mouse is slow */
		in->dev[i].ignored = !access(path, F_OK);
		return;
	}
	fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0)
		return;
	if (ioctl(fd, (int)EVIOCGBIT(EV_KEY, sizeof(k)), &k) < 0 || !has(&k, KEY_ENTER) ||
	    !has(&k, KEY_Q)) {
		in->dev[i].ignored = true;	/* a mouse, a power button */
		close(fd);
		return;
	}
	in->dev[i].fd = fd;
	in->dev[i].patience = GRAB_POLLS;
}

static void dev_poll(struct input *in, uint32_t i, void (*act)(void *ctx, enum act a), void *ctx)
{
	const bool grabbed = in->dev[i].grabbed;
	const int fd = in->dev[i].fd;
	struct event e[32];
	struct key_bits k;
	ssize_t n;

	while ((n = read(fd, e, sizeof(e))) > 0) {
		for (size_t j = 0; j < (size_t)n / sizeof(e[0]); j++) {
			bool repeat;
			enum act a;

			/* Until it is ours, the console has these, and we from there. */
			if (!grabbed || e[j].type != EV_KEY)
				continue;
			if (e[j].code == KEY_LEFTCTRL || e[j].code == KEY_RIGHTCTRL)
				in->dev[i].ctrl = e[j].value;
			if (!e[j].value)
				continue;
			a = from_key(e[j].code, &repeat);
			if (e[j].code == KEY_C && in->dev[i].ctrl)
				a = ACT_QUIT;
			if (a != ACT_NONE && (e[j].value == 1 || repeat))
				act(ctx, a);
		}
	}
	if (n == 0 || (errno != EAGAIN && errno != EINTR)) {	/* unplugged */
		dev_close(in, i);
		return;
	}
	if (!grabbed && !held(fd, &k)) {
		if (!ioctl(fd, (int)EVIOCGRAB, 1))
			in->dev[i].grabbed = true;
	}
}

/* ============================================================== terminal */

static struct termios tty_before;
static volatile bool tty_changed;

void input_restore_tty(void)
{
	if (tty_changed) {
		while (tcsetattr(STDIN_FILENO, TCSANOW, &tty_before) < 0 && errno == EINTR)
			;
	}
	tty_changed = false;
}

static void tty_open(struct input *in)
{
	struct termios t;
	struct stat st;

	in->tty = -1;
	if (!isatty(STDIN_FILENO)) {
		/* `ssh host rt93-player` without -t, or a script; but not a file, or /dev/null. */
		if (!fstat(STDIN_FILENO, &st) && (S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode)))
			in->tty = STDIN_FILENO;
		return;
	}
	/* In the background the terminal is another's, and touching it would stop us. */
	if (tcgetpgrp(STDIN_FILENO) != getpgrp() || tcgetattr(STDIN_FILENO, &tty_before))
		return;
	t = tty_before;
	t.c_lflag &= ~(tcflag_t)(ICANON | ECHO);	/* Ctrl-C stays a signal */
	t.c_iflag &= ~(tcflag_t)IXON;
	t.c_cc[VMIN] = 0;
	t.c_cc[VTIME] = 0;
	t.c_cc[VSUSP] = _POSIX_VDISABLE;	/* stopped, we would keep the monitor */
	tty_changed = true;
	if (tcsetattr(STDIN_FILENO, TCSANOW, &t)) {
		tty_changed = false;
		return;
	}
	in->tty = STDIN_FILENO;
}

static enum act from_char(char c)
{
	switch (c) {
	case '\r': case '\n':	return ACT_PLAY;
	case ' ':		return ACT_PAUSE;
	case 'k':		return ACT_UP;
	case 'j':		return ACT_DOWN;
	case '[': case 'p':	return ACT_PREV;
	case ']': case 'n':	return ACT_NEXT;
	case '+': case '=':	return ACT_VOL_UP;
	case '-': case '_':	return ACT_VOL_DOWN;
	case ',': case '<':	return ACT_BACK;
	case '.': case '>':	return ACT_FORWARD;
	case 'l': case 'L':	return ACT_LOOP;
	case 'm': case 'M':	return ACT_MUTE;
	case 's': case 'S':	return ACT_SOLO;
	case 'q': case 'Q': case 3: return ACT_QUIT;
	default:
		return c >= '1' && c <= '9' ? (enum act)(ACT_MUTE_1 + (c - '1')) : ACT_NONE;
	}
}

/* What follows ESC, "[" or "O" and a last byte from '@' to '~'. */
static enum act from_sequence(const char *s, uint32_t n)
{
	switch (s[n - 1]) {
	case 'A':	return ACT_UP;
	case 'B':	return ACT_DOWN;
	case 'C':	return ACT_TRACK_RIGHT;
	case 'D':	return ACT_TRACK_LEFT;
	case 'H':	return ACT_HOME;
	case 'F':	return ACT_END;
	case '~':
		switch (s[1]) {
		case '1': case '7': return ACT_HOME;
		case '4': case '8': return ACT_END;
		case '5':	return ACT_PAGE_UP;
		case '6':	return ACT_PAGE_DOWN;
		default:	return ACT_NONE;
		}
	default:	return ACT_NONE;
	}
}

static enum act tty_byte(struct input *in, char c)
{
	if (!in->esc_len) {
		if (c != 27)
			return from_char(c);
		in->esc_len = 1;	/* esc[] holds what comes after it */
		in->esc_age = 0;
		return ACT_NONE;
	}
	in->esc_age = 0;
	if (in->esc_len == 1 && c != '[' && c != 'O') {
		in->esc_len = 0;	/* Alt and a key */
		return ACT_NONE;
	}
	if (in->esc_len > 1 && c >= '@' && c <= '~') {
		uint32_t n = in->esc_len;

		in->esc_len = 0;
		if (n - 1 >= sizeof(in->esc))
			return ACT_NONE;
		in->esc[n - 1] = c;
		return from_sequence(in->esc, n);
	}
	/* Too long is followed to its end and then forgotten. */
	if (in->esc_len - 1 < sizeof(in->esc))
		in->esc[in->esc_len++ - 1] = c;
	return ACT_NONE;
}

static void tty_poll(struct input *in, void (*act)(void *ctx, enum act a), void *ctx)
{
	struct pollfd p = { .fd = in->tty, .events = POLLIN };
	char buf[64];

	while (poll(&p, 1, 0) > 0) {
		ssize_t n = read(in->tty, buf, sizeof(buf));

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {	/* the end; the music goes on */
			in->tty = -1;
			return;
		}
		for (ssize_t i = 0; i < n; i++) {
			enum act a = tty_byte(in, buf[i]);

			if (a != ACT_NONE)
				act(ctx, a);
		}
	}
	if (in->esc_len == 1 && ++in->esc_age > ESC_POLLS) {
		in->esc_len = 0;
		act(ctx, ACT_QUIT);
	}
}

/* =================================================================== both */

void input_open(struct input *in, bool evdev)
{
	*in = (struct input){ .evdev = evdev };
	for (uint32_t i = 0; i < INPUT_DEVICES; i++)
		in->dev[i].fd = -1;
	tty_open(in);
	for (uint32_t i = 0; evdev && i < INPUT_DEVICES; i++)
		dev_scan(in);
}

void input_poll(struct input *in, void (*act)(void *ctx, enum act a), void *ctx)
{
	if (in->evdev) {
		dev_scan(in);
		for (uint32_t i = 0; i < INPUT_DEVICES; i++)
			if (in->dev[i].fd >= 0)
				dev_poll(in, i, act, ctx);
	}
	if (in->tty >= 0)
		tty_poll(in, act, ctx);
}

void input_close(struct input *in)
{
	struct key_bits k;
	int patience = 100;

	/* Or the console types the rest of the q that ended us. */
	for (uint32_t i = 0; i < INPUT_DEVICES; i++) {
		if (in->dev[i].fd < 0)
			continue;
		while (in->dev[i].grabbed && patience-- > 0 && held(in->dev[i].fd, &k))
			nanosleep(&(struct timespec){ 0, 10000000 }, NULL);
		dev_close(in, i);
	}
	if (tty_changed)
		tcflush(STDIN_FILENO, TCIFLUSH);
	input_restore_tty();
	in->tty = -1;
}
