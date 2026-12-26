#!/bin/sh
# Run on a booted Brick, including one with SSH switched off.
set -eu

/usr/sbin/sshd -t
if [ "$(/usr/trimui/bin/systemval enablessh)" = 1 ] && ! pidof sshd >/dev/null; then
	echo "SSH is enabled but sshd is not running" >&2
	exit 1
fi
echo "SSH startup check passed"
