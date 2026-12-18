#ifndef KMORPH_SOCKDIAG_H
#define KMORPH_SOCKDIAG_H

#include <stdbool.h>
#include <stddef.h>

/* The kernel's numbers; a set of states is a mask of 1 << TCPS_* */
enum {
	TCPS_ESTABLISHED = 1,
	TCPS_SYN_RECV = 3,
	TCPS_FIN_WAIT1 = 4,
	TCPS_CLOSE_WAIT = 8,
	TCPS_LAST_ACK = 9,
	TCPS_LISTEN = 10,
	TCPS_CLOSING = 11,
};

struct tcp_sock {
	unsigned int port;	/* the local one */
	unsigned int state;
	unsigned long backlog;	/* of a listener: connections not yet accepted */
	unsigned long inode;	/* 0 for a handshake not done */
};

struct tcp_ports {
	unsigned char bits[65536 / 8];
};

static inline void tcp_ports_add(struct tcp_ports *p, unsigned int port)
{
	p->bits[port / 8] |= 1u << (port % 8);
}

static inline bool tcp_ports_has(const struct tcp_ports *p, unsigned int port)
{
	return p->bits[port / 8] & (1u << (port % 8));
}

typedef void tcp_sock_fn(const struct tcp_sock *sk, void *arg);

/*
 * Calls fn on every TCP socket of this network namespace in one of the
 * states, and with only, on those whose local port is in it. Past
 * SOCKDIAG_FILTER_PORTS ports the kernel lists every port, so fn checks
 * the port itself.
 */
int sockdiag_tcp(unsigned int states, const struct tcp_ports *only, tcp_sock_fn *fn, void *arg);

#define SOCKDIAG_FILTER_PORTS 1024

/* The kernel's filter program for the ports, its length; 0 for none past the limit */
size_t sockdiag_filter(const struct tcp_ports *only, void *buf, size_t len);

#endif
