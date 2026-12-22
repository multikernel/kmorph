#include <errno.h>
#include <string.h>
#include <unistd.h>

#include "kmorph/vsock.h"

int vsock_multikernel_socket(int flags)
{
	int transport = VSOCK_TRANSPORT_MULTIKERNEL;
	int fd, err;

	fd = socket(AF_VSOCK, SOCK_STREAM | SOCK_CLOEXEC | flags, 0);
	if (fd < 0)
		return -errno;
	if (setsockopt(fd, AF_VSOCK, VSOCK_SO_TRANSPORT, &transport, sizeof(transport)) < 0) {
		err = errno;
		close(fd);
		return -err;
	}
	return fd;
}

/*
 * Selecting a transport succeeds without one; only a connect tells. With
 * the transport there, it fails for want of the instance instead.
 */
int vsock_multikernel_check(void)
{
	struct sockaddr_vsock addr;
	int fd, err;

	fd = vsock_multikernel_socket(SOCK_NONBLOCK);
	if (fd < 0)
		return fd;
	memset(&addr, 0, sizeof(addr));
	addr.svm_family = AF_VSOCK;
	addr.svm_cid = VSOCK_CID_NO_INSTANCE;
	addr.svm_port = 1;
	err = connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ? errno : 0;
	close(fd);
	return err == EINVAL ? 0 : -(err ? err : EPROTO);
}
