#!/bin/sh
# A successor left armed would take the machine over with a kmorphd the
# package no longer owns. dpkg passes "remove" and rpm passes 0 when the
# package is going away, as opposed to being upgraded.
case "$1" in
remove|0) systemctl disable --now kmorph.service 2>/dev/null || : ;;
esac
