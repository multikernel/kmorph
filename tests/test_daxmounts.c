#include "test.h"
#include "kmorph/daxmounts.h"

static const char mountinfo[] =
	"22 1 252:2 / / rw,relatime shared:1 - xfs /dev/vda2 rw,attr2\n"
	"30 22 0:50 / /var/lib/store rw,relatime shared:7 - daxfs none rw,phys=0x1000000000,size=68719476736,overlay\n"
	"31 22 0:51 / /mnt/heap rw,relatime - daxfs none rw,source=dmabuf,size=268435456,overlay\n"
	"32 22 0:50 /sub /mnt/part rw,relatime - daxfs none rw,phys=0x1000000000,size=68719476736,overlay\n"
	"33 22 0:50 / /mnt/again rw,relatime - daxfs none rw,phys=0x1000000000,size=68719476736,overlay\n"
	"34 22 0:52 / /mnt/my\\040models ro,relatime - daxfs none rw,name=models,phys=0x3000000000,size=1073741824\n"
	"35 22 0:53 / /tmp rw - tmpfs tmpfs rw,size=1024k\n";

static void mounts_by_physical_address_are_collected_once(void)
{
	static struct daxmounts s, skipped;

	CHECK_EQ(daxmounts_collect(mountinfo, NULL, &s, &skipped), 0);
	CHECK_EQ(s.count, 2);
	CHECK_EQ(s.m[0].phys, 0x1000000000ULL);
	CHECK_EQ(s.m[0].size, 64ULL << 30);
	CHECK_STREQ(s.m[0].target, "/var/lib/store");
	CHECK_STREQ(s.m[0].options, "rw,phys=0x1000000000,size=68719476736");
	CHECK_EQ(s.m[1].phys, 0x3000000000ULL);
	CHECK_STREQ(s.m[1].target, "/mnt/my\\040models");
	CHECK_STREQ(s.m[1].options, "ro,phys=0x3000000000,size=1073741824,name=models");
	CHECK_EQ(skipped.count, 1);
	CHECK_STREQ(skipped.m[0].target, "/mnt/heap");
	CHECK_EQ(daxmounts_collect(mountinfo, NULL, &s, NULL), 0);
	CHECK_EQ(s.count, 2);
}

static void a_dmabuf_mount_is_the_heap_buffer_of_its_size(void)
{
	static struct daxmounts s, skipped;
	struct range bufs[] = { { 0xfb9042000ULL, 64 << 20 }, { 0xfbd042000ULL, 256 << 20 } };
	struct rangelist heap = { bufs, 2 };

	CHECK_EQ(daxmounts_collect(mountinfo, &heap, &s, &skipped), 0);
	CHECK_EQ(skipped.count, 0);
	CHECK_EQ(s.count, 3);
	CHECK_STREQ(s.m[1].target, "/mnt/heap");
	CHECK_EQ(s.m[1].phys, 0xfbd042000ULL);
	CHECK_STREQ(s.m[1].options, "rw,phys=0xfbd042000,size=268435456");
}

static void buffers_of_one_size_cannot_be_told_apart(void)
{
	static const char two[] =
		"31 22 0:51 / /mnt/a rw - daxfs none rw,source=dmabuf,size=4096\n"
		"36 22 0:54 / /mnt/b rw - daxfs none rw,source=dmabuf,size=4096\n"
		"37 22 0:55 / /mnt/c rw - daxfs none rw,source=dmabuf,size=8192\n";
	static struct daxmounts s, skipped;
	struct range bufs[] = { { 0x1000, 4096 }, { 0x2000, 4096 }, { 0x4000, 8192 },
				{ 0x8000, 8192 } };
	struct rangelist heap = { bufs, 4 };

	CHECK_EQ(daxmounts_collect(two, &heap, &s, &skipped), 0);
	CHECK_EQ(s.count, 0);
	CHECK_EQ(skipped.count, 3);

	heap.count = 3;
	CHECK_EQ(daxmounts_collect(two, &heap, &s, &skipped), 0);
	CHECK_EQ(s.count, 1);
	CHECK_STREQ(s.m[0].target, "/mnt/c");
	CHECK_EQ(s.m[0].phys, 0x4000);
	CHECK_EQ(skipped.count, 2);
}

static void a_dmabuf_mount_that_shows_its_address_needs_no_guess(void)
{
	static const char two[] =
		"31 22 0:51 / /mnt/a rw - daxfs none rw,source=dmabuf,phys=0x2000,size=4096\n"
		"36 22 0:54 / /mnt/b rw - daxfs none rw,source=dmabuf,phys=0x1000,size=4096\n"
		"37 22 0:55 / /mnt/c rw - daxfs none rw,source=dmabuf,size=8192\n";
	static struct daxmounts s, skipped;
	struct range bufs[] = { { 0x1000, 4096 }, { 0x2000, 4096 }, { 0x4000, 8192 } };
	struct rangelist heap = { bufs, 3 };

	CHECK_EQ(daxmounts_collect(two, &heap, &s, &skipped), 0);
	CHECK_EQ(skipped.count, 0);
	CHECK_EQ(s.count, 3);
	CHECK_EQ(s.m[0].phys, 0x2000);
	CHECK_STREQ(s.m[0].options, "rw,phys=0x2000,size=4096");
	CHECK_EQ(s.m[1].phys, 0x1000);
	CHECK_EQ(s.m[2].phys, 0x4000);

	CHECK_EQ(daxmounts_collect(two, NULL, &s, &skipped), 0);
	CHECK_EQ(s.count, 2);
	CHECK_EQ(skipped.count, 1);
}

static void a_mount_becomes_a_command_line_word(void)
{
	static struct daxmounts s;
	char word[1200];

	CHECK_EQ(daxmounts_collect(mountinfo, NULL, &s, NULL), 0);
	CHECK_EQ(daxmounts_word(&s.m[0], word, sizeof(word)), 0);
	CHECK_STREQ(word, "kmorph.daxfs=/var/lib/store:rw,phys=0x1000000000,size=68719476736");
	CHECK(daxmounts_is_word(word));
	CHECK(!daxmounts_is_word("root=/dev/vda2"));
	CHECK(!daxmounts_is_word("kmorph.daxfsx=/mnt:rw"));
	CHECK_EQ(daxmounts_word(&s.m[0], word, 20), -ENOSPC);
	/* Neither a blank nor its escape can stand in a word */
	CHECK_EQ(daxmounts_word(&s.m[1], word, sizeof(word)), -EINVAL);
}

static void a_command_line_names_the_mounts_to_keep(void)
{
	static struct daxmounts s;
	struct rangeset r = RANGESET_INIT;

	CHECK_EQ(daxmounts_from_cmdline(
			 "root=/dev/vda2 ro "
			 "kmorph.daxfs=/var/lib/store:rw,phys=0x1000000000,size=68719476736 "
			 "kmorph.daxfs=/mnt/heap:ro,phys=0xfbd042000,size=268435456,name=m "
			 "kmorph.daxfs=/mnt/odd:rw,size=4096 kmorph.daxfs=relative:rw,phys=1,size=1 "
			 "kmorph.daxfs=/mnt/none quiet", &s), 0);
	CHECK_EQ(s.count, 2);
	CHECK_STREQ(s.m[0].target, "/var/lib/store");
	CHECK_STREQ(s.m[1].target, "/mnt/heap");
	CHECK_STREQ(s.m[1].options, "ro,phys=0xfbd042000,size=268435456,name=m");
	CHECK_EQ(s.m[1].phys, 0xfbd042000ULL);
	CHECK_EQ(s.m[1].size, 256 << 20);
	CHECK_EQ(daxmounts_regions(&s, &r), 0);
	CHECK_EQ(r.count, 2);
	CHECK(rangeset_contains(&r, 0x1000000000ULL, 64ULL << 30));
	rangeset_free(&r);

	CHECK_EQ(daxmounts_from_cmdline("root=/dev/vda2 ro quiet", &s), 0);
	CHECK_EQ(s.count, 0);
	CHECK_EQ(daxmounts_from_cmdline("", &s), 0);
	CHECK_EQ(s.count, 0);
}

TEST_MAIN({
	RUN(mounts_by_physical_address_are_collected_once);
	RUN(a_dmabuf_mount_is_the_heap_buffer_of_its_size);
	RUN(buffers_of_one_size_cannot_be_told_apart);
	RUN(a_dmabuf_mount_that_shows_its_address_needs_no_guess);
	RUN(a_mount_becomes_a_command_line_word);
	RUN(a_command_line_names_the_mounts_to_keep);
})
