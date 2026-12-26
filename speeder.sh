#!/bin/sh
# Startup Speeder Upper v2.0.2: the part that changes the handheld. launch.sh is the UI.
#
#   speeder.sh state        prints: stock, partial, restart, trial, fast, undo, or "unknown <why>"
#                           (restart: installed, and not restarted since)
#   speeder.sh time         prints the last startup time in milliseconds, or nothing
#   speeder.sh install MS [web]  applies every tweak; MS is the stock startup time (or "")
#   speeder.sh keep [MS]    ends the trial and keeps the tweaks
#   speeder.sh remove       puts everything back the way TrimUI shipped it
#   speeder.sh boot         run by NextUI's boot hook on the first startup after install
#   speeder.sh watch        run by the trial timer on the first startup after a web install
#   speeder.sh left         prints the seconds left to answer a web install's trial
#   speeder.sh restart      restarts the handheld
#
# Supports TrimUI Brick / Brick Hammer (TG3040) and Brick Pro (TG4040)
# on TrimUI firmware v1.1.1. Leaves /rom and /overlay completely unmodified (and automatically
# restores any v1.x /rom or /overlay tweaks on upgrade or remove).
#
# Safety nets:
#   - Every bootloader and partition write is hash-verified before and after writing.
#   - Backup boot0 (sector 256) and backup boot_package (sector 24576) are never modified.
#   - Primary boot_package (sector 32800) is written body-first, header-last.
#   - Pre-Linux selector verifies all patch bytes before arming a 16 s hardware watchdog and
#     falls back to unmodified stock on Vol+ / Vol- or watchdog reset.
#   - Persistent p8 boot-loop guard (RTC_GPR5 LNX1->LNXF) automatically drops to stock p5
#     Linux if p8 ever panics or fails its 5 s health check.
#   - First startup after install is a trial (15 s on-device / 120 s web) with automatic undo.

PAK_DIR=$(cd "$(dirname "$0")" && pwd)
PATH="$PATH:/sbin:/usr/sbin"
STATE=/etc/startup-speeder-upper
TMP=/tmp/startup-speeder-upper.$$
LOCK=/tmp/startup-speeder-upper.lock
: "${SDCARD_PATH:=/mnt/SDCARD}"
: "${USERDATA_PATH:=$SDCARD_PATH/.userdata/tg5040}"
: "${SYSTEM_PATH:=$SDCARD_PATH/.system/tg5040}"
HOOK="$USERDATA_PATH/.hooks/boot.d/startup-speeder-upper.sync.sh"
if [ -d "$USERDATA_PATH" ]; then
	LOG="$USERDATA_PATH/logs/Startup Speeder Upper.txt"
else
	LOG=/tmp/startup-speeder-upper.log
fi
DISK=/dev/mmcblk0
REPACK="$PAK_DIR/bin/repack_pkg"

log() { echo "$(cut -d' ' -f1 /proc/uptime) $*" >> "$LOG"; }
fail() { log "FAILED: $*"; echo "$*" >&2; return 1; }

model() { sed -n 's/^hwserial[[:space:]]*:[[:space:]]*//p' /proc/cpuinfo | cut -c1-6; }
MODEL=$(model)
DATA="$PAK_DIR/data/$MODEL"

# ---- small helpers ---------------------------------------------------------

sha() { sha256sum "$1" 2>/dev/null | cut -d' ' -f1; }

# u32 little-endian at byte offset $2 of file $1
u32() { hexdump -v -s "$2" -n 4 -e '1/4 "%u"' "$1"; }

# write u32 value $3 little-endian at byte offset $2 of file $1
put_u32() {
	printf "$(printf '\\%03o\\%03o\\%03o\\%03o' $(($3 & 255)) $(($3 >> 8 & 255)) $(($3 >> 16 & 255)) $(($3 >> 24 & 255)))" |
		dd of="$1" bs=1 seek="$2" conv=notrunc 2>/dev/null
}

# Allwinner checksum: sum of all u32 words, with the checksum word at byte $2 counted as the stamp.
sunxi_sum() {
	hexdump -v -n "$3" -e '1/4 "%u\n"' "$1" | awk -v at=$(($2 / 4)) '
		{ w = (NR - 1 == at) ? 1594518585 : $1; s = (s + w) % 4294967296 }
		END { printf "%.0f\n", s }'
}

read_sectors() { dd if=$DISK of="$3" bs=512 skip="$1" count="$2" 2>/dev/null; }

# write file $2 to sector $1 and check it reads back the same
write_sectors() {
	local count=$(( $(wc -c < "$2") / 512 ))
	dd if="$2" of=$DISK bs=512 seek="$1" count="$count" conv=notrunc,fsync 2>/dev/null && sync &&
		read_sectors "$1" "$count" "$TMP/readback" && cmp -s "$2" "$TMP/readback"
}

# Atomic body-first write for boot_package: keeps TOC1 header invalid until body is on disk.
write_sectors_pkg() {
	local count=$(( $(wc -c < "$2") / 512 ))
	local body=$((count - 4))
	dd if="$2" of=$DISK bs=512 skip=4 seek=$(($1 + 4)) count="$body" conv=notrunc,fsync 2>/dev/null && sync &&
		dd if="$2" of=$DISK bs=512 count=4 seek="$1" conv=notrunc,fsync 2>/dev/null && sync &&
		read_sectors "$1" "$count" "$TMP/readback" && cmp -s "$2" "$TMP/readback"
}

meta_val() { sed -n "s/^$2 //p" "$1" 2>/dev/null; }

clear_latches() {
	[ -x "$REPACK" ] && "$REPACK" clear-latches 2>/dev/null || true
}

# Returns 0 if U-Boot (FAIL=0x4641494c) or p8 (LNXF=0x4c4e5846) fallback latch tripped.
fallback_tripped() {
	[ -x "$REPACK" ] || return 1
	local out
	out=$("$REPACK" read-latches 2>/dev/null) || return 1
	case " $out " in
		*" gpr7=0x4641494c "* | *" gpr5=0x4c4e5846 "*) return 0 ;;
		*) return 1 ;;
	esac
}

# ---- boot package: U-Boot, its device tree and firmware ---------------------
# Primary copy at sector 32800 is changed; TrimUI's backup at 24576 never is.

PKG_PRIMARY=32800
PKG_BACKUP=24576

pkg_v1_sha() {
	case "$MODEL" in
		TG3040) echo 0e1eee4c4aa4f29a09c84ddd9192904ce9641c314b4cc4a291dbbb76ae44ab23 ;;
		TG4040) echo 91b9de74529862ab967a2def73b78d9244dd455d7bcc3d9c2f2a16853af3cb0d ;;
		*) echo "" ;;
	esac
}

pkg_v200_sha() {
	case "$MODEL" in
		TG3040) echo 73f0f30aa684cef45f60c50420a165acf28d25a4a49831b7451dda03aab880b5 ;;
		TG4040) echo 3637a9bf2cee3cac61dc94e642a68798b933f7aa91a5535f00843eb64bd4bf67 ;;
		*) echo "" ;;
	esac
}

pkg_prepare() {
	[ -f "$DATA/pkg.meta" ] && [ -f "$DATA/prod_fast.bin" ] && [ -x "$REPACK" ] || return 1
	PKG_STOCK_SECS=$(meta_val "$DATA/pkg.meta" stock_sectors)
	PKG_TWEAKED_SECS=$(meta_val "$DATA/pkg.meta" tweaked_sectors)
	PKG_STOCK=$(meta_val "$DATA/pkg.meta" stock_pkg_sha256)
	PKG_TWEAKED=$(meta_val "$DATA/pkg.meta" tweaked_pkg_sha256)
	PKG_PAYLOAD_SHA=$(meta_val "$DATA/pkg.meta" prod_fast_sha256)
	PKG_V1=$(pkg_v1_sha)
	PKG_V200=$(pkg_v200_sha)
	[ -n "$PKG_STOCK_SECS" ] && [ -n "$PKG_TWEAKED_SECS" ] && [ -n "$PKG_STOCK" ] && [ -n "$PKG_TWEAKED" ] || return 1

	# Verify tweaked package fits safely before partition 1.
	local p1_start
	p1_start=$(cat /sys/block/mmcblk0/mmcblk0p1/start 2>/dev/null)
	case "$p1_start" in
		"" | *[!0-9]*) return 1 ;;
	esac
	[ $((PKG_PRIMARY + PKG_TWEAKED_SECS)) -le "$p1_start" ] || return 1

	[ "$(sha "$DATA/prod_fast.bin")" = "$PKG_PAYLOAD_SHA" ] || return 1
	read_sectors $PKG_BACKUP "$PKG_STOCK_SECS" "$TMP/pkg.stock" && [ "$(sha "$TMP/pkg.stock")" = "$PKG_STOCK" ] || return 1
	"$REPACK" repack "$TMP/pkg.stock" "$DATA/prod_fast.bin" "$DATA/pkg.meta" "$TMP/pkg.tweaked" 2>/dev/null || return 1
	[ "$(sha "$TMP/pkg.tweaked")" = "$PKG_TWEAKED" ] || return 1

	read_sectors $PKG_PRIMARY "$PKG_TWEAKED_SECS" "$TMP/pkg.now.full" &&
		dd if="$TMP/pkg.now.full" of="$TMP/pkg.now.stock" bs=512 count="$PKG_STOCK_SECS" 2>/dev/null
}

pkg_state() {
	local full s
	full=$(sha "$TMP/pkg.now.full")
	if [ "$full" = "$PKG_TWEAKED" ]; then
		echo tweaked
	elif [ -n "$PKG_V200" ] && [ "$full" = "$PKG_V200" ]; then
		echo partial
	else
		s=$(sha "$TMP/pkg.now.stock")
		if [ "$s" = "$PKG_STOCK" ]; then echo stock
		elif [ -n "$PKG_V1" ] && [ "$s" = "$PKG_V1" ]; then echo partial
		else echo unknown; fi
	fi
}

pkg_set() {
	local rc
	if [ "$1" = tweaked ]; then
		write_sectors_pkg $PKG_PRIMARY "$TMP/pkg.tweaked"
		rc=$?
	else
		write_sectors_pkg $PKG_PRIMARY "$TMP/pkg.stock"
		rc=$?
		if [ $rc = 0 ] && [ "$PKG_TWEAKED_SECS" -gt "$PKG_STOCK_SECS" ]; then
			local extra=$((PKG_TWEAKED_SECS - PKG_STOCK_SECS))
			dd if=/dev/zero of=$DISK bs=512 seek=$((PKG_PRIMARY + PKG_STOCK_SECS)) count="$extra" conv=notrunc,fsync 2>/dev/null
			sync
		fi
	fi
	read_sectors $PKG_PRIMARY "$PKG_TWEAKED_SECS" "$TMP/pkg.now.full" &&
		dd if="$TMP/pkg.now.full" of="$TMP/pkg.now.stock" bs=512 count="$PKG_STOCK_SECS" 2>/dev/null
	[ $rc = 0 ] && log "boot package: $1"
	return $rc
}

# ---- boot0: the first-stage loader -----------------------------------------
# Byte 0x34 is its serial-output level (8 on stock, 0 is silent).

B0_PRIMARY=16
B0_BACKUP=256

b0_prepare() {
	read_sectors $B0_BACKUP 128 "$TMP/b0.stock" && read_sectors $B0_PRIMARY 128 "$TMP/b0.now" || return 1
	[ "$(dd if="$TMP/b0.stock" bs=1 skip=4 count=8 2>/dev/null)" = "eGON.BT0" ] || return 1
	[ "$(u32 "$TMP/b0.stock" 16)" = 65536 ] || return 1
	[ "$(sunxi_sum "$TMP/b0.stock" 12 65536)" = "$(u32 "$TMP/b0.stock" 12)" ] || return 1
	[ "$(hexdump -v -s 52 -n 1 -e '1/1 "%u"' "$TMP/b0.stock")" = 8 ] || return 1
	cp "$TMP/b0.stock" "$TMP/b0.tweaked"
	printf '\000' | dd of="$TMP/b0.tweaked" bs=1 seek=52 conv=notrunc 2>/dev/null
	put_u32 "$TMP/b0.tweaked" 12 $(( ($(u32 "$TMP/b0.stock" 12) + 4294967288) % 4294967296 ))
	[ "$(sunxi_sum "$TMP/b0.tweaked" 12 65536)" = "$(u32 "$TMP/b0.tweaked" 12)" ]
}

b0_state() {
	if cmp -s "$TMP/b0.now" "$TMP/b0.stock"; then echo stock
	elif cmp -s "$TMP/b0.now" "$TMP/b0.tweaked"; then echo tweaked
	else echo unknown; fi
}

b0_set() {
	local rc
	if [ "$1" = tweaked ]; then
		if [ "$(b0_state)" = tweaked ]; then
			log "boot0: tweaked (unchanged)"
			return 0
		fi
		dd if="$TMP/b0.tweaked" of="$TMP/b0.first" bs=512 count=1 2>/dev/null &&
			write_sectors $B0_PRIMARY "$TMP/b0.first"
		rc=$?
	else
		write_sectors $B0_PRIMARY "$TMP/b0.stock"
		rc=$?
	fi
	read_sectors $B0_PRIMARY 128 "$TMP/b0.now"
	[ $rc = 0 ] && log "boot0: $1"
	return $rc
}

# ---- p8 BaseOS-for-Stock rootfs (/dev/by-name/recovery) ---------------------
# TrimUI ships p8 as a 24-byte placeholder ("recovery part not used!\n").
# LiveSuit / PhoenixCard flashes pad bytes 0x20..0x1ff of sector 0 with 0xcd
# (while bytes 0x200..0xfff are zero); our undo pads with zeroes. Accept any
# sector-0 padding after the 24-byte marker when bytes 0x200..0xfff are empty.
# v2.0.0 places a ~1.04 MiB LZ4 squashfs there containing static C PID 1,
# procd-child, deferred USB1/SDIO modules, and stripped GPU modules.

ZERO_4K_SHA=ad7facb2586fc6e966c004d7d1d16b024f5805ff7cb47c7a85dabd8b48892ca7
FACTORY_REC_24_SHA=fa65773b0b746f567e42c76cbaa0c425201bc2aa0885215ed0616cb4bb37e603
ZERO_3584_SHA=6cf1b57d59e7111bc218dfb01dda93ac0f776715599a1c69f89035bd20c16a10
FF_3584_SHA=92feb2e31d43ffb2ce5935a4a58559c35aa422cf7e6f829ddaa5aef1a69190c9

p8_prepare() {
	[ -f "$DATA/p8.meta" ] || return 1
	P8_SIZE=$(meta_val "$DATA/p8.meta" p8_size)
	P8_SECS=$(meta_val "$DATA/p8.meta" p8_sectors)
	P8_SHA=$(meta_val "$DATA/p8.meta" p8_sha256)
	[ -n "$P8_SIZE" ] && [ -n "$P8_SECS" ] && [ -n "$P8_SHA" ] || return 1

	# Resolve p8 by partition name and confirm it points to mmcblk0p8 with enough capacity.
	P8_DEV=/dev/mmcblk0p8
	if [ -L /dev/by-name/recovery ]; then
		local tgt
		tgt=$(readlink /dev/by-name/recovery 2>/dev/null)
		case "$tgt" in
			*/mmcblk0p8 | mmcblk0p8) ;;
			*) return 1 ;;
		esac
	fi
	[ -b "$P8_DEV" ] || return 1
	local p8_cap
	p8_cap=$(cat /sys/block/mmcblk0/mmcblk0p8/size 2>/dev/null)
	[ "${p8_cap:-0}" -ge "$P8_SECS" ] || return 1
}

p8_state() {
	local hdr_sha rec24_sha tail_sha full_sha
	dd if="$P8_DEV" of="$TMP/p8.4k" bs=4096 count=1 2>/dev/null || { echo unknown; return; }
	hdr_sha=$(sha "$TMP/p8.4k")
	if [ "$hdr_sha" = "$ZERO_4K_SHA" ]; then
		echo stock
		return
	fi
	rec24_sha=$(dd if="$TMP/p8.4k" bs=24 count=1 2>/dev/null | sha256sum | cut -d' ' -f1)
	tail_sha=$(dd if="$TMP/p8.4k" bs=512 skip=1 count=7 2>/dev/null | sha256sum | cut -d' ' -f1)
	if [ "$rec24_sha" = "$FACTORY_REC_24_SHA" ] &&
		{ [ "$tail_sha" = "$ZERO_3584_SHA" ] || [ "$tail_sha" = "$FF_3584_SHA" ]; }; then
		echo stock
		return
	fi
	full_sha=$(dd if="$P8_DEV" bs=4096 count=$((P8_SIZE / 4096)) 2>/dev/null | sha256sum | cut -d' ' -f1)
	if [ "$full_sha" = "$P8_SHA" ]; then
		echo tweaked
		return
	fi
	local v200_size=1089536
	if [ "$P8_SIZE" != "$v200_size" ]; then
		full_sha=$(dd if="$P8_DEV" bs=4096 count=$((v200_size / 4096)) 2>/dev/null | sha256sum | cut -d' ' -f1)
	fi
	case "$MODEL:$full_sha" in
		TG3040:0b2efa06c01ea47cb4bbf48541fe376519097f5b7ac6652b9bcd4492816f1920 | \
		TG4040:7095acf672153315f581344869749ac3beca637820531186e355c67dc58c6ba4) echo partial ;;
		*) echo unknown ;;
	esac
}

p8_set() {
	if [ "$1" = tweaked ]; then
		if [ "$(p8_state)" = tweaked ]; then
			log "p8 BaseOS: tweaked (unchanged)"
			return 0
		fi
		[ -f "$DATA/p8-baseos.sqfs" ] && [ "$(sha "$DATA/p8-baseos.sqfs")" = "$P8_SHA" ] || return 1
		dd if="$DATA/p8-baseos.sqfs" of="$P8_DEV" bs=65536 conv=fsync 2>/dev/null && sync || return 1
		[ "$(p8_state)" = tweaked ] && log "p8 BaseOS: tweaked"
	else
		local blocks=$((P8_SIZE / 4096))
		dd if=/dev/zero of="$TMP/p8.hdr" bs=4096 count=1 2>/dev/null &&
			printf 'recovery part not used!\n' | dd of="$TMP/p8.hdr" bs=1 conv=notrunc 2>/dev/null &&
			dd if="$TMP/p8.hdr" of="$P8_DEV" bs=4096 count=1 conv=notrunc,fsync 2>/dev/null &&
			dd if=/dev/zero of="$P8_DEV" bs=4096 seek=1 count=$((blocks - 1)) conv=notrunc,fsync 2>/dev/null &&
			sync || return 1
		[ "$(p8_state)" = stock ] && log "p8 BaseOS: stock"
	fi
}

# ---- U-Boot environment: kernel arguments & p8 boot command -----------------
# boot_normal stays at TrimUI's factory value so EVERY stock U-Boot path
# (FAIL latch, Vol+-/LRADC held, sector-24576 fallback, or power loss mid-install)
# always boots unmodified stock p5 Linux. Patched U-Boot redirects to bo_baseos
# only when bo_baseos is present and LNXF is not latched.

BOOT_NORMAL_STOCK='sunxi_flash read 45000000 ${boot_partition};bootm 45000000'
SETARGS_STOCK='setenv bootargs console=${console} root=${mmc_root} rootwait init=${init} rdinit=${rdinit} loglevel=${loglevel} earlyprintk=${earlyprintk} initcall_debug=${initcall_debug} loglevel=${loglevel} partitions=${partitions} cma=${cma} gpt=1 rotpk_status=${rotpk_status} pstore_blk.blkdev=${blkoops_blkdev} pstore.update_ms=${pstore_update_ms}'
SETARGS_V1="$SETARGS_STOCK rcupdate.rcu_expedited=1 rcupdate.rcu_normal_after_boot=1 brd.rd_nr=1"
SETARGS_V2="$SETARGS_V1 slub_debug=-"
BO_BASEOS='setenv bootargs console=${console} root=/dev/mmcblk0p8 rootfstype=squashfs ro rootwait init=/init loglevel=1 partitions=${partitions} cma=${cma} gpt=1 rotpk_status=${rotpk_status} pstore_blk.blkdev=${blkoops_blkdev} pstore.update_ms=${pstore_update_ms} rcupdate.rcu_expedited=1 rcupdate.rcu_normal_after_boot=1 brd.rd_nr=1 slub_debug=- panic=5 androidboot.mode=normal;fdt addr ${fdtcontroladdr};fdt set /soc@03000000/ehci1-controller@0x05200000 status late;fdt set /soc@03000000/ohci1-controller@0x05200400 status late;fdt set /soc@03000000/sdmmc@04021000 status late;fdt set /soc@03000000/s_twi@0x07081400/pmu@34/powerkey@0 pmu_powkey_on_time <0>;sunxi_flash read 4007f800 ${boot_partition};bootm 4007f800'
BO_BASEOS_V200_RC='setenv bootargs console=${console} root=/dev/mmcblk0p8 rootfstype=squashfs ro rootwait init=/init loglevel=1 partitions=${partitions} cma=${cma} gpt=1 rotpk_status=${rotpk_status} pstore_blk.blkdev=${blkoops_blkdev} pstore.update_ms=${pstore_update_ms} rcupdate.rcu_expedited=1 rcupdate.rcu_normal_after_boot=1 brd.rd_nr=1 slub_debug=- panic=5 androidboot.mode=normal;fdt addr ${fdtcontroladdr};fdt set /soc@03000000/ehci1-controller@0x05200000 status late;fdt set /soc@03000000/ohci1-controller@0x05200400 status late;fdt set /soc@03000000/sdmmc@04021000 status late;sunxi_flash read 4007f800 ${boot_partition};bootm 4007f800'

env_get() { fw_printenv -n "$1" 2>/dev/null; }

env_state() {
	[ "$(env_get bootcmd)" = 'run setargs_nand boot_normal' ] &&
		[ "$(env_get boot_partition)" = boot ] &&
		[ "$(env_get boot_normal)" = "$BOOT_NORMAL_STOCK" ] || { echo unknown; return; }
	local l a bb bs
	l=$(env_get loglevel)
	a=$(env_get setargs_mmc)
	bb=$(env_get bo_baseos)
	bs=$(env_get bo_stock)
	if [ "$l" = 8 ] && [ "$a" = "$SETARGS_STOCK" ] && [ -z "$bb" ] && [ -z "$bs" ]; then
		echo stock
	elif [ "$l" = 1 ] && [ "$a" = "$SETARGS_V2" ] && [ "$bb" = "$BO_BASEOS" ] && [ -z "$bs" ]; then
		echo tweaked
	else
		case "$l" in 1|8) ;; *) echo unknown; return ;; esac
		case "$a" in "$SETARGS_STOCK"|"$SETARGS_V1"|"$SETARGS_V2") ;; *) echo unknown; return ;; esac
		if [ -n "$bb" ] && [ "$bb" != "$BO_BASEOS" ] && [ "$bb" != "$BO_BASEOS_V200_RC" ]; then echo unknown; return; fi
		echo partial
	fi
}

env_set() {
	if [ "$1" = tweaked ]; then
		[ "$(env_get boot_normal)" = "$BOOT_NORMAL_STOCK" ] || fw_setenv boot_normal "$BOOT_NORMAL_STOCK"
		[ -z "$(env_get bo_stock)" ] || fw_setenv bo_stock
		[ "$(env_get bo_baseos)" = "$BO_BASEOS" ] || fw_setenv bo_baseos "$BO_BASEOS"
		[ "$(env_get setargs_mmc)" = "$SETARGS_V2" ] || fw_setenv setargs_mmc "$SETARGS_V2"
		[ "$(env_get loglevel)" = 1 ] || fw_setenv loglevel 1
	else
		[ "$(env_get boot_normal)" = "$BOOT_NORMAL_STOCK" ] || fw_setenv boot_normal "$BOOT_NORMAL_STOCK"
		[ "$(env_get setargs_mmc)" = "$SETARGS_STOCK" ] || fw_setenv setargs_mmc "$SETARGS_STOCK"
		[ "$(env_get loglevel)" = 8 ] || fw_setenv loglevel 8
		[ -z "$(env_get bo_baseos)" ] || fw_setenv bo_baseos
		[ -z "$(env_get bo_stock)" ] || fw_setenv bo_stock
	fi
	[ "$(env_state)" = "$1" ] && log "U-Boot env: $1"
}

# ---- Legacy v1.x cleanup (restores /rom GPU driver, MainUI, and sdearly) ----
# v2.0.0 leaves /rom and /overlay untouched. If upgrading from v1.0.0/1.1.0/1.1.1,
# these helpers recognize v1.x edits as "partial" and cleanly restore factory files.

GPU=/rom/lib/modules/4.9.191/pvrsrvkm.ko
GPU_KEEP=$GPU.trimui
MAINUI=/usr/trimui/bin/MainUI
MAINUI_UPPER=/overlay/upper$MAINUI
MAINUI_MARK="# Startup Speeder Upper: TrimUI's MainUI is /rom$MAINUI; the lines after exec name the model."
SD_INIT=/etc/init.d/startup-speeder-sd
SD_LINK=/etc/rc.d/S00startup-speeder-sd
MOUNT_SCRIPT=/etc/hotplug.d/block/10-mount
LAUNCHER=/etc/init.d/runtrimui
BEGIN="# >>> Startup Speeder Upper"
END="# <<< Startup Speeder Upper"

gpu_v1_pins() {
	case "$MODEL" in
		TG3040) GPU_STOCK=ce2097f29c225e2b95333e15ed651b43552d8faa3a8c2cd41746227942544e12
			GPU_SMALL=ff92cd946170e9525cf1359953e073c154108cc55e08ad62f17be31d4e5c9d73 ;;
		TG4040) GPU_STOCK=5e01c1be38849b2e8bf78d429826c9ce554ab704fffb3bba32c794b78a1a9a8d
			GPU_SMALL=f5d1850623fa50899538e9a6f88d9efdffe9d18254b162c7220e6e79de4bddc2 ;;
	esac
}

has_block() { grep -q "^[[:space:]]*$BEGIN\$" "$1" 2>/dev/null; }

markers_ok() {
	awk -v b="$BEGIN" -v e="$END" '
		{ t = $0; gsub(/^[ \t]+|[ \t]+$/, "", t) }
		t == b { if (open) bad = 1; open = 1 }
		t == e { if (!open) bad = 1; open = 0 }
		END { exit (bad || open) }' "$1"
}

strip_block() {
	awk -v b="$BEGIN" -v e="$END" '
		{ t = $0; gsub(/^[ \t]+|[ \t]+$/, "", t) }
		t == b { skip = 1; next }
		t == e { skip = 0; next }
		!skip' "$1"
}

replace_file() {
	cat > "$1.new" && chmod 0755 "$1.new" && sh -n "$1.new" && sync && mv -f "$1.new" "$1" && sync
	local rc=$?; rm -f "$1.new"; return $rc
}

with_rom_rw() {
	local rc
	mount -o remount,rw /rom || return 1
	"$@"; rc=$?
	sync
	echo 2 > /proc/sys/vm/drop_caches
	mount -o remount,ro /rom || log "/rom stays writable until the restart"
	return $rc
}

gpu_restore_file() { mv -f "$GPU_KEEP" "$GPU"; }
gpu_tidy_files() { rm -f "$GPU_KEEP" "$GPU.new"; }

legacy_state() {
	local now dirty=0
	now=$(sha "$GPU")
	if [ "$now" = "$GPU_STOCK" ]; then
		[ -e "$GPU_KEEP" ] || [ -e "$GPU.new" ] && dirty=1
	elif [ -n "$GPU_SMALL" ] && [ "$now" = "$GPU_SMALL" ] && [ "$(sha "$GPU_KEEP")" = "$GPU_STOCK" ]; then
		dirty=1
	else
		echo unknown; return
	fi

	if [ -e "$MAINUI_UPPER" ]; then
		if grep -qF "$MAINUI_MARK" "$MAINUI_UPPER" 2>/dev/null; then
			dirty=1
		else
			echo unknown; return
		fi
	fi

	if [ -e "$SD_INIT" ] || [ -L "$SD_LINK" ] || has_block "$MOUNT_SCRIPT" || has_block "$LAUNCHER"; then
		if [ -f "$MOUNT_SCRIPT" ] && [ -f "$LAUNCHER" ] && markers_ok "$MOUNT_SCRIPT" && markers_ok "$LAUNCHER"; then
			dirty=1
		else
			echo unknown; return
		fi
	fi

	if [ $dirty = 1 ]; then echo partial; else echo clean; fi
}

legacy_clean() {
	local now rc=0
	now=$(sha "$GPU")
	if [ -n "$GPU_SMALL" ] && [ "$now" = "$GPU_SMALL" ] && [ "$(sha "$GPU_KEEP")" = "$GPU_STOCK" ]; then
		with_rom_rw gpu_restore_file || rc=1
	fi
	if [ "$(sha "$GPU")" = "$GPU_STOCK" ] && { [ -e "$GPU_KEEP" ] || [ -e "$GPU.new" ]; }; then
		with_rom_rw gpu_tidy_files || rc=1
	fi
	if [ -e "$MAINUI_UPPER" ] && grep -qF "$MAINUI_MARK" "$MAINUI_UPPER" 2>/dev/null; then
		rm -f "$MAINUI_UPPER" && sync || rc=1
	fi
	if [ -e "$SD_INIT" ] || [ -L "$SD_LINK" ]; then
		rm -f "$SD_LINK" "$SD_INIT" && sync || rc=1
	fi
	if has_block "$MOUNT_SCRIPT"; then
		strip_block "$MOUNT_SCRIPT" > "$TMP/mount" && replace_file "$MOUNT_SCRIPT" < "$TMP/mount" || rc=1
	fi
	if has_block "$LAUNCHER"; then
		strip_block "$LAUNCHER" > "$TMP/launcher" && replace_file "$LAUNCHER" < "$TMP/launcher" || rc=1
	fi
	[ $rc = 0 ] && [ "$(legacy_state)" = clean ] && log "legacy v1 cleanup: clean"
	return $rc
}

# ---- the whole set ------------------------------------------------------------

prepare() {
	WHY=""
	rm -rf "$TMP" && mkdir -p "$TMP" "$(dirname "$LOG")" || { WHY="no room in /tmp"; return 1; }
	case "$MODEL" in TG3040|TG4040) ;; *) WHY="model $MODEL"; return 1 ;; esac
	gpu_v1_pins
	pkg_prepare || { WHY="boot package"; return 1; }
	b0_prepare || { WHY="boot0"; return 1; }
	p8_prepare || { WHY="p8 partition"; return 1; }
}

# Five words: pkg b0 p8 env legacy
parts() { echo "$(pkg_state) $(b0_state) $(p8_state) $(env_state) $(legacy_state)"; }

phase() { sed -n 's/^phase=//p' $STATE 2>/dev/null; }
field() { sed -n "s/^$1=//p" $STATE 2>/dev/null; }
boot_id() { cat /proc/sys/kernel/random/boot_id 2>/dev/null; }
trial_started() { [ "$(field boot)" != "$(boot_id)" ]; }
web_trial() { [ "$(field via)" = web ]; }
set_state() { # phase, before, after, [boot id of the install, web or pak]
	printf 'phase=%s\nbefore=%s\nafter=%s\nboot=%s\nvia=%s\n' "$1" "$2" "$3" "$4" "$5" > $STATE.new && sync && mv -f $STATE.new $STATE && sync
}

cmd_state() {
	[ "$(phase)" = undo ] && { echo undo; return; }
	prepare || { echo "unknown $WHY"; return; }
	p=$(parts)
	case " $p " in *" unknown "*) echo "unknown $p"; return ;; esac
	case "$p" in
		"tweaked tweaked tweaked tweaked clean")
			if [ "$(phase)" != trial ]; then echo fast
			elif ! trial_started; then echo restart
			elif fallback_tripped; then echo undo
			else echo trial; fi ;;
		"stock stock stock stock clean") echo stock ;;
		*) echo partial ;;
	esac
}

cmd_time() {
	pre=$("$PAK_DIR/bin/bootclock" 2>/dev/null) || return 0
	case "$pre" in "" | *[!0-9]*) return 0 ;; esac
	start=""
	pids=$(pidof keymon.elf) || pids=$(pidof MainUI)
	for pid in $pids; do
		t=$(cut -d' ' -f22 "/proc/$pid/stat" 2>/dev/null)
		[ -n "$t" ] && { [ -z "$start" ] || [ "$t" -lt "$start" ]; } && start=$t
	done
	[ -n "$start" ] || return 0
	ms=$((pre + start * 10))
	[ $ms -gt 500 ] && [ $ms -lt 60000 ] && echo $ms
}

apply_all() { # stock or tweaked, in a safe order
	if [ "$1" = tweaked ]; then
		legacy_clean && p8_set tweaked && env_set tweaked && b0_set tweaked && pkg_set tweaked && clear_latches
	else
		local rc=0
		[ "$(pkg_state)" = stock ] || pkg_set stock || rc=1
		[ "$(b0_state)" = stock ] || b0_set stock || rc=1
		[ "$(env_state)" = stock ] || env_set stock || rc=1
		[ "$(p8_state)" = stock ] || p8_set stock || rc=1
		[ "$(legacy_state)" = clean ] || legacy_clean || rc=1
		clear_latches
		return $rc
	fi
}

write_hook() {
	mkdir -p "$(dirname "$HOOK")" && cat > "$HOOK.new" <<EOF && chmod 0755 "$HOOK.new" && mv -f "$HOOK.new" "$HOOK" && sync
#!/bin/sh
# Startup Speeder Upper: after the first faster startup, asks whether to keep it.
# Removes itself once answered. Without an answer, everything goes back to stock.
[ -x "$PAK_DIR/speeder.sh" ] && exec "$PAK_DIR/speeder.sh" boot
EOF
}

# ---- trial timer for web installs ---------------------------------------------

KIT=/etc/startup-speeder-upper.d
WATCH_INIT=/etc/init.d/startup-speeder-trial
WATCH_LINK=/etc/rc.d/S98startup-speeder-trial
WATCH_SECS=120
WATCH_PID=/tmp/startup-speeder-upper.watch

watch_install() {
	rm -rf "$KIT.new" && mkdir -p "$KIT.new/bin" "$KIT.new/data/$MODEL" &&
		cp "$PAK_DIR/speeder.sh" "$KIT.new/speeder.sh" && chmod 0755 "$KIT.new/speeder.sh" &&
		cp "$REPACK" "$KIT.new/bin/repack_pkg" && chmod 0755 "$KIT.new/bin/repack_pkg" &&
		cp "$DATA/pkg.meta" "$DATA/prod_fast.bin" "$DATA/p8.meta" "$KIT.new/data/$MODEL/" &&
		cat > "$WATCH_INIT.new" <<EOF && chmod 0755 "$WATCH_INIT.new" && sh -n "$WATCH_INIT.new" && sync || return 1
#!/bin/sh /etc/rc.common
# Startup Speeder Upper: after a web install, puts everything back unless the
# web page says to keep the changes. Removes itself once that is settled.
START=98

start() {
	for kit in $KIT $KIT.old; do
		[ -x \$kit/speeder.sh ] || continue
		\$kit/speeder.sh watch < /dev/null > /dev/null 2>&1 9>&- &
		break
	done
}
EOF
	mv -f "$WATCH_INIT.new" "$WATCH_INIT" && ln -sf ../init.d/startup-speeder-trial "$WATCH_LINK" && sync || return 1
	if [ -e "$KIT" ]; then rm -rf "$KIT.old" && mv "$KIT" "$KIT.old" || return 1; fi
	mv "$KIT.new" "$KIT" && sync && rm -rf "$KIT.old" && sync
}

watch_remove() { rm -rf "$WATCH_LINK" "$WATCH_INIT" "$WATCH_INIT.new" "$KIT" "$KIT.new" "$KIT.old"; sync; }
watch_present() { [ -L "$WATCH_LINK" ] || [ -e "$WATCH_INIT" ] || [ -e "$KIT" ] || [ -e "$KIT.old" ]; }

uptime_s() { cut -d. -f1 /proc/uptime; }

cmd_left() {
	[ "$(phase)" = trial ] && web_trial && kill -0 "$(cat "$WATCH_PID" 2>/dev/null)" 2>/dev/null || return 0
	left=$((WATCH_SECS - $(uptime_s)))
	[ $left -gt 0 ] && echo $left || echo 0
}

cmd_watch() {
	case "$(phase)" in
		undo | trial) ;;
		*) watch_remove; return 0 ;;
	esac
	echo $$ > "$WATCH_PID"
	while [ "$(phase)" = trial ] && web_trial && trial_started && ! fallback_tripped && [ "$(uptime_s)" -lt $WATCH_SECS ]; do
		sleep 2
	done
	while ! lock; do
		sleep 2
		case "$(phase)" in undo | trial) ;; *) return 0 ;; esac
	done
	case "$(phase)" in
		trial)
			web_trial || { watch_remove; return 0; }
			trial_started || return 0
			if fallback_tripped; then
				log "fallback latch tripped during trial; reverting"
			else
				log "no answer $WATCH_SECS s after the startup"
			fi ;;
		undo) ;;
		*) return 0 ;;
	esac
	cmd_remove
	case $? in
		0) restart ;;
		2) return 1 ;;
	esac
	watch_remove
	! watch_present && [ "$(pkg_state):$(b0_state)" = stock:stock ] && restart
}

# ---- one change at a time -----------------------------------------------------

LOCKED=""
lock() {
	[ -n "$LOCKED" ] && return 0
	true >> $LOCK 2>/dev/null || return 1
	exec 9>> $LOCK
	flock -n 9 || { exec 9>&-; return 1; }
	LOCKED=1
}

locked() {
	lock && return 0
	echo "busy: another Startup Speeder Upper is at work" >&2
	return 3
}

cmd_install() {
	prepare || { fail "not a system I know: $WHY"; return 1; }
	[ "$(p8_state)" = tweaked ] || { [ -f "$DATA/p8-baseos.sqfs" ] && [ "$(sha "$DATA/p8-baseos.sqfs")" = "$P8_SHA" ]; } || { fail "missing or corrupt p8-baseos.sqfs"; return 1; }
	case " $(parts) " in *" unknown "*) fail "not a system I know: $(parts)"; return 1 ;; esac
	prior=$1
	old_before=$(field before)
	case "$old_before" in
		"" | *[!0-9]*) ;;
		*)
			case "$prior" in
				"" | *[!0-9]*) prior=$old_before ;;
				*) [ "$old_before" -gt "$prior" ] && prior=$old_before ;;
			esac ;;
	esac
	log "install v2.0.2 on $MODEL, prior startup ${prior:-unknown} ms"
	via=pak; [ "$2" = web ] && via=web
	{ if [ "$via" = web ]; then watch_install; else write_hook; fi; } && set_state trial "$prior" "" "$(boot_id)" "$via" || {
		fail "could not write the trial state; putting everything back"
		cmd_remove
		return 1
	}
	if [ "$via" = web ]; then rm -f "$HOOK"; else watch_remove; fi
	if apply_all tweaked; then
		log "installed: $(parts)"
		return 0
	fi
	fail "install stopped: $(parts); putting everything back"
	cmd_remove
	return 1
}

cmd_keep() {
	[ "$(phase)" = trial ] || { fail "no trial to keep: the changes were already put back"; return 1; }
	trial_started || { fail "restart first: it has not started with the changes yet"; return 1; }
	if fallback_tripped; then
		fail "fallback latch tripped during trial; cannot keep"; return 1
	fi
	if web_trial && [ "$(uptime_s)" -ge $WATCH_SECS ]; then
		fail "too late: the trial's time is up"; return 1
	fi
	prepare && [ "$(parts)" = "tweaked tweaked tweaked tweaked clean" ] ||
		{ fail "not every change is in place: $(parts)"; return 1; }
	set_state kept "$(field before)" "$1" || { fail "could not record the answer"; return 1; }
	rm -f "$HOOK"; watch_remove
	log "kept, startup ${1:-unknown} ms"
	return 0
}

cmd_remove() {
	if [ -f $STATE ] && ! set_state undo "$(field before)" "$(field after)"; then
		fail "could not record the undo"; return 2
	fi
	prepare || { fail "not a system I know: $WHY"; return 2; }
	if apply_all stock; then
		rm -f $STATE "$HOOK"; watch_remove
		if [ -e $STATE ] || [ -e "$HOOK" ] || watch_present; then
			fail "everything is back, but the tool's own files could not be deleted"; return 1
		fi
		log "removed: $(parts)"
		return 0
	fi
	fail "could not put everything back: $(parts)"
	return 1
}

restart() {
	sync
	{ [ -x "$SYSTEM_PATH/bin/reboot_next" ] && "$SYSTEM_PATH/bin/reboot_next"; } || reboot
	exit 0
}

cmd_boot() {
	lock || return 0
	# shellcheck source=ui.sh
	. "$PAK_DIR/ui.sh"
	case "$(phase)" in
		undo) undo_and_restart "Putting everything back..."; return 0 ;;
		trial) ;;
		*)
			rm -f "$HOOK"; sync; return 0 ;;
	esac
	web_trial && { rm -f "$HOOK"; sync; return 0; }
	[ "$(cmd_state)" = trial ] || { undo_and_restart "Putting everything back..."; return 0; }
	ms=$(cmd_time)
	killall -9 show2.elf 2>/dev/null
	if ask "$(keep_question "$ms")" 15; then
		cmd_keep "$ms"
		return 0
	fi
	undo_and_restart "No worries, putting everything back..."
}

undo_and_restart() {
	busy "$1"
	cmd_remove
	local rc=$?
	unbusy
	[ $rc = 0 ] && restart
	if [ $rc = 2 ]; then
		tell "Could not put things back just now.\nIt will try again at the next startup." 10
		return 0
	fi
	rm -f "$HOOK"; sync
	tell "Not everything could be put back.\nOpen Startup Speeder Upper to try again." 10
	[ ! -e "$HOOK" ] && [ "$(pkg_state):$(b0_state)" = stock:stock ] && restart
}

trap 'rm -rf "$TMP"' EXIT
case "$1" in install | keep | remove | restart | watch) trap '' HUP ;; esac

case "$1" in
	state) cmd_state ;;
	time) cmd_time ;;
	install) locked && cmd_install "$2" "$3" ;;
	keep) locked && cmd_keep "$2" ;;
	remove) locked && cmd_remove ;;
	boot) cmd_boot ;;
	watch) cmd_watch ;;
	left) cmd_left ;;
	restart) restart < /dev/null > /dev/null 2>&1 ;;
	field) field "$2" ;;
	*) echo "usage: speeder.sh state|time|install MS [web]|keep [MS]|remove|boot|watch|left|restart" >&2; exit 2 ;;
esac
