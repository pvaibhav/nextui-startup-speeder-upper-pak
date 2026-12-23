# How it works

A stock TrimUI A133P handheld (Brick, Brick Hammer, Brick Pro, or Smart Pro)
spends about 15 seconds starting up. v2.0.0 cuts that to about 2.4 seconds
(measured on Brick Hammer from power-on to `keymon.elf`) while keeping the
unmodified TrimUI Linux kernel, leaving `/rom` and `/overlay` untouched, and
remaining transparent to NextUI, MinUI, Spruce, CrossMix, and TrimUI's own
`MainUI`.

## The tweaks

### Pre-Linux (boot0 and boot package)

| Part | Change | Effect |
|---|---|---|
| boot0 | Header byte `0x34` from 8 to 0 (serial output off) | ~150 ms saved |
| U-Boot DTB | `burn_key=0`, `debug_mode=0` | ~1.2 s saved (3.7 s over USB) |
| U-Boot early MMU | Enables L1/L2 cache and cached DRAM stack during `board_init_f` and BSS clear | ~270 ms saved |
| U-Boot FDT index | Single-pass DTB node, alias and phandle index plus empty Ethernet-alias bypass | ~110 ms saved |
| U-Boot panel & preload | Skips second panel power cycle on positively identified `jd9168` panels (`TG3040`/`TG4040`), trims reset-low (`120->10 ms`) and post-DISPON waits (`TG3040`/`TG4040`, matching v1.1.1), and overlaps reading `boot.img` directly to `0x4007f800` during existing panel waits | ~350 ms saved |
| U-Boot eMMC & `p7` | Skips redundant `mmc_exit` CMD1 retry and skips FAT listing on non-FAT `private` (`p7`) | ~50 ms saved |

### Kernel and userspace (`p8` BaseOS-for-Stock)

| Part | Change | Effect |
|---|---|---|
| Kernel cmdline | `loglevel=1 rcupdate.rcu_expedited=1 rcupdate.rcu_normal_after_boot=1 brd.rd_nr=1 slub_debug=- panic=5` | ~3.7 s saved (`slub_debug=-` alone saves ~1.25 s) |
| Deferred DT nodes | Marks `ehci1`, `ohci1` and `sdc1` (Wi-Fi SDIO) as `status="late"` at boot; tiny kernel modules start them in background right after handoff | ~110 ms saved |
| `p8` static C PID 1 | Raw 1.04 MiB LZ4 squashfs in TrimUI's unused `recovery` (`p8`) partition mounts `/rom` (`p5`), `/overlay` (`p6`), `/mnt/UDISK` (`p10`), `/mnt/SDCARD` (with exFAT bitmap prefetch), and stripped `pvrsrvkm.ko` + `dc_sunxi.ko` in parallel, then pivots into TrimUI's stock rootfs and starts your frontend | ~1.2 s saved |
| Background Tina services | Starts `ubusd`, `procd-child`, `procd-child -h /etc/hotplug.json`, `adbd`, `xradio` Wi-Fi, USB1 host, `udev`, `dbus`, `network`, `hciattach`, `mtp`, `sysntpd`, `cron`, and restores per-model `fstab` `sync` options after handoff | Background services ready |

## Safety nets

- **Pinned hashes and bounds checks.** The installer verifies the exact model,
  TrimUI's backup boot package at sector 24576, the repacked package hash, the
  `p8` partition capacity and factory placeholder header, and that the primary
  package at sector 32800 ends well before partition 1. Unknown firmware or a
  non-empty `recovery` partition is left alone.
- **Backups stay stock.** Only primaries are written: `boot0` at sector 16 and
  `boot_package` at sector 32800 (written body-first, header-last). Backups at
  sectors 256 and 24576 are never touched.
- **Hardware watchdog and physical escape hatch.** The appended ARM selector
  checks Vol+ / Vol- (`PD20`/`PD21` on `TG3040`/`TG4040`; LRADC on `TG5040`),
  work mode, storage type, DRAM size, RTC reboot flags, and every patch site
  before arming a 16 s hardware watchdog and latching `PEND` in `RTC_GPR7`. A
  watchdog reset latches `FAIL` and falls back to unmodified stock U-Boot.
  Holding Vol+ or Vol- always boots unmodified stock with no watchdog and
  clears all fallback latches, keeping vendor eMMC reflash safe.
- **Persistent `p8` boot-loop guard.** `boot_normal` stays at TrimUI's factory
  value, so every stock U-Boot path (watchdog `FAIL` latch, Vol+ / Vol- or
  LRADC held, sector-24576 fallback, or a power cut mid-install) boots
  unmodified stock `p5` Linux. When patched U-Boot runs normally and `bo_baseos`
  is set, it redirects `bootcmd` to `bo_baseos`, disarms the watchdog, clears
  `RTC_GPR7`, and writes `LNX1` to `RTC_GPR5`. `p8`'s `/init` pins itself in
  RAM (`mlockall`) and clears `RTC_GPR5` only after passing a 5 s health check
  (real `p6` overlay mounted, GPU render node present, frontend alive) or on
  clean shutdown. If `p8` ever panics (`panic=5`) or fails a mount/GPU check,
  the next boot latches `LNXF` and passes unmodified `boot_normal` through to
  stock `p5` Linux.
- **Trial with automatic revert.** First startup after install is a trial
  (15 s on NextUI, 120 s on the web installer). If a fallback latch tripped
  during the trial or no confirmation arrives, everything reverts to factory
  stock automatically.
- **Exact undo.** `boot_package` and `boot0` are restored from TrimUI's
  backups, U-Boot environment is restored to TrimUI's factory values, `p8` is
  restored to TrimUI's `"recovery part not used!\n"` header with trailing blocks
  zeroed, and any legacy v1.x `/rom` or `/overlay` files are cleaned up.

## Measuring the startup

`bin/bootclock` compares the ARM counter (`cntvct_el0`, running since power-on)
with Linux's `CLOCK_MONOTONIC_RAW`. Their difference is the pre-Linux time.
Adding the kernel start time of `keymon.elf` (NextUI) or `MainUI` (TrimUI stock
OS) gives the total power-on to frontend startup time.

## What goes where

On the SD card (NextUI pak only; web installer touches nothing on the card):

| Path on the SD card | What it is |
|---|---|
| `Tools/tg5040/Startup Speeder Upper.pak/` | the tool itself |
| `.userdata/tg5040/.hooks/boot.d/startup-speeder-upper.sync.sh` | temporary "Keep the changes?" trial hook |
| `.userdata/tg5040/logs/Startup Speeder Upper.txt` | change log |

On internal storage:

| Location | What it is |
|---|---|
| Sector 16 (`boot0` primary) | silent `boot0` (backup at 256 untouched) |
| Sector 32800 (`boot_package` primary) | stock U-Boot + appended selector/hooks (backup at 24576 untouched) |
| `env` / `env-redund` | `bo_baseos`, `loglevel`, `setargs_mmc` (`boot_normal` stays factory stock) |
| `/dev/mmcblk0p8` (`recovery`) | 1.04 MiB LZ4 `p8-baseos.sqfs` |
| `/etc/startup-speeder-upper` | trial/kept state and recorded before/after times |
| `/etc/init.d/startup-speeder-trial`, `/etc/rc.d/S98startup-speeder-trial`, `/etc/startup-speeder-upper.d/` | temporary web-installer trial timer (removed once kept or undone) |
