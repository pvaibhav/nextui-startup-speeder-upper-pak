# Third-party files in this pak

- `bin/minui-presenter`: minui-presenter 0.14.0 by Jose Diaz-Gonzalez,
  MIT License, https://github.com/josegonzalez/minui-presenter. The release
  build `minui-presenter-tg5040-nextui`, unchanged.
- `data/*/p8-baseos.sqfs` embeds:
  - `pvrsrvkm.ko` and `dc_sunxi.ko`: PowerVR GPU and sunxi display controller
    drivers from TrimUI's v1.1.1 firmware for each model (Imagination
    Technologies / Allwinner, dual MIT/GPLv2 and GPLv2), with debug sections
    removed. Their code, data and symbols are unchanged.
  - `sbin/procd-child`: static build of OpenWrt's `procd` (GPLv2), `ubus`
    (LGPLv2.1), `libubox` (ISC/BSD), and `json-c` (MIT), built from upstream
    2016 sources with three small patches in `src/p8/build_procd_child.sh`.
  - `a133_late_usb.ko` and `a133_late_sdc1.ko`: small GPLv2 kernel modules
    built from `src/p8/` to start deferred USB1 and SDIO controllers after
    frontend handoff.
