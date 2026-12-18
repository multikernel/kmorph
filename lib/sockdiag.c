#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include "kmorph/rtnl.h"
#include "kmorph/sockdiag.h"

/* The static build's libc ships no kernel headers; the sock_diag ABI is stable. */
#define DIAG_NETLINK	4	/* NETLINK_SOCK_DIAG */
#define DIAG_BY_FAMILY	20	/* SOCK_DIAG_BY_FAMILY */
#define DIAG_REQ_BYTECODE 1	/* INET_DIAG_REQ_BYTECODE */
#define BC_JMP		1	/* INET_DIAG_BC_JMP */
#define BC_S_COND	7	/* INET_DIAG_BC_S_COND */

struct diag_sockid {
	uint16_t sport;
	uint16_t dport;
	uint32_t src[4];
	uint32_t dst[4];
	uint32_t ifindex;
	uint32_t cookie[2];
};

struct diag_req {
	uint8_t family;
	uint8_t protocol;
	uint8_t ext;
	uint8_t pad;
	uint32_t states;
	struct diag_sockid id;
};

struct diag_msg {
	uint8_t family;
	uint8_t state;
	uint8_t timer;
	uint8_t retrans;
	struct diag_sockid id;
	uint32_t expires;
	uint32_t rqueue;
	uint32_t wqueue;
	uint32_t uid;
	uint32_t inode;
};

struct diag_bc_op {
	uint8_t code;
	uint8_t yes;
	uint16_t no;
};

struct diag_hostcond {
	uint8_t family;
	uint8_t prefix_len;
	int32_t port;
};

struct port_match {
	struct diag_bc_op cond;
	struct diag_hostcond host;
	struct diag_bc_op accept;
};

/*
 * A run of port matches. A match falls into its accept jump, which only
 * the 16-bit no offset can carry to the end; a miss skips to the next
 * match, and the last miss lands past the end, which rejects.
 */
size_t sockdiag_filter(const struct tcp_ports *only, void *buf, size_t len)
{
	struct port_match *m = buf;
	size_t n = 0, total, i;
	unsigned int port;

	for (port = 0; port < 65536; port++)
		n += tcp_ports_has(only, port);
	total = n * sizeof(*m);
	if (!n || n > SOCKDIAG_FILTER_PORTS || total > len)
		return 0;
	for (port = 0, i = 0; port < 65536; port++) {
		if (!tcp_ports_has(only, port))
			continue;
		m[i].cond = (struct diag_bc_op){ BC_S_COND, offsetof(struct port_match, accept),
						 sizeof(*m) + (i == n - 1 ? 4 : 0) };
		m[i].host = (struct diag_hostcond){ AF_UNSPEC, 0, port };
		m[i].accept = (struct diag_bc_op){ BC_JMP, sizeof(m[i].accept),
						   total - i * sizeof(*m) - offsetof(struct port_match, accept) };
		i++;
	}
	return total;
}

static int dump(int fd, int family, unsigned int states, const void *filter, size_t flen,
		tcp_sock_fn *fn, void *arg)
{
	static uint32_t buf[32768 / sizeof(uint32_t)];
	struct {
		struct nlmsghdr hdr;
		struct diag_req req;
		struct rtattr bytecode;
	} m = {
		.hdr = { sizeof(m.hdr) + sizeof(m.req), DIAG_BY_FAMILY, NLM_F_REQUEST | NLM_F_DUMP,
			 family, 0 },
		.req = { .family = family, .protocol = IPPROTO_TCP, .states = states },
		.bytecode = { sizeof(m.bytecode) + flen, DIAG_REQ_BYTECODE },
	};
	struct iovec iov[] = { { &m, sizeof(m) }, { (void *)filter, flen } };
	struct msghdr msg = { .msg_iov = iov, .msg_iovlen = 2 };

	if (flen)
		m.hdr.nlmsg_len = sizeof(m) + flen;
	else
		iov[0].iov_len = m.hdr.nlmsg_len;
	if (sendmsg(fd, &msg, 0) < 0)
		return -errno;
	for (;;) {
		ssize_t n = recv(fd, buf, sizeof(buf), 0);
		size_t off = 0;

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		while (off + sizeof(struct nlmsghdr) <= (size_t)n) {
			const struct nlmsghdr *h = (const void *)((const char *)buf + off);
			const struct diag_msg *d = (const void *)(h + 1);
			struct tcp_sock sk;

			if (h->nlmsg_len < sizeof(*h) || off + h->nlmsg_len > (size_t)n)
				return -EBADMSG;
			off += (h->nlmsg_len + 3) & ~3u;
			if (h->nlmsg_seq != m.hdr.nlmsg_seq)
				continue;
			if (h->nlmsg_type == NLMSG_DONE)
				return 0;
			if (h->nlmsg_type == NLMSG_ERROR)
				return ((const struct nlmsgerr *)(h + 1))->error;
			if (h->nlmsg_type != DIAG_BY_FAMILY ||
			    h->nlmsg_len < sizeof(*h) + sizeof(*d))
				continue;
			sk.port = ntohs(d->id.sport);
			sk.state = d->state;
			sk.backlog = d->rqueue;
			sk.inode = d->inode;
			fn(&sk, arg);
		}
	}
}

int sockdiag_tcp(unsigned int states, const struct tcp_ports *only, tcp_sock_fn *fn, void *arg)
{
	static struct port_match filter[SOCKDIAG_FILTER_PORTS];
	size_t flen = only ? sockdiag_filter(only, filter, sizeof(filter)) : 0;
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, DIAG_NETLINK);
	int ret;

	if (fd < 0)
		return -errno;
	ret = dump(fd, AF_INET, states, filter, flen, fn, arg);
	if (!ret)
		ret = dump(fd, AF_INET6, states, filter, flen, fn, arg);
	close(fd);
	return ret;
}
