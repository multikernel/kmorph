#!/bin/bash
# dracut module: the kmorph side of a standby root. kmorph-mkimage stages
# that root with dracut, so that the host's own files and their libraries
# are what the successor runs, and then turns it into a regular system.

check() {
	return 255
}

depends() {
	local m

	echo systemd udev-rules
	# An older dracut has these inside its systemd module
	for m in systemd-journald systemd-udevd systemd-sysctl systemd-tmpfiles; do
		compgen -G "$dracutbasedir/modules.d/[0-9][0-9]$m" >/dev/null && echo "$m"
	done
}

installkernel() {
	[ -n "$KMORPH_MODULES" ] && hostonly='' instmods $KMORPH_MODULES
	return 0
}

install() {
	local unit

	inst_multiple mount umount pivot_root systemctl sysctl sleep cut \
		readlink sed tr mkdir cat
	inst_multiple -o e2fsck modprobe
	inst_simple "$moddir/kmorph-switch" /usr/lib/kmorph/kmorph-switch
	# The disk's network manager finds the standby link as udev saw it here
	inst_rules 85-kmorph.rules
	for unit in kmorph-standby.target kmorph-switch.service kmorph-switch.path \
		kmorph-standby-failed@.service; do
		inst_simple "$moddir/$unit" "$systemdsystemunitdir/$unit"
	done
}
