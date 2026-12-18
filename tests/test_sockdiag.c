#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "test.h"
#include "kmorph/sockdiag.h"

/* inet_diag_bc_run(), less the address match, which the filter never asks for */
static bool kernel_accepts(const unsigned char *bc, int len, unsigned int sport)
{
	while (len > 0) {
		const unsigned char *op = bc;
		uint16_t no;
		bool yes = true;

		memcpy(&no, op + 2, sizeof(no));
		if (op[0] == 7) {
			int32_t port;

			memcpy(&port, op + 8, sizeof(port));
			yes = port == -1 || (unsigned int)port == sport;
		} else {
			CHECK_EQ(op[0], 1);
			yes = false;
		}
		CHECK(op[1] >= 4 && no >= 4 && op[1] % 4 == 0 && no % 4 == 0);
		CHECK(op[1] <= len + 4 && no <= len + 4);
		len -= yes ? op[1] : no;
		bc += yes ? op[1] : no;
	}
	return len == 0;
}

static void the_filter_accepts_only_its_ports(void)
{
	static unsigned char bc[SOCKDIAG_FILTER_PORTS * 16];
	struct tcp_ports only = { { 0 } };
	size_t len;

	tcp_ports_add(&only, 80);
	tcp_ports_add(&only, 443);
	tcp_ports_add(&only, 8080);
	len = sockdiag_filter(&only, bc, sizeof(bc));
	CHECK_EQ(len, 3 * 16);
	CHECK(kernel_accepts(bc, len, 80));
	CHECK(kernel_accepts(bc, len, 443));
	CHECK(kernel_accepts(bc, len, 8080));
	CHECK(!kernel_accepts(bc, len, 22));
	CHECK(!kernel_accepts(bc, len, 0));
	CHECK(!kernel_accepts(bc, len, 65535));
}

static void too_many_ports_list_every_port(void)
{
	static unsigned char bc[SOCKDIAG_FILTER_PORTS * 16 + 16];
	struct tcp_ports only = { { 0 } };
	unsigned int port;

	CHECK_EQ(sockdiag_filter(&only, bc, sizeof(bc)), 0);
	for (port = 1; port <= SOCKDIAG_FILTER_PORTS; port++)
		tcp_ports_add(&only, port);
	CHECK_EQ(sockdiag_filter(&only, bc, sizeof(bc)), SOCKDIAG_FILTER_PORTS * 16);
	CHECK(kernel_accepts(bc, SOCKDIAG_FILTER_PORTS * 16, SOCKDIAG_FILTER_PORTS));
	CHECK(!kernel_accepts(bc, SOCKDIAG_FILTER_PORTS * 16, SOCKDIAG_FILTER_PORTS + 1));
	tcp_ports_add(&only, SOCKDIAG_FILTER_PORTS + 1);
	CHECK_EQ(sockdiag_filter(&only, bc, sizeof(bc)), 0);
}

struct seen {
	unsigned int server, client;
	unsigned int n_server, n_client;
};

static void note(const struct tcp_sock *sk, void *arg)
{
	struct seen *s = arg;

	s->n_server += sk->port == s->server;
	s->n_client += sk->port == s->client;
}

/* The kernel takes the filter and keeps the client's end of the same connection out */
static void the_kernel_lists_only_the_filtered_port(void)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t alen = sizeof(a);
	struct tcp_ports only = { { 0 } };
	struct seen s = { 0 };
	int l, c, acc;

	l = socket(AF_INET, SOCK_STREAM, 0);
	CHECK(l >= 0 && !bind(l, (struct sockaddr *)&a, sizeof(a)) && !listen(l, 1));
	CHECK_EQ(getsockname(l, (struct sockaddr *)&a, &alen), 0);
	c = socket(AF_INET, SOCK_STREAM, 0);
	CHECK_EQ(connect(c, (struct sockaddr *)&a, sizeof(a)), 0);
	acc = accept(l, NULL, NULL);
	CHECK(acc >= 0);
	s.server = ntohs(a.sin_port);
	CHECK_EQ(getsockname(c, (struct sockaddr *)&a, &alen), 0);
	s.client = ntohs(a.sin_port);

	CHECK_EQ(sockdiag_tcp(1 << TCPS_ESTABLISHED, NULL, note, &s), 0);
	CHECK_EQ(s.n_server, 1);
	CHECK_EQ(s.n_client, 1);

	memset(&s.n_server, 0, 2 * sizeof(s.n_server));
	tcp_ports_add(&only, s.server);
	CHECK_EQ(sockdiag_tcp(1 << TCPS_ESTABLISHED, &only, note, &s), 0);
	CHECK_EQ(s.n_server, 1);
	CHECK_EQ(s.n_client, 0);

	close(acc);
	close(c);
	close(l);
}

TEST_MAIN({
	RUN(the_filter_accepts_only_its_ports);
	RUN(too_many_ports_list_every_port);
	RUN(the_kernel_lists_only_the_filtered_port);
})
