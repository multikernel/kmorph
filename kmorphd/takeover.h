#ifndef KMORPHD_TAKEOVER_H
#define KMORPHD_TAKEOVER_H

/*
 * The takeover state machine. Pure logic: every effect goes through the
 * ops table, so the sequence is testable without a kernel.
 *
 * ARMED -> SUSPECT -> FENCING -> FENCED -> TAKEN_OVER
 *   |                    ^  |
 *   +--- handover -------+  v
 *                   FENCE_FAILED (retried, bounded)
 */

enum takeover_state {
	TK_ARMED,
	TK_SUSPECT,
	TK_FENCING,
	TK_FENCE_FAILED,
	TK_FENCED,
	TK_TAKEN_OVER,
};

enum takeover_event {
	TK_EV_PROBE_ALIVE,
	TK_EV_PROBE_SILENT,
	TK_EV_REQUEST,		/* the predecessor hands over; honoured only when ARMED */
	TK_EV_RETRY,		/* time to try a failed fence or adoption again */
};

struct takeover;

struct takeover_ops {
	int (*fence)(void *ctx);
	int (*devices)(void *ctx);	/* tried once; a failure is reported, not retried */
	int (*adopt)(void *ctx);
	int (*preserve)(void *ctx);
	int (*reap)(void *ctx);
	void (*on_state)(struct takeover *t, enum takeover_state state);
};

struct takeover {
	enum takeover_state state;
	const struct takeover_ops *ops;
	void *ctx;
	unsigned int probe_timeouts;
	unsigned int fence_retries;
	unsigned int silent;
	unsigned int fence_attempts;
	unsigned int retry_delay;	/* retry events between two adoptions */
	unsigned int retry_in;
	int last_error;
	int device_error;	/* outlives the steps that succeed after it */
};

void takeover_init(struct takeover *t, const struct takeover_ops *ops, void *ctx,
		   unsigned int probe_timeouts, unsigned int fence_retries);
void takeover_handle(struct takeover *t, enum takeover_event ev);
/* What the last step failed with, else what the devices did; 0 when neither. */
int takeover_error(const struct takeover *t);
const char *takeover_state_name(enum takeover_state s);

#endif
