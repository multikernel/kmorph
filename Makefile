VERSION = 0.2.0

CC      ?= gcc
CFLAGS  ?= -O2 -g
LDFLAGS ?=
PREFIX  ?= /usr/local
DESTDIR ?=
INSTALL ?= install
STRIP   ?= strip

ifneq ($(CROSS_COMPILE),)
CC      = $(CROSS_COMPILE)gcc
AR      = $(CROSS_COMPILE)ar
STRIP   = $(CROSS_COMPILE)strip
endif

ifeq ($(STATIC),1)
LDFLAGS += -static
endif

# What a bzImage may be compressed with; only kmorph loads kernels.
KMORPH_LIBS = -lzstd -llz4 -llzma -lz

WARN     = -Wall -Wextra -Werror -Wshadow -Wmissing-prototypes
CPPFLAGS = -D_GNU_SOURCE -Iinclude -Ilib/fdt -DKMORPH_MKIMAGE='"$(PREFIX)/lib/kmorph/kmorph-mkimage"'
ALL_CFLAGS = -std=gnu11 $(CFLAGS) $(CPPFLAGS)

BUILD = build

FDT_SRCS     = $(wildcard lib/fdt/*.c)
LIB_SRCS     = $(wildcard lib/*.c)
KMORPHD_SRCS = $(filter-out kmorphd/main.c,$(wildcard kmorphd/*.c))
KMORPH_SRCS  = $(filter-out kmorph/main.c,$(wildcard kmorph/*.c))
TEST_SRCS    = $(wildcard tests/test_*.c)

FDT_OBJS     = $(FDT_SRCS:%.c=$(BUILD)/%.o)
LIB_OBJS     = $(LIB_SRCS:%.c=$(BUILD)/%.o)
KMORPHD_OBJS = $(KMORPHD_SRCS:%.c=$(BUILD)/%.o)
KMORPH_OBJS  = $(KMORPH_SRCS:%.c=$(BUILD)/%.o)
TEST_BINS    = $(TEST_SRCS:tests/%.c=$(BUILD)/tests/%)

LIBKMORPH = $(BUILD)/libkmorph.a
BIN       = $(BUILD)/bin

# make compares only timestamps, so objects built with one PREFIX, CC or
# set of flags would be reused as they are under another. PREFIX is the
# one that hurts: it is compiled in, and a package staged from objects
# built without it looks for its helper under /usr/local.
FLAGS_STAMP = $(BUILD)/.flags
export KMORPH_FLAGS := $(CC) $(ALL_CFLAGS) $(WARN) $(LDFLAGS)

all: $(BIN)/kmorphd $(BIN)/kmorph static-kmorphd

$(BIN)/kmorphd: $(BUILD)/kmorphd/main.o $(KMORPHD_OBJS) $(LIBKMORPH) $(FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -o $@ $(filter-out $(FLAGS_STAMP),$^)

$(BIN)/kmorph: $(BUILD)/kmorph/main.o $(KMORPH_OBJS) $(LIBKMORPH) $(FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -o $@ $(filter-out $(FLAGS_STAMP),$^) $(KMORPH_LIBS)

# The successor runs kmorphd from an image with no libc, so the installed
# kmorphd is static, built with musl (the cross toolchain's libc when
# cross compiling) in its own directory to keep the objects apart from
# the host build the tests link against.
KMORPHD_INSTALL = $(BUILD)/static/bin/kmorphd
static-kmorphd:
	$(MAKE) BUILD=$(BUILD)/static STATIC=1 $(if $(CROSS_COMPILE),,CC=musl-gcc) $(BUILD)/static/bin/kmorphd

$(LIBKMORPH): $(LIB_OBJS) $(FDT_OBJS)
	$(AR) rcs $@ $^

$(FLAGS_STAMP): FORCE
	@mkdir -p $(dir $@)
	@printf '%s\n' "$$KMORPH_FLAGS" | cmp -s - $@ || printf '%s\n' "$$KMORPH_FLAGS" > $@

FORCE:

$(BUILD)/lib/fdt/%.o: lib/fdt/%.c $(FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) -c -o $@ $<

$(BUILD)/%.o: %.c $(FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) $(WARN) -MMD -MP -c -o $@ $<

# The version is a line of this file, so nothing else tells make that
# the one object holding it is out of date.
$(BUILD)/kmorph/main.o: CPPFLAGS += -DKMORPH_VERSION='"$(VERSION)"'
$(BUILD)/kmorph/main.o: Makefile

$(BUILD)/tests/%: tests/%.c $(KMORPHD_OBJS) $(KMORPH_OBJS) $(LIBKMORPH) $(FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) $(WARN) -Itests -Ikmorphd -Ikmorph $(LDFLAGS) -o $@ $(filter-out $(FLAGS_STAMP),$^) $(KMORPH_LIBS)

check: $(TEST_BINS)
	@for t in $(TEST_BINS); do echo "== $$t"; $$t || exit 1; done
	@echo "all tests passed"

DRACUTDIR = $(PREFIX)/lib/dracut/modules.d/99kmorph
STANDBYDIR = $(PREFIX)/lib/dracut/modules.d/99kmorph-standby
LIBDIR    = $(PREFIX)/lib/kmorph
UNITDIR   = $(PREFIX)/lib/systemd/system
KINSTDIR  = $(PREFIX)/lib/kernel/install.d
POSTINSTDIR = /etc/kernel/postinst.d
IRTDIR    = $(PREFIX)/share/initramfs-tools
UDEVDIR   = $(PREFIX)/lib/udev/rules.d

install: all
	$(INSTALL) -d $(DESTDIR)$(PREFIX)/bin $(DESTDIR)/etc/kmorph
	$(INSTALL) -m 0755 $(BIN)/kmorph $(KMORPHD_INSTALL) $(DESTDIR)$(PREFIX)/bin/
	$(INSTALL) -m 0644 kmorph.conf.example $(DESTDIR)/etc/kmorph/
	$(INSTALL) -d $(DESTDIR)$(DRACUTDIR) $(DESTDIR)$(LIBDIR) $(DESTDIR)$(UNITDIR) $(DESTDIR)$(KINSTDIR) $(DESTDIR)$(POSTINSTDIR)
	$(INSTALL) -d $(DESTDIR)$(IRTDIR)/hooks $(DESTDIR)$(IRTDIR)/scripts/init-premount $(DESTDIR)$(UDEVDIR)
	$(INSTALL) -m 0644 dist/udev/85-kmorph.rules $(DESTDIR)$(UDEVDIR)/
	$(INSTALL) -m 0755 dist/dracut/99kmorph/module-setup.sh $(DESTDIR)$(DRACUTDIR)/
	$(INSTALL) -m 0644 dist/dracut/99kmorph/kmorphd-initrd.service \
		dist/dracut/99kmorph/device-after-takeover.conf $(DESTDIR)$(DRACUTDIR)/
	$(INSTALL) -m 0755 dist/dracut/kmorph-mkimage $(DESTDIR)$(LIBDIR)/
	$(INSTALL) -d $(DESTDIR)$(STANDBYDIR)
	$(INSTALL) -m 0755 dist/dracut/99kmorph-standby/module-setup.sh dist/standby/kmorph-switch $(DESTDIR)$(STANDBYDIR)/
	$(INSTALL) -m 0644 dist/standby/*.service dist/standby/*.path dist/standby/*.target $(DESTDIR)$(STANDBYDIR)/
	$(INSTALL) -m 0644 dist/systemd/kmorph.service dist/systemd/kmorph-mount.service \
		dist/systemd/kmorph-dump.service \
		dist/systemd/kmorph-upgrade.service $(DESTDIR)$(UNITDIR)/
	$(INSTALL) -m 0755 dist/systemd/kmorph-standby-units $(DESTDIR)$(LIBDIR)/
	$(INSTALL) -m 0755 dist/networkmanager/kmorph-nm-handback $(DESTDIR)$(LIBDIR)/
	$(INSTALL) -m 0644 dist/networkmanager/kmorph-nm-handback.service $(DESTDIR)$(UNITDIR)/
	$(INSTALL) -m 0755 dist/kernel-install/60-kmorph.install $(DESTDIR)$(KINSTDIR)/
	$(INSTALL) -m 0755 dist/kernel-install/60-kmorph.install $(DESTDIR)$(POSTINSTDIR)/zz-kmorph
	$(INSTALL) -m 0755 dist/initramfs-tools/hooks/kmorph $(DESTDIR)$(IRTDIR)/hooks/
	$(INSTALL) -m 0755 dist/initramfs-tools/scripts/init-premount/kmorph $(DESTDIR)$(IRTDIR)/scripts/init-premount/

# Both programs are static in a package, so the one build serves the deb
# and the rpm on any distribution. It has its own directory because it
# is linked differently and built with another PREFIX than the host build.
# A tree past its release tag gets "+<commits>.g<sha>", to sort after
# the release it follows.
PKG_VERSION = $(VERSION)$(shell git describe --tags --match 'v$(VERSION)' 2>/dev/null | \
		sed -n 's/^v$(VERSION)-\([0-9]*\)-g\(.*\)/+\1.g\2/p')
PKG       = $(BUILD)/pkg
PKG_ARCH  = $(patsubst x86_64,amd64,$(patsubst aarch64,arm64,$(firstword $(subst -, ,$(shell $(CC) -dumpmachine)))))
NFPM     ?= nfpm

packages:
	rm -rf $(PKG)/root
	$(MAKE) BUILD=$(PKG) STATIC=1 PREFIX=/usr DESTDIR=$(abspath $(PKG))/root install
	$(STRIP) $(PKG)/root/usr/bin/kmorph $(PKG)/root/usr/bin/kmorphd
	sed 's|@ROOT@|$(PKG)/root|' dist/packaging/nfpm.yaml > $(PKG)/nfpm.yaml
	for p in deb rpm; do \
		VERSION=$(PKG_VERSION) ARCH=$(PKG_ARCH) \
		$(NFPM) package -f $(PKG)/nfpm.yaml -p $$p -t $(PKG) || exit 1; \
	done

clean:
	rm -rf $(BUILD)

-include $(LIB_OBJS:.o=.d) $(KMORPHD_OBJS:.o=.d) $(KMORPH_OBJS:.o=.d)
-include $(BUILD)/kmorphd/main.d $(BUILD)/kmorph/main.d

.PHONY: all check static-kmorphd install packages clean FORCE
