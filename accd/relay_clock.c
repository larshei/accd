/*
 * relay_clock.c -- a car's timestamp in the receiving game's clock.
 *
 * A driver's game stamps each 0x1e with its own clock (ms since it
 * joined).  The relay rewrites it into each receiver's clock, by the
 * difference of the two clocks at one moment:
 *
 *   delta = sender clock - receiver clock,  adj_ts = car_ts - delta
 *
 * so the receiver extrapolates the car from where it really was.  An
 * error in delta moves the car along its path by error x speed on the
 * receiver's screen (55 ms at 250 km/h is 4 m), where its game then
 * finds contacts that never were.  How delta is had, ACCD_RELAY_CLOCK:
 *
 *   last    each game's clock from its latest UDP packet.  The two
 *           packets came up to a car-update interval apart (55 ms at
 *           18 Hz), and the gap is in delta, changing with every update.
 *           What accd did before these modes.
 *   pivot   the same packets, each clock taken back to the moment the
 *           other was had (its arrival): what is left is the difference
 *           of the two one-way latencies of those packets.
 *   steady  each game's offset to the server as the smallest
 *           arrival - client_ts of the last RELAY_OFF_SLOTS seconds
 *           (the packet that came as fast as any), less half its best
 *           round trip: no arrival jitter, the latencies taken out.
 *           The default: Kunos' server behaves the same (a race
 *           replayed against both, 2026-12-21: within 1 ms median,
 *           4 ms p90; jitter p99 5 ms Kunos, 1 ms steady, 28 ms avg and
 *           pivot, 508 ms last).
 *   avg     each game's offset as the mean arrival - client_ts of its
 *           last RELAY_AVG_PACKETS packets, kept as a running sum, less
 *           half its average round trip.  Jitter averages out; a packet
 *           late by L moves it by L / RELAY_AVG_PACKETS while in the
 *           window.
 */

#define _POSIX_C_SOURCE 200809L

#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "state.h"

static const char *const names[] = { "last", "pivot", "steady", "avg" };

int
relay_clock_parse(const char *name)
{
	unsigned i;

	if (name == NULL || *name == '\0')
		return RELAY_CLOCK_STEADY;
	for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
		if (strcasecmp(name, names[i]) == 0)
			return (int)i;
	return -1;
}

const char *
relay_clock_name(uint8_t mode)
{
	return mode < sizeof(names) / sizeof(names[0]) ? names[mode] : "?";
}

void
relay_clock_note(struct Conn *c, uint32_t client_ts, uint64_t now_ms)
{
	int64_t off = (int64_t)now_ms - (int64_t)client_ts;
	uint64_t sec = now_ms / 1000 + 1;	/* 0 = an empty slot */
	unsigned slot = (unsigned)(sec % RELAY_OFF_SLOTS);

	if (c->relay_off_sec[slot] != sec) {
		c->relay_off_sec[slot] = sec;
		c->relay_off_min[slot] = off;
	} else if (off < c->relay_off_min[slot])
		c->relay_off_min[slot] = off;

	/* The running sum: the newest in, the oldest out once full. */
	if (c->relay_avg_count == RELAY_AVG_PACKETS)
		c->relay_avg_sum -= c->relay_avg_ring[c->relay_avg_next];
	else
		c->relay_avg_count++;
	c->relay_avg_ring[c->relay_avg_next] = off;
	c->relay_avg_sum += off;
	c->relay_avg_next = (uint8_t)((c->relay_avg_next + 1) %
	    RELAY_AVG_PACKETS);
}

/* The mean arrival - client_ts of the last packets, or 0 with none. */
static int
avg_offset(const struct Conn *c, int64_t *out)
{
	if (c->relay_avg_count == 0)
		return 0;
	*out = c->relay_avg_sum / c->relay_avg_count -
	    (int64_t)(c->avg_rtt_ms / 2);
	return 1;
}

/* The smallest arrival - client_ts of the window, or 0 with none. */
static int
steady_offset(const struct Conn *c, uint64_t now_ms, int64_t *out)
{
	uint64_t sec = now_ms / 1000 + 1;
	int found = 0, i;

	for (i = 0; i < RELAY_OFF_SLOTS; i++) {
		if (c->relay_off_sec[i] == 0 ||
		    c->relay_off_sec[i] + RELAY_OFF_SLOTS <= sec)
			continue;
		if (!found || c->relay_off_min[i] < *out)
			*out = c->relay_off_min[i];
		found = 1;
	}
	if (found)
		*out -= (int64_t)(c->best_rtt_ms / 2);
	return found;
}

int32_t
relay_clock_delta(const struct Server *s, const struct Conn *sender,
    const struct Conn *peer, uint64_t now_ms)
{
	int64_t off_s, off_p;

	if (sender == NULL || peer == NULL ||
	    sender->last_udp_server_ms == 0 || peer->last_udp_server_ms == 0)
		return 0;
	switch (s->relay_clock) {
	case RELAY_CLOCK_PIVOT:
		return (int32_t)(sender->last_udp_client_ts -
		    peer->last_udp_client_ts) -
		    (int32_t)(sender->last_udp_server_ms -
		    peer->last_udp_server_ms);
	case RELAY_CLOCK_STEADY:
		/* Until a packet of each is in the window: as last. */
		if (steady_offset(sender, now_ms, &off_s) &&
		    steady_offset(peer, now_ms, &off_p))
			return (int32_t)(off_p - off_s);
		break;
	case RELAY_CLOCK_AVG:
		if (avg_offset(sender, &off_s) && avg_offset(peer, &off_p))
			return (int32_t)(off_p - off_s);
		break;
	default:
		break;
	}
	return (int32_t)(sender->last_udp_client_ts -
	    peer->last_udp_client_ts);
}
