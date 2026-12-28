#!/bin/bash
# dracut module: kmorphd inside the initramfs, so a successor booted
# from the distro's own image probes the host while dracut waits for
# the root device. Added only on request, by kmorph-mkimage; the host's
# boot initramfs never carries it.

check() {
	return 255
}

depends() {
	echo systemd
}

installkernel() {
	[ -n "$KMORPH_MODULES" ] && hostonly='' instmods $KMORPH_MODULES
	return 0
}

# The root device can appear before the takeover is done, the
# predecessor's disk being adopted first; switching root then would kill
# kmorphd mid-takeover, so kmorphd --wait returns, and its unit lets
# initrd.target through, only once the takeover is done.
install() {
	local unit=kmorphd-initrd.service conf=${KMORPH_CONF:-/etc/kmorph/kmorph.conf}

	inst_binary "$KMORPHD" /usr/bin/kmorphd
	[ -f "$conf" ] && inst_simple "$conf" /etc/kmorph/kmorph.conf
	mkdir -p "$initdir$systemdsystemunitdir/initrd.target.wants"
	inst_simple "$moddir/$unit" "$systemdsystemunitdir/$unit"
	# Sorts after timeout.conf, which dracut writes for the root device
	inst_simple "$moddir/device-after-takeover.conf" "$systemdsystemunitdir/dev-.device.d/zz-kmorph.conf"
	ln_r "$systemdsystemunitdir/$unit" "$systemdsystemunitdir/initrd.target.wants/$unit"
}
