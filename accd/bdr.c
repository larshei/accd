/*
 * bdr.c -- the agent's events file, positions and commands file.
 * See bdr.h.
 */

#define _POSIX_C_SOURCE 200809L

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "bcast.h"
#include "bdr.h"
#include "io.h"
#include "log.h"
#include "msg.h"
#include "penalty.h"
#include "prim.h"

#ifndef PATH_MAX
#define PATH_MAX	1024
#endif

/* The hook's own: the same contact from both sides comes within ms. */
#define CONTACT_REPEAT_MS	250
#define CONTACT_RECENT		64
/* The same chat line to several connections: once within this. */
#define CHAT_REPEAT_MS		1000
#define CHAT_RECENT		16
#define COMMANDS_EVERY_MS	250
/* A commands line: 255 characters of up to 4 bytes, sender, head. */
#define COMMAND_LINE		2048
#define COMMANDS_CHUNK		65536
#define POSITION_MIN		61
#define POSITION_MAX		256
#define BATCH_MS		100
#define BATCH_BYTES		32768
#define PING_MESSAGE		9
#define PING_MAX_MS		5000
#define PING_SLOTS		256
#define NUMBERED_MAX		32

static struct {
	int		 fd;		/* events file */
	int		 numbers;
	int		 hide;

	char		 commands[PATH_MAX];
	off_t		 commands_read;
	int		 commands_skip;	/* inside a line too long */
	uint64_t	 commands_at;

	int		 udp;
	struct sockaddr_in
			 udp_to;
	unsigned char	 key[16];
	size_t		 key_len;
	unsigned char	 batch[BATCH_BYTES];
	size_t		 batch_used;
	uint64_t	 batch_since;
} bdr = { .fd = -1, .udp = -1 };

static struct {
	uint16_t	 car, other;
	uint64_t	 at;
} contacts[CONTACT_RECENT];
static unsigned		 contact_next;

static struct {
	uint32_t	 hash;
	uint64_t	 at;
} chats[CHAT_RECENT];
static unsigned		 chat_next;

/* Last told of each car, by wire id, as the hook kept them. */
static uint8_t		 damage_of[65536][5];
static uint8_t		 penalty_of[65536][2];
static uint8_t		 state_of[65536][4];
static uint8_t		 where_of[65536];	/* one more than told */

/* The keepalive each connection last answered. */
static struct {
	uint16_t	 conn;
	uint32_t	 server_ms;
	uint8_t		 used;
} pings[PING_SLOTS];

static uint64_t
unix_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	return (uint64_t)ts.tv_sec * 1000ull +
	    (uint64_t)ts.tv_nsec / 1000000ull;
}

static int
env_set(const char *name)
{
	const char *v = getenv(name);

	return v != NULL && v[0] != '\0';
}

/* One events line, the time before it, in one write. */
static void
event(const char *fmt, ...)
{
	char line[BDR_CHAT_LINE + 64];
	va_list ap;
	int n, m;

	if (bdr.fd < 0)
		return;
	n = snprintf(line, sizeof(line), "%llu ",
	    (unsigned long long)unix_ms());
	if (n < 0 || (size_t)n >= sizeof(line))
		return;
	va_start(ap, fmt);
	m = vsnprintf(line + n, sizeof(line) - (size_t)n - 1, fmt, ap);
	va_end(ap);
	if (m < 0 || (size_t)(n + m) >= sizeof(line) - 1)
		return;
	n += m;
	line[n++] = '\n';
	/* A full disk loses the line; the server goes on. */
	if (write(bdr.fd, line, (size_t)n) < 0)
		return;
}

size_t
bdr_key(const char *hex, unsigned char key[16])
{
	int i, hi, lo;

	if (hex == NULL || strlen(hex) != 32)
		return 0;
	for (i = 0; i < 16; i++) {
		hi = hex[2 * i];
		lo = hex[2 * i + 1];
		hi = hi >= '0' && hi <= '9' ? hi - '0' :
		    hi >= 'a' && hi <= 'f' ? hi - 'a' + 10 :
		    hi >= 'A' && hi <= 'F' ? hi - 'A' + 10 : -1;
		lo = lo >= '0' && lo <= '9' ? lo - '0' :
		    lo >= 'a' && lo <= 'f' ? lo - 'a' + 10 :
		    lo >= 'A' && lo <= 'F' ? lo - 'A' + 10 : -1;
		if (hi < 0 || lo < 0)
			return 0;
		key[i] = (unsigned char)(hi << 4 | lo);
	}
	return 16;
}

void
bdr_init(void)
{
	const char *events, *commands, *port;
	long p = 0;
	struct stat st;
	int fd;

	bdr.numbers = env_set("ACC_HOOK_NUMBERS");
	bdr.hide = env_set("ACC_HOOK_HIDE_COMMANDS");

	commands = getenv("ACC_HOOK_COMMANDS");
	if (commands != NULL && commands[0] != '\0' &&
	    strlen(commands) < sizeof(bdr.commands)) {
		snprintf(bdr.commands, sizeof(bdr.commands), "%s", commands);
		/* What is there already was for a server before this one. */
		fd = open(bdr.commands, O_RDONLY | O_NONBLOCK);
		if (fd >= 0) {
			if (fstat(fd, &st) == 0)
				bdr.commands_read = st.st_size;
			close(fd);
		}
	}

	port = getenv("ACC_HOOK_POSITIONS");
	if (port != NULL && port[0] != '\0') {
		char *end;

		p = strtol(port, &end, 10);
		if (*end != '\0' || p < 1 || p > 65535)
			p = 0;
	}
	if (p > 0) {
		bdr.udp = socket(AF_INET, SOCK_DGRAM, 0);
		if (bdr.udp >= 0) {
			int fl = fcntl(bdr.udp, F_GETFL);

			if (fl >= 0)
				(void)fcntl(bdr.udp, F_SETFL, fl | O_NONBLOCK);
			(void)fcntl(bdr.udp, F_SETFD, FD_CLOEXEC);
			memset(&bdr.udp_to, 0, sizeof(bdr.udp_to));
			bdr.udp_to.sin_family = AF_INET;
			bdr.udp_to.sin_port = htons((uint16_t)p);
			bdr.udp_to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		} else
			log_warn("bdr: positions socket: %s", strerror(errno));
		bdr.key_len = bdr_key(getenv("ACC_HOOK_POSITIONS_KEY"),
		    bdr.key);
	}

	events = getenv("ACC_HOOK_EVENTS");
	if (env_set("ACC_HOOK_EVENTS") || bdr.commands[0] != '\0' ||
	    p > 0) {
		const char *path = events != NULL && events[0] != '\0' ?
		    events : "acc_events.log";

		bdr.fd = open(path, O_WRONLY | O_APPEND | O_CREAT, 0644);
		if (bdr.fd < 0)
			log_warn("bdr: events %s: %s", path, strerror(errno));
		else
			(void)fcntl(bdr.fd, F_SETFD, FD_CLOEXEC);
	}
	if (bdr.fd >= 0)
		event("loaded accd%s%s", bdr.numbers ? " numbers" : "",
		    bdr.hide ? " hide" : "");
	if (bdr.fd >= 0 || bdr.udp >= 0)
		log_info("bdr: events %s, commands %s, positions to port "
		    "%ld%s%s%s",
		    bdr.fd >= 0 ? "on" : "off",
		    bdr.commands[0] != '\0' ? bdr.commands : "off",
		    p, bdr.key_len ? " keyed" : "",
		    bdr.numbers ? ", numbers" : "",
		    bdr.hide ? ", hide commands" : "");
}

const char *
bdr_commands_path(void)
{
	return bdr.commands[0] != '\0' ? bdr.commands : NULL;
}

/* ----- chat lines ------------------------------------------------ */

static uint32_t
get_u32(const unsigned char *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
	    (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static size_t
utf8_put(uint32_t c, unsigned char *out)
{
	if (c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF))
		c = 0xFFFD;
	if (c < 0x80) {
		out[0] = (unsigned char)c;
		return 1;
	}
	if (c < 0x800) {
		out[0] = (unsigned char)(0xC0 | (c >> 6));
		out[1] = (unsigned char)(0x80 | (c & 0x3F));
		return 2;
	}
	if (c < 0x10000) {
		out[0] = (unsigned char)(0xE0 | (c >> 12));
		out[1] = (unsigned char)(0x80 | ((c >> 6) & 0x3F));
		out[2] = (unsigned char)(0x80 | (c & 0x3F));
		return 3;
	}
	out[0] = (unsigned char)(0xF0 | (c >> 18));
	out[1] = (unsigned char)(0x80 | ((c >> 12) & 0x3F));
	out[2] = (unsigned char)(0x80 | ((c >> 6) & 0x3F));
	out[3] = (unsigned char)(0x80 | (c & 0x3F));
	return 4;
}

/* The wire string at *at (u8 count, UTF-32LE) as hex UTF-8, `-` if
 * empty: the chars written, *at past it, or -1 past len. */
static int
hex_string(const unsigned char *body, size_t len, size_t *at, char *out)
{
	static const char hex[] = "0123456789abcdef";
	const unsigned char *p;
	unsigned char bytes[4];
	size_t n, i, k, b;
	int written = 0;

	if (*at >= len)
		return -1;
	n = body[*at];
	if (*at + 1 + 4 * n > len)
		return -1;
	p = body + *at + 1;
	*at += 1 + 4 * n;
	if (n == 0) {
		out[0] = '-';
		return 1;
	}
	for (i = 0; i < n; i++) {
		k = utf8_put(get_u32(p + 4 * i), bytes);
		for (b = 0; b < k; b++) {
			out[written++] = hex[bytes[b] >> 4];
			out[written++] = hex[bytes[b] & 0xF];
		}
	}
	return written;
}

int
bdr_chat_line(const unsigned char *body, size_t len, char *out)
{
	char *p, head[5];
	size_t at = 1;
	int n, h;

	if (len < 1 || body[0] != SRV_CHAT_OR_STATE)
		return 0;
	/* The kind goes in front, at most "255 ", once known. */
	p = out + 4;
	if ((n = hex_string(body, len, &at, p)) < 0)
		return 0;
	p += n;
	*p++ = ' ';
	if ((n = hex_string(body, len, &at, p)) < 0)
		return 0;
	p += n;
	if (at + 5 != len)
		return 0;
	*p = '\0';
	h = snprintf(head, sizeof(head), "%u ", (unsigned)body[at + 4]);
	memmove(out + h, out + 4, (size_t)(p - (out + 4)) + 1);
	memcpy(out, head, (size_t)h);
	return 1;
}

void
bdr_sent(const unsigned char *body, size_t len)
{
	static char line[BDR_CHAT_LINE];
	uint32_t hash = 2166136261u;
	uint64_t now;
	size_t i;

	if (bdr.fd < 0 || len < 1 || body[0] != SRV_CHAT_OR_STATE)
		return;
	if (!bdr_chat_line(body, len, line))
		return;
	for (i = 0; i < len; i++)
		hash = (hash ^ body[i]) * 16777619u;
	now = mono_ms();
	for (i = 0; i < CHAT_RECENT; i++)
		if (chats[i].at != 0 && chats[i].hash == hash &&
		    now - chats[i].at < CHAT_REPEAT_MS)
			return;
	chats[chat_next].hash = hash;
	chats[chat_next].at = now ? now : 1;
	chat_next = (chat_next + 1) % CHAT_RECENT;
	event("chat %s", line);
}

/* ----- events at their source ------------------------------------ */

void
bdr_contact(uint16_t car, uint16_t other, uint8_t quality)
{
	uint64_t now;
	int i;

	if (bdr.fd < 0)
		return;
	now = mono_ms();
	for (i = 0; i < CONTACT_RECENT; i++)
		if (contacts[i].at != 0 && contacts[i].car == car &&
		    contacts[i].other == other &&
		    now - contacts[i].at < CONTACT_REPEAT_MS)
			return;
	contacts[contact_next].car = car;
	contacts[contact_next].other = other;
	contacts[contact_next].at = now ? now : 1;
	contact_next = (contact_next + 1) % CONTACT_RECENT;
	event("contact %u %d %u", (unsigned)car,
	    other == 0xFFFF ? -1 : (int)other, (unsigned)quality);
}

void
bdr_damage(uint16_t car, const uint8_t zones[5])
{
	if (bdr.fd < 0 || memcmp(damage_of[car], zones, 5) == 0)
		return;
	memcpy(damage_of[car], zones, 5);
	event("damage %u %u %u %u %u %u", (unsigned)car, zones[0],
	    zones[1], zones[2], zones[3], zones[4]);
}

void
bdr_state(uint16_t car, const unsigned char sys[4])
{
	if (bdr.fd < 0 || memcmp(state_of[car], sys, 4) == 0)
		return;
	memcpy(state_of[car], sys, 4);
	event("state %u %u %u %u %u", (unsigned)car, sys[0], sys[1],
	    sys[2], sys[3]);
}

void
bdr_pit(uint16_t car, uint8_t where)
{
	if (bdr.fd < 0 || where_of[car] == (uint8_t)(where + 1))
		return;
	where_of[car] = (uint8_t)(where + 1);
	event("pit %u %u", (unsigned)car, (unsigned)where);
}

void
bdr_off(uint16_t car, uint8_t back, uint32_t client_ms)
{
	if (bdr.fd < 0)
		return;
	event("off %u %u %lu", (unsigned)car, (unsigned)back,
	    (unsigned long)client_ms);
}

void
bdr_penalties(const struct Server *s)
{
	int i;

	if (bdr.fd < 0)
		return;
	for (i = 0; i < ACC_MAX_CARS; i++) {
		const struct CarEntry *car = &s->cars[i];
		uint8_t tail[2];
		int32_t value;

		if (!car_in_standings(car))
			continue;
		tail[0] = (uint8_t)penalty_shown(&car->race.pen, &value);
		tail[1] = (uint8_t)value;
		if (memcmp(penalty_of[car->car_id], tail, 2) == 0)
			continue;
		memcpy(penalty_of[car->car_id], tail, 2);
		event("penalty %u %u %u", (unsigned)car->car_id,
		    (unsigned)tail[0], (unsigned)tail[1]);
	}
}

/* ----- chat out -------------------------------------------------- */

int
bdr_numbered(const char *sender, int number, char *out, size_t size)
{
	char buf[NUMBERED_MAX * 4 + 16];
	size_t i, w;
	int n, points;

	n = snprintf(buf, sizeof(buf), "#%d ", number);
	if (n < 0 || (size_t)n >= sizeof(buf))
		return -1;
	w = (size_t)n;
	points = n;
	/* Whole code points, while there is room for one more. */
	for (i = 0; sender[i] != '\0' && points < NUMBERED_MAX; ) {
		size_t k = 1;

		while (sender[i + k] != '\0' &&
		    ((unsigned char)sender[i + k] & 0xC0) == 0x80)
			k++;
		if (w + k >= sizeof(buf))
			break;
		memcpy(buf + w, sender + i, k);
		w += k;
		i += k;
		points++;
	}
	while (w > 0 && buf[w - 1] == ' ')
		w--;
	if (w >= size)
		return -1;
	memcpy(out, buf, w);
	out[w] = '\0';
	return 0;
}

void
bdr_number_sender(const struct Server *s, const struct Conn *c,
    char *sender, size_t size)
{
	char out[NUMBERED_MAX * 4 + 16];

	if (!bdr.numbers || sender[0] == '#' || c->car_id < 0 ||
	    c->car_id >= ACC_MAX_CARS || !s->cars[c->car_id].used)
		return;
	if (bdr_numbered(sender, s->cars[c->car_id].race_number,
	    out, sizeof(out)) == 0 && strlen(out) < size)
		memcpy(sender, out, strlen(out) + 1);
}

int
bdr_hides(const char *text)
{
	if (!bdr.hide || text == NULL)
		return 0;
	while (*text == ' ')
		text++;
	return *text == '!';
}

/* ----- the commands file ----------------------------------------- */

static char *
word(char **p, size_t max)
{
	char *start;

	while (**p == ' ' || **p == '\t')
		(*p)++;
	start = *p;
	while (**p != '\0' && **p != ' ' && **p != '\t')
		(*p)++;
	if (*p == start || (size_t)(*p - start) > max)
		return NULL;
	if (**p != '\0')
		*(*p)++ = '\0';
	return start;
}

static int
number(const char *w, long max, long *out)
{
	char *end;
	long v;

	if (*w < '0' || *w > '9')
		return -1;
	errno = 0;
	v = strtol(w, &end, 10);
	if (errno != 0 || *end != '\0' || v > max)
		return -1;
	*out = v;
	return 0;
}

int
bdr_say_parse(char *line, struct bdr_say *say)
{
	char *p = line, *w, *target, *kind, *sender;
	long v;

	if ((w = word(&p, 3)) == NULL || strcmp(w, "say") != 0)
		return -1;
	if ((target = word(&p, 15)) == NULL ||
	    (kind = word(&p, 15)) == NULL ||
	    (sender = word(&p, 63)) == NULL)
		return -1;
	if (strcmp(target, "*") == 0)
		say->car = -1;
	else if (number(target, 65535, &v) == 0)
		say->car = (int)v;
	else
		return -1;
	if (number(kind, 255, &v) < 0)
		return -1;
	say->kind = (uint8_t)v;
	say->sender = strcmp(sender, "-") == 0 ? "" : sender;
	while (*p == ' ' || *p == '\t')
		p++;
	if (*p == '\0')
		return -1;
	say->text = p;
	return 0;
}

/* A `say` line: a server chat line to its car's connection, or to
 * every driver's. */
static void
command(struct Server *s, char *line)
{
	struct bdr_say say;
	struct ByteBuf out;
	int i;

	if (bdr_say_parse(line, &say) < 0) {
		log_warn("bdr: commands: not a say line");
		return;
	}
	bb_init(&out);
	/* A driver's line carries 0 for its clock, as the hook's did. */
	if (wr_u8(&out, SRV_CHAT_OR_STATE) == 0 &&
	    wr_str_a(&out, say.sender) == 0 &&
	    wr_str_a(&out, say.text) == 0 &&
	    wr_i32(&out, 0) == 0 &&
	    wr_u8(&out, say.kind) == 0) {
		for (i = 0; i < ACC_MAX_CARS; i++) {
			struct Conn *c = s->conns[i];

			if (c == NULL || c->state != CONN_AUTH ||
			    c->is_smpr || c->car_id < 0 ||
			    c->car_id >= ACC_MAX_CARS ||
			    !s->cars[c->car_id].used)
				continue;
			if (say.car >= 0 &&
			    s->cars[c->car_id].car_id != say.car)
				continue;
			(void)conn_send_framed(c, out.data, out.wpos);
		}
	}
	bb_free(&out);
}

static void
read_commands(struct Server *s)
{
	static char chunk[COMMANDS_CHUNK + 1];
	struct stat st;
	ssize_t got;
	size_t at, end;
	int fd;

	fd = open(bdr.commands, O_RDONLY | O_NONBLOCK);
	if (fd < 0)
		return;
	if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
		close(fd);
		return;
	}
	if (st.st_size < bdr.commands_read) {
		/* Truncated, or a new file: from its start. */
		bdr.commands_read = 0;
		bdr.commands_skip = 0;
	}
	while (st.st_size > bdr.commands_read) {
		got = pread(fd, chunk, COMMANDS_CHUNK, bdr.commands_read);
		if (got <= 0)
			break;
		at = 0;
		while (at < (size_t)got) {
			char *nl = memchr(chunk + at, '\n', (size_t)got - at);

			if (nl == NULL) {
				/* Not whole yet: next time, unless it can
				 * never fit; then it is left out. */
				if ((size_t)got - at >= COMMAND_LINE) {
					bdr.commands_skip = 1;
					at = (size_t)got;
				}
				break;
			}
			end = (size_t)(nl - chunk);
			*nl = '\0';
			if (end > at && chunk[end - 1] == '\r')
				chunk[end - 1] = '\0';
			if (bdr.commands_skip)
				bdr.commands_skip = 0;
			else if (end - at >= COMMAND_LINE)
				log_warn("bdr: commands: line too long");
			else
				command(s, chunk + at);
			at = end + 1;
		}
		bdr.commands_read += (off_t)at;
		if (at < (size_t)got || got < COMMANDS_CHUNK)
			break;
	}
	close(fd);
}

/* ----- positions ------------------------------------------------- */

static void
flush(void)
{
	if (bdr.batch_used > bdr.key_len)
		(void)sendto(bdr.udp, bdr.batch, bdr.batch_used, 0,
		    (const struct sockaddr *)&bdr.udp_to,
		    sizeof(bdr.udp_to));
	bdr.batch_used = 0;
}

static void
append(const unsigned char *msg, size_t len)
{
	uint64_t at = unix_ms(), now = mono_ms();
	int i;

	if (bdr.batch_used + 10 + len > BATCH_BYTES ||
	    (bdr.batch_used > bdr.key_len &&
	    now - bdr.batch_since >= BATCH_MS))
		flush();
	if (bdr.batch_used == 0) {
		bdr.batch_since = now;
		memcpy(bdr.batch, bdr.key, bdr.key_len);
		bdr.batch_used = bdr.key_len;
	}
	for (i = 0; i < 8; i++)
		bdr.batch[bdr.batch_used + i] = (unsigned char)(at >> (8 * i));
	bdr.batch[bdr.batch_used + 8] = (unsigned char)(len & 0xff);
	bdr.batch[bdr.batch_used + 9] = (unsigned char)(len >> 8);
	memcpy(bdr.batch + bdr.batch_used + 10, msg, len);
	bdr.batch_used += 10 + len;
}

void
bdr_position(const unsigned char *msg, size_t len)
{
	if (bdr.udp < 0 || len < POSITION_MIN || len > POSITION_MAX ||
	    msg[0] != ACP_CAR_UPDATE)
		return;
	append(msg, len);
}

void
bdr_ping(uint16_t conn_id, uint16_t car, uint32_t server_ms, uint32_t rtt,
    uint32_t client_ms)
{
	unsigned char m[PING_MESSAGE];
	unsigned slot = conn_id % PING_SLOTS;

	if (bdr.udp < 0 || (int32_t)rtt < 0 || rtt > PING_MAX_MS)
		return;
	/* Each keepalive's answer once. */
	if (pings[slot].used && pings[slot].conn == conn_id &&
	    pings[slot].server_ms == server_ms)
		return;
	pings[slot].used = 1;
	pings[slot].conn = conn_id;
	pings[slot].server_ms = server_ms;
	m[0] = 0xf0;
	m[1] = (unsigned char)(car & 0xff);
	m[2] = (unsigned char)(car >> 8);
	m[3] = (unsigned char)(rtt & 0xff);
	m[4] = (unsigned char)(rtt >> 8);
	m[5] = (unsigned char)(client_ms & 0xff);
	m[6] = (unsigned char)(client_ms >> 8);
	m[7] = (unsigned char)(client_ms >> 16);
	m[8] = (unsigned char)(client_ms >> 24);
	append(m, sizeof(m));
}

void
bdr_tick(struct Server *s)
{
	uint64_t now = mono_ms();

	if (bdr.udp >= 0 && bdr.batch_used > bdr.key_len &&
	    now - bdr.batch_since >= BATCH_MS)
		flush();
	if (bdr.commands[0] != '\0' &&
	    now - bdr.commands_at >= COMMANDS_EVERY_MS) {
		bdr.commands_at = now;
		read_commands(s);
	}
}
