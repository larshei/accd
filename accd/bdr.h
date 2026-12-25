/*
 * bdr.h -- the outputs the platform's agent reads from a game server:
 * the events file, the positions over UDP and the commands file.
 *
 * The same files, lines and datagrams the acc_hook DLL produced inside
 * accServer.exe (bumpdraftracing libs/acc_hook/src/version.c), driven by
 * the same environment:
 *
 *   ACC_HOOK_EVENTS         the events file (default acc_events.log in
 *                           the working directory), written when any of
 *                           ACC_HOOK_EVENTS, ACC_HOOK_COMMANDS and
 *                           ACC_HOOK_POSITIONS is set
 *   ACC_HOOK_COMMANDS       a file of `say` lines, read as appended
 *   ACC_HOOK_POSITIONS      a UDP port on 127.0.0.1 for the positions
 *   ACC_HOOK_POSITIONS_KEY  32 hex characters leading every datagram
 *   ACC_HOOK_NUMBERS        `#<race number> ` before a driver's name in
 *                           the chat lines they send
 *   ACC_HOOK_HIDE_COMMANDS  a driver's `!` line to their own connection
 *                           only
 *
 * Each events line is `<unix ms> <what> ...`, written once and whole
 * with one write(2).  Nothing here waits on the agent: the files are
 * plain files, the UDP socket never blocks and loses what it cannot
 * send.
 */

#ifndef ACCD_BDR_H
#define ACCD_BDR_H

#include <stddef.h>
#include <stdint.h>

#include "state.h"

/* Read the environment, open the events file and the UDP socket.
 * Before the sandbox: see bdr_commands_path. */
void	bdr_init(void);

/* The commands file to keep readable under the sandbox, or NULL. */
const char *
	bdr_commands_path(void);

/* From the main loop after each tick: the commands file every 250 ms
 * and the positions batch once it is 100 ms old. */
void	bdr_tick(struct Server *s);

/* Every TCP message the server sends (body from its id byte on): its
 * chat lines (0x2b) to the events, each once. */
void	bdr_sent(const unsigned char *body, size_t len);

/* Events at their source, wire car ids. */
void	bdr_contact(uint16_t car, uint16_t other, uint8_t quality);
void	bdr_damage(uint16_t car, const uint8_t zones[5]);
void	bdr_state(uint16_t car, const unsigned char sys[4]);
void	bdr_pit(uint16_t car, uint8_t where);
void	bdr_off(uint16_t car, uint8_t back, uint32_t client_ms);
/* After a live 0x36: each car's penalty tail, when it changed. */
void	bdr_penalties(const struct Server *s);

/* A client's 0x1e as it came. */
void	bdr_position(const unsigned char *msg, size_t len);
/* A pong (0x16) answering the keepalive last sent to conn_id, whose
 * car is car: rtt in ms and the game's clock, as message 0xf0. */
void	bdr_ping(uint16_t conn_id, uint16_t car, uint32_t server_ms,
	    uint32_t rtt, uint32_t client_ms);

/* ACC_HOOK_NUMBERS: the driver's sender, numbered in place. */
void	bdr_number_sender(const struct Server *s, const struct Conn *c,
	    char *sender, size_t size);
/* ACC_HOOK_HIDE_COMMANDS: 1 if this driver's line goes to them alone. */
int	bdr_hides(const char *text);

/*
 * Pure helpers, for the unit test.
 */

/* Room for `<kind> <sender> <text>`: two strings of 255 characters of
 * up to 4 UTF-8 bytes each, as hex. */
#define BDR_CHAT_LINE	(4 + 2 * (2 + 255 * 8) + 8)

/* A chat message (0x2b) as `<kind> <hex sender or -> <hex text or ->`
 * into out (BDR_CHAT_LINE bytes): 1, or 0 if it is no whole chat line. */
int	bdr_chat_line(const unsigned char *body, size_t len, char *out);

struct bdr_say {
	int		 car;		/* wire car id, -1 for every driver */
	uint8_t		 kind;
	const char	*sender;	/* "" for none */
	const char	*text;
};

/* `say <car or *> <kind> <sender or -> <text>`, cut up in place:
 * 0, or -1 if the line is not one. */
int	bdr_say_parse(char *line, struct bdr_say *say);

/* `#<number> ` and sender, at most 32 code points, trailing spaces
 * dropped, into out: 0, or -1 if it does not fit. */
int	bdr_numbered(const char *sender, int number, char *out, size_t size);

/* 32 hex characters into 16 bytes: 16, else 0. */
size_t	bdr_key(const char *hex, unsigned char key[16]);

#endif /* ACCD_BDR_H */
