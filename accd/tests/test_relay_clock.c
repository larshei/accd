/*
 * A relayed car's timestamp in the receiver's clock (relay_clock.c):
 * two games whose clocks are 7 s apart, their packets 20 and 40 ms on
 * the way, sent at their own 55 ms pace.  `steady` and `avg` have the 7 s
 * exactly, `pivot` within the latencies' difference, `last` off by
 * however far apart the two latest packets came.  A packet 380 ms late
 * leaves `steady` where it was and moves `avg` by an eighth of it.  An
 * unknown mode name is refused.
 */

#define _POSIX_C_SOURCE 200809L

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "state.h"

/* Defined in main.c, which the unit tests do not link. */
volatile sig_atomic_t g_stop;

static int failed;

static void
expect(const char *what, long got, long want, long slack)
{
	if (got < want - slack || got > want + slack) {
		fprintf(stderr, "FAIL %s: %ld, want %ld (+-%ld)\n", what, got,
		    want, slack);
		failed = 1;
	}
}

/* `c`'s game, its clock `behind` ms behind the server's, sends at `sent`. */
static void
arrive(struct Conn *c, uint64_t sent, long behind, long latency)
{
	uint64_t arrival = sent + (uint64_t)latency;
	uint32_t ts = (uint32_t)(sent - (uint64_t)behind);

	c->last_udp_client_ts = ts;
	c->last_udp_server_ms = (uint32_t)arrival;
	relay_clock_note(c, ts, arrival);
}

int
main(void)
{
	struct Server *s = calloc(1, sizeof(*s));
	struct Conn *a = calloc(1, sizeof(*a)), *b = calloc(1, sizeof(*b));
	uint64_t t;
	long worst_last = 0;

	if (s == NULL || a == NULL || b == NULL)
		return 1;
	expect("parse empty", relay_clock_parse(""), RELAY_CLOCK_STEADY, 0);
	expect("parse unset", relay_clock_parse(NULL), RELAY_CLOCK_STEADY, 0);
	expect("parse last", relay_clock_parse("last"), RELAY_CLOCK_LAST, 0);
	expect("parse pivot", relay_clock_parse("pivot"), RELAY_CLOCK_PIVOT, 0);
	expect("parse STEADY", relay_clock_parse("STEADY"),
	    RELAY_CLOCK_STEADY, 0);
	expect("parse avg", relay_clock_parse("avg"), RELAY_CLOCK_AVG, 0);
	expect("parse other", relay_clock_parse("fast"), -1, 0);

	/* Nothing heard yet: no delta. */
	s->relay_clock = RELAY_CLOCK_STEADY;
	expect("none yet", relay_clock_delta(s, a, b, 1000000), 0, 0);

	a->best_rtt_ms = a->avg_rtt_ms = 40;
	b->best_rtt_ms = b->avg_rtt_ms = 80;
	/* a behind by 10 s, b by 3 s: a's clock - b's = -7000. */
	for (t = 1000000; t < 1003000; t += 55) {
		arrive(a, t, 10000, 20);
		arrive(b, t + 31, 3000, 40);

		s->relay_clock = RELAY_CLOCK_LAST;
		{
			long err = (long)relay_clock_delta(s, a, b, t + 71) +
			    7000;
			if (labs(err) > worst_last)
				worst_last = labs(err);
		}
		s->relay_clock = RELAY_CLOCK_PIVOT;
		expect("pivot", relay_clock_delta(s, a, b, t + 71), -7000, 20);
		s->relay_clock = RELAY_CLOCK_STEADY;
		expect("steady", relay_clock_delta(s, a, b, t + 71), -7000, 0);
		s->relay_clock = RELAY_CLOCK_AVG;
		expect("avg", relay_clock_delta(s, a, b, t + 71), -7000, 0);
	}
	/* The packets' 31 ms apart is in last's delta. */
	expect("last off by the gap", worst_last, 31, 0);

	/* A late packet does not move steady; avg by 380 / 8. */
	arrive(a, t, 10000, 400);
	s->relay_clock = RELAY_CLOCK_STEADY;
	expect("steady after a late one", relay_clock_delta(s, a, b, t + 400),
	    -7000, 0);
	s->relay_clock = RELAY_CLOCK_AVG;
	expect("avg after a late one", relay_clock_delta(s, a, b, t + 400),
	    -7047, 1);

	if (!failed)
		printf("test_relay_clock: ok\n");
	return failed;
}
