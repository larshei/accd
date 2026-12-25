/*
 * The agent's outputs (bdr.c), as the acc_hook DLL wrote them: the
 * events lines and their hex chat, the commands file's `say` lines
 * (with garbage thrown at the parser), car numbers and hidden `!`
 * commands in the chat, and the positions datagrams.
 */

#define _POSIX_C_SOURCE 200809L

#include <sys/socket.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "bdr.h"
#include "handlers.h"
#include "io.h"
#include "prim.h"
#include "state.h"

/* Defined in main.c, which the unit tests do not link. */
volatile sig_atomic_t g_stop;

static int failed;

static void
expect(int cond, const char *what)
{
	if (!cond) {
		fprintf(stderr, "FAIL: %s\n", what);
		failed = 1;
	}
}

static void
pause_ms(long ms)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (ms % 1000) * 1000000L;
	nanosleep(&ts, NULL);
}

/* A 0x2b as the server builds it. */
static size_t
chat_msg(unsigned char *out, const char *sender, const char *text,
    uint8_t kind)
{
	struct ByteBuf bb;
	size_t n;

	bb_init(&bb);
	(void)wr_u8(&bb, 0x2b);
	(void)wr_str_a(&bb, sender);
	(void)wr_str_a(&bb, text);
	(void)wr_i32(&bb, 77);
	(void)wr_u8(&bb, kind);
	n = bb.wpos;
	memcpy(out, bb.data, n);
	bb_free(&bb);
	return n;
}

static void
chat_lines(void)
{
	unsigned char m[2048];
	char line[BDR_CHAT_LINE];
	size_t n;

	n = chat_msg(m, "Егор", "цфв", 0);
	expect(bdr_chat_line(m, n, line) &&
	    strcmp(line, "0 d095d0b3d0bed180 d186d184d0b2") == 0,
	    "chat line in hex UTF-8");
	n = chat_msg(m, "", "hi", 4);
	expect(bdr_chat_line(m, n, line) && strcmp(line, "4 - 6869") == 0,
	    "chat line without a sender");
	n = chat_msg(m, "A", "", 255);
	expect(bdr_chat_line(m, n, line) && strcmp(line, "255 41 -") == 0,
	    "chat line without text, kind 255");
	n = chat_msg(m, "A", "b", 0);
	expect(!bdr_chat_line(m, n - 1, line), "chat line cut short");
	m[n] = 0;
	expect(!bdr_chat_line(m, n + 1, line), "chat line too long");
	m[0] = 0x2a;
	expect(!bdr_chat_line(m, n, line), "not a chat line");
	m[0] = 0x2b;
	m[1] = 200;
	expect(!bdr_chat_line(m, n, line), "sender count past the end");
}

static int
say(const char *in, struct bdr_say *s)
{
	static char buf[4096];

	snprintf(buf, sizeof(buf), "%s", in);
	return bdr_say_parse(buf, s);
}

static void
say_lines(void)
{
	struct bdr_say s;
	char longer[200];
	int i, k;

	expect(say("say 1001 0 BDR hello there", &s) == 0 && s.car == 1001 &&
	    s.kind == 0 && strcmp(s.sender, "BDR") == 0 &&
	    strcmp(s.text, "hello there") == 0, "say to a car");
	expect(say("say * 4 - hi", &s) == 0 && s.car == -1 && s.kind == 4 &&
	    s.sender[0] == '\0' && strcmp(s.text, "hi") == 0,
	    "say to everyone without a sender");
	expect(say("say 7 0 Bump\xc2\xa0" "Draft  two  spaces", &s) == 0 &&
	    strcmp(s.sender, "Bump\xc2\xa0" "Draft") == 0 &&
	    strcmp(s.text, "two  spaces") == 0,
	    "no-break space in the sender, spaces in the text");
	expect(say("say 1001 256 - x", &s) < 0, "kind past 255");
	expect(say("say 65536 0 - x", &s) < 0, "car past 65535");
	expect(say("say -1 0 - x", &s) < 0, "negative car");
	expect(say("say 1001 0 -", &s) < 0, "no text");
	expect(say("say 1001 0 -    ", &s) < 0, "only spaces for text");
	expect(say("say", &s) < 0, "say alone");
	expect(say("", &s) < 0, "empty line");
	expect(say("tell 1001 0 - x", &s) < 0, "not say");
	expect(say("say 10x1 0 - x", &s) < 0, "car not a number");
	memset(longer, 'A', 64);
	longer[64] = '\0';
	snprintf(longer + 64, sizeof(longer) - 64, " x");
	{
		char line[300];

		snprintf(line, sizeof(line), "say 1 0 %s", longer);
		expect(say(line, &s) < 0, "sender past 63 bytes");
	}

	/* Garbage: never a crash, whatever comes back. */
	srand(7);
	for (i = 0; i < 200000; i++) {
		char line[64];
		int n = rand() % 63;

		for (k = 0; k < n; k++) {
			static const char pick[] = "say 0123456789*- \t\xc2\xa0x";

			line[k] = rand() % 4 ? pick[rand() %
			    (int)(sizeof(pick) - 1)] : (char)(rand() % 255 + 1);
		}
		line[n] = '\0';
		if (say(line, &s) == 0)
			expect(s.text[0] != '\0' && s.car >= -1 &&
			    s.car <= 65535, "parsed garbage is sane");
	}
}

static void
numbers(void)
{
	char out[160];

	expect(bdr_numbered("ADAM KING", 234, out, sizeof(out)) == 0 &&
	    strcmp(out, "#234 ADAM KING") == 0, "numbered sender");
	expect(bdr_numbered("MAX ", 7, out, sizeof(out)) == 0 &&
	    strcmp(out, "#7 MAX") == 0, "trailing space dropped");
	expect(bdr_numbered("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789", 12, out,
	    sizeof(out)) == 0 &&
	    strcmp(out, "#12 ABCDEFGHIJKLMNOPQRSTUVWXYZ01") == 0,
	    "cut at 32 code points");
	expect(bdr_numbered("ÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖ", 1, out,
	    sizeof(out)) == 0 &&
	    strcmp(out, "#1 ÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖÖ") == 0,
	    "code points, not bytes");
	expect(bdr_numbered("ADAM", 1, out, 4) < 0, "no room");
}

static void
keys(void)
{
	unsigned char k[16];

	expect(bdr_key("000102030405060708090a0b0c0d0eFF", k) == 16 &&
	    k[1] == 1 && k[15] == 0xff, "key from hex");
	expect(bdr_key("00010203", k) == 0, "short key");
	expect(bdr_key("000102030405060708090a0b0c0d0eFg", k) == 0,
	    "key not hex");
	expect(bdr_key(NULL, k) == 0, "no key");
}

static char events[256], commands[256];

static char *
slurp(const char *path)
{
	static char buf[65536];
	ssize_t n;
	int fd = open(path, O_RDONLY);

	buf[0] = '\0';
	if (fd < 0)
		return buf;
	n = read(fd, buf, sizeof(buf) - 1);
	buf[n > 0 ? n : 0] = '\0';
	close(fd);
	return buf;
}

static int
count(const char *hay, const char *needle)
{
	int n = 0;

	while ((hay = strstr(hay, needle)) != NULL) {
		n++;
		hay++;
	}
	return n;
}

/* Every 0x2b frame waiting on fd, counted. */
static int
frames(int fd, const char *want_hex_text)
{
	unsigned char buf[8192];
	char line[BDR_CHAT_LINE];
	ssize_t n = read(fd, buf, sizeof(buf));
	size_t at = 0;
	int found = 0;

	while (n > 0 && at + 2 <= (size_t)n) {
		size_t len = buf[at] | buf[at + 1] << 8;

		if (at + 2 + len > (size_t)n)
			break;
		if (bdr_chat_line(buf + at + 2, len, line) &&
		    strstr(line, want_hex_text) != NULL)
			found++;
		at += 2 + len;
	}
	return found;
}

static void
append_line(const char *path, const char *line)
{
	FILE *f = fopen(path, "a");

	if (f == NULL)
		return;
	fputs(line, f);
	fclose(f);
}

static void
outputs(void)
{
	struct Server *s;
	struct Conn *a, *b;
	struct sockaddr_in peer, to;
	socklen_t tolen = sizeof(to);
	unsigned char m[2048], body[64], dgram[4096];
	int sv[2], sw[2], u;
	ssize_t got;
	char *ev, port[16];
	uint8_t zones[5] = { 1, 2, 3, 4, 5 };
	size_t n;

	snprintf(events, sizeof(events), "/tmp/test_bdr_events.%d",
	    (int)getpid());
	snprintf(commands, sizeof(commands), "/tmp/test_bdr_commands.%d",
	    (int)getpid());
	unlink(events);
	unlink(commands);
	/* There before the server: not said. */
	append_line(commands, "say * 0 - stale\n");

	u = socket(AF_INET, SOCK_DGRAM, 0);
	memset(&to, 0, sizeof(to));
	to.sin_family = AF_INET;
	to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (u < 0 || bind(u, (struct sockaddr *)&to, sizeof(to)) < 0 ||
	    getsockname(u, (struct sockaddr *)&to, &tolen) < 0) {
		perror("udp");
		exit(1);
	}
	(void)fcntl(u, F_SETFL, O_NONBLOCK);
	snprintf(port, sizeof(port), "%u", (unsigned)ntohs(to.sin_port));

	setenv("ACC_HOOK_EVENTS", events, 1);
	setenv("ACC_HOOK_COMMANDS", commands, 1);
	setenv("ACC_HOOK_POSITIONS", port, 1);
	setenv("ACC_HOOK_POSITIONS_KEY", "000102030405060708090a0b0c0d0e0f",
	    1);
	setenv("ACC_HOOK_NUMBERS", "1", 1);
	setenv("ACC_HOOK_HIDE_COMMANDS", "1", 1);
	bdr_init();
	expect(bdr_commands_path() != NULL &&
	    strcmp(bdr_commands_path(), commands) == 0, "commands path");

	if ((s = calloc(1, sizeof(*s))) == NULL)
		exit(1);
	server_init(s);
	s->max_connections = 8;
	memset(&peer, 0, sizeof(peer));
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0 ||
	    socketpair(AF_UNIX, SOCK_STREAM, 0, sw) < 0)
		exit(1);
	(void)fcntl(sv[1], F_SETFL, O_NONBLOCK);
	(void)fcntl(sw[1], F_SETFL, O_NONBLOCK);
	a = conn_new(s, sv[0], &peer);
	b = conn_new(s, sw[0], &peer);
	if (a == NULL || b == NULL)
		exit(1);
	a->state = b->state = CONN_AUTH;
	a->car_id = 0;
	b->car_id = 1;
	s->cars[0].used = s->cars[1].used = 1;
	s->cars[0].car_id = 1001;
	s->cars[1].car_id = 1002;
	s->cars[0].race_number = 234;
	s->cars[0].driver_count = 1;
	snprintf(s->cars[0].drivers[0].first_name,
	    sizeof(s->cars[0].drivers[0].first_name), "Adam");
	snprintf(s->cars[0].drivers[0].last_name,
	    sizeof(s->cars[0].drivers[0].last_name), "King");

	/* Contacts, damage, pit, state, off: each change once. */
	bdr_contact(1001, 0xFFFF, 5);
	bdr_contact(1001, 0xFFFF, 5);
	bdr_contact(1001, 1002, 12);
	bdr_damage(1001, zones);
	bdr_damage(1001, zones);
	bdr_pit(1001, 2);
	bdr_pit(1001, 2);
	bdr_pit(1001, 1);
	bdr_state(1001, (const unsigned char *)"\x01\x02\x03\x04");
	bdr_state(1001, (const unsigned char *)"\x01\x02\x03\x04");
	bdr_off(1001, 0, 412233);
	bdr_off(1001, 0, 412233);

	/* The same chat line to every driver: once. */
	n = chat_msg(m, "", "hi", 4);
	bdr_sent(m, n);
	bdr_sent(m, n);

	/* A driver's line: numbered, to both; a `!` one to its sender. */
	{
		struct ByteBuf bb;

		bb_init(&bb);
		(void)wr_u8(&bb, 0x2a);
		(void)wr_str_a(&bb, "!help");
		(void)wr_i32(&bb, 0);
		(void)h_chat(s, a, bb.data, bb.wpos);
		bb_free(&bb);
		expect(frames(sv[1], "2168656c70") == 1,
		    "! command back to its sender");
		expect(frames(sw[1], "2168656c70") == 0,
		    "! command kept from the others");
		bb_init(&bb);
		(void)wr_u8(&bb, 0x2a);
		(void)wr_str_a(&bb, "hello");
		(void)wr_i32(&bb, 0);
		(void)h_chat(s, a, bb.data, bb.wpos);
		bb_free(&bb);
		expect(frames(sw[1], "68656c6c6f") == 1,
		    "driver line to the others");
		(void)frames(sv[1], "");
	}

	/* say lines appended after start, one partial. */
	append_line(commands, "say 1002 0 BDR to two\n");
	append_line(commands, "garbage line\nsay * 4 - every");
	bdr_tick(s);
	expect(frames(sw[1], "746f2074776f") == 1, "say to car 1002");
	expect(frames(sv[1], "746f2074776f") == 0, "say to 1002 not to 1001");
	/* The partial line goes on: "every" + "one". */
	append_line(commands, "one\r\n");
	pause_ms(300);
	bdr_tick(s);
	expect(frames(sv[1], "65766572796f6e65") == 1, "say * to 1001");
	expect(frames(sw[1], "65766572796f6e65") == 1, "say * to 1002");
	/* Truncated and written anew: read from its start. */
	if (truncate(commands, 0) < 0)
		perror("truncate");
	append_line(commands, "say 1001 0 - x\n");
	pause_ms(300);
	bdr_tick(s);
	expect(frames(sv[1], " 78") == 1, "say after truncation");

	/* Positions and the 0xf0 ping, keyed, in one datagram. */
	memset(body, 0, sizeof(body));
	body[0] = 0x1e;
	body[3] = 0xe9;
	body[4] = 0x03;
	bdr_position(body, 61);
	bdr_position(body, 10);		/* too short: left out */
	bdr_ping(a->conn_id, 1001, 5000, 38, 37);
	bdr_ping(a->conn_id, 1001, 5000, 38, 37);	/* same answer */
	bdr_ping(a->conn_id, 1001, 6000, 9000, 37);	/* too slow */
	pause_ms(150);
	bdr_tick(s);
	got = recv(u, dgram, sizeof(dgram), 0);
	expect(got == 16 + 10 + 61 + 10 + 9, "datagram size");
	if (got == 16 + 10 + 61 + 10 + 9) {
		expect(dgram[0] == 0 && dgram[15] == 0x0f, "datagram key");
		expect(dgram[16 + 8] == 61 && dgram[16 + 9] == 0 &&
		    dgram[16 + 10] == 0x1e, "position entry");
		expect(memcmp(dgram + 16 + 71 + 10,
		    "\xf0\xe9\x03\x26\x00\x25\x00\x00\x00", 9) == 0,
		    "ping entry");
	}

	ev = slurp(events);
	expect(count(ev, " loaded accd numbers hide\n") == 1, "loaded line");
	expect(count(ev, " contact 1001 -1 5\n") == 1, "contact with a wall");
	expect(count(ev, " contact 1001 1002 12\n") == 1, "contact of two");
	expect(count(ev, " damage 1001 1 2 3 4 5\n") == 1, "damage once");
	expect(count(ev, " pit 1001 2\n") == 1 && count(ev, " pit 1001 1\n")
	    == 1, "pit changes");
	expect(count(ev, " state 1001 1 2 3 4\n") == 1, "state once");
	expect(count(ev, " off 1001 0 412233\n") == 2, "every off");
	expect(count(ev, " chat 4 - 6869\n") == 1, "server line once");
	/* "#234 ADAM KING" */
	expect(count(ev, " chat 0 23323334204144414d204b494e47 2168656c70\n")
	    == 1, "hidden command in the events, numbered");
	expect(count(ev, " chat 0 23323334204144414d204b494e47 68656c6c6f\n")
	    == 1, "driver line once");
	expect(count(ev, " chat 0 424452 746f2074776f\n") == 1,
	    "said line in the events");
	expect(count(ev, " chat 4 - 65766572796f6e65\n") == 1,
	    "said to everyone, once");
	expect(count(ev, "7374616c65") == 0, "stale say left out");

	server_free(s);
	free(s);
	close(sv[1]);
	close(sw[1]);
	close(u);
	unlink(events);
	unlink(commands);
}

int
main(void)
{
	chat_lines();
	say_lines();
	numbers();
	keys();
	outputs();
	if (failed)
		return 1;
	printf("PASS: agent events, commands and positions\n");
	return 0;
}
