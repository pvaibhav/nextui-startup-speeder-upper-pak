#!/bin/sh
# Startup Speeder Upper: one question, two buttons.
PAK_DIR=$(cd "$(dirname "$0")" && pwd)
cd "$PAK_DIR" || exit 1
# shellcheck source=ui.sh
. ./ui.sh
SPEEDER="$PAK_DIR/speeder.sh"

# What a sped-up startup measures, in seconds (Brick, Brick Hammer, Brick Pro, Smart Pro).
TARGET="2.5"

restart() {
	# NextUI restarts the handheld as soon as this pak exits.
	touch /tmp/reboot
	exit 0
}

# NextUI runs boot.d hooks either directly from MinUI.pak/launch.sh or via .system/common/launch.sh.
has_boot_hooks() {
	local sys="${SYSTEM_PATH:-${SDCARD_PATH:-/mnt/SDCARD}/.system/tg5040}"
	local launch="$sys/paks/MinUI.pak/launch.sh"
	local common="$sys/../common/launch.sh"
	[ -x "$sys/bin/run_hooks.sh" ] || [ -x "$sys/../common/bin/run_hooks.sh" ] ||
		[ -x "$sys/../common/run_hooks.sh" ] || return 1
	grep -q '^[[:space:]]*[^#]*run_hooks.*boot\.d' "$launch" 2>/dev/null && return 0
	grep -q '^[[:space:]]*[^#]*common/launch\.sh' "$launch" 2>/dev/null &&
		grep -q '^[[:space:]]*[^#]*run_hooks.*boot\.d' "$common" 2>/dev/null
}

case "$(sed -n 's/^hwserial[[:space:]]*:[[:space:]]*//p' /proc/cpuinfo | cut -c1-6)" in
	TG3040 | TG4040 | TG5040) ;;
	*)
		say "Sorry, this only works on the\nTrimUI Brick, Brick Hammer,\nBrick Pro and Smart Pro."
		exit 0
		;;
esac

busy "Having a look..."
state=$("$SPEEDER" state)
now=$("$SPEEDER" time)
unbusy

case "$state" in
stock | partial)
	if ! has_boot_hooks; then
		say "This needs a newer NextUI.\nPlease update NextUI first."
		exit 0
	fi
	msg="Do you want to make the startup faster?"
	[ -n "$now" ] && msg="Your TrimUI took $(secs "$now") seconds to start.\nLet's dunk that down to about $TARGET.\n\n$msg"
	ask "$msg" || exit 0
	busy "Speeding things up..."
	if "$SPEEDER" install "$now"; then
		busy "All set. Restarting..."
		restart
	fi
	if [ "$("$SPEEDER" state)" = stock ]; then
		unbusy
		say "That didn't work out, so nothing was changed."
	else
		unbusy
		say "That didn't work out, and not everything could be put back.\nOpen Startup Speeder Upper again to put it back."
	fi
	;;
fast)
	before=$("$SPEEDER" field before)
	[ -n "$now" ] || now=$("$SPEEDER" field after)
	msg="You're already on the fast lane,\nremove the tweaks?"
	if [ -n "$now" ] && [ -n "$before" ] && [ "$before" -gt "$now" ]; then
		msg="Your TrimUI took $(secs "$now") seconds to start.\nThat's $(secs $((before - now))) seconds less waiting.\n\n$msg"
	elif [ -n "$now" ]; then
		msg="Your TrimUI took $(secs "$now") seconds to start.\n\n$msg"
	fi
	ask "$msg" || exit 0
	busy "Back to the slow lane..."
	"$SPEEDER" remove && restart
	unbusy
	say "Not everything could be put back.\nOpen Startup Speeder Upper to try again."
	;;
restart)
	busy "All set. Restarting..."
	restart
	;;
trial)
	if ask "$(keep_question "$now")"; then
		"$SPEEDER" keep "$now"
		exit 0
	fi
	busy "No worries, putting everything back..."
	"$SPEEDER" remove && restart
	unbusy
	say "Not everything could be put back.\nOpen Startup Speeder Upper to try again."
	;;
undo)
	busy "Putting everything back..."
	"$SPEEDER" remove && restart
	unbusy
	say "Not everything could be put back.\nOpen Startup Speeder Upper to try again."
	;;
"unknown boot package")
	say "This TrimUI runs a firmware I don't know,\nso I'm leaving it alone.\n\nIt needs TrimUI's firmware 1.1.1."
	;;
*)
	say "Something on this TrimUI was changed by another tool,\nso I'm leaving it alone."
	;;
esac
