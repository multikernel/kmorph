#include "test.h"
#include "upgrade.h"

static size_t counts[8];
static size_t ncounts, reads;
static int fail_reads;
static unsigned int slept;

/* Repeats the last count once the script runs out */
static int fake_online(size_t *count)
{
	size_t i = reads < ncounts ? reads : ncounts - 1;

	reads++;
	if (fail_reads) {
		fail_reads--;
		return -EIO;
	}
	*count = counts[i];
	return 0;
}

static void fake_nap(unsigned int ms) { slept += ms; }

static const struct fence_wait_env env = { fake_online, fake_nap, 1000, 100 };

static void script(const size_t *c, size_t n)
{
	memcpy(counts, c, n * sizeof(*c));
	ncounts = n;
	reads = 0;
	fail_reads = 0;
	slept = 0;
}

static void a_cpu_leaving_means_fenced(void)
{
	static const size_t c[] = { 96, 96, 96, 95 };

	script(c, 4);
	CHECK_EQ(fence_wait(&env, 96), 0);
	CHECK_EQ(slept, 300);
}

static void no_cpu_leaving_times_out(void)
{
	static const size_t c[] = { 96 };

	script(c, 1);
	CHECK_EQ(fence_wait(&env, 96), -ETIMEDOUT);
	CHECK_EQ(slept, 1000);
}

/* Only fewer CPUs than before the handover is a fence: one coming up is not */
static void more_cpus_is_not_a_fence(void)
{
	static const size_t c[] = { 97 };

	script(c, 1);
	CHECK_EQ(fence_wait(&env, 96), -ETIMEDOUT);
}

static void unreadable_samples_are_skipped(void)
{
	static const size_t c[] = { 0, 0, 95 };

	script(c, 3);
	fail_reads = 2;
	CHECK_EQ(fence_wait(&env, 96), 0);
	CHECK_EQ(slept, 200);
}

TEST_MAIN(
	RUN(a_cpu_leaving_means_fenced);
	RUN(no_cpu_leaving_times_out);
	RUN(more_cpus_is_not_a_fence);
	RUN(unreadable_samples_are_skipped);
)
