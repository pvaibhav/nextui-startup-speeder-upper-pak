#!/usr/bin/env python3
"""Build, statically verify (Capstone), emulate (18-path strict-alignment ARMv7 MMU-off),
and emit data/<MODEL>/{prod_fast.bin,pkg.meta} for TG3040, TG4040, and TG5040.

Usage:
  python3 tools/gen-prelinux.py TG3040 path/to/boot_package.fex
  python3 tools/gen-prelinux.py TG4040 path/to/boot_package.fex
  python3 tools/gen-prelinux.py TG5040 path/to/boot_package.fex
"""
import hashlib
import struct
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
PRELINUX_SRC = REPO / "src" / "prelinux"
BUILD_ROOT = REPO / "build" / "prelinux"

BOOT_IMG = "baseos-h700-boot:3a5c24137bff"
CAPSTONE_IMG = "brickfw-tools:local2"

BASE = 0x4A000000
PAYLOAD_SIZE = 0x4000
ARM_VENEER_BASE = 0x4A000558
VENEER_BASE = 0x4A000560
STAMP = 0x5F0A6C39

MODELS = {
    "TG3040": {
        "stock_pkg_sha": "9e3ae29b54a8c87f73b8168764cc24a3f77a9aa7a8873721c3122937aaad5a31",
        "stock_ub_sha":  "085d7b05ee239373ec60278522766c9d320399f16b37407a9d4d3623261b6020",
        "uboot_size": 0xC0000,
        "vol_gpio_pd": 1,
        "has_jd9168": 1,
        "pwr_wait_ms": 50,
        "prefix_secs": 0x1800,       # 3.0 MiB inside 50 ms rail wait
        "pwr_wait_tail": False,      # bl at 0x4a0268b4
        "syms": {
            "t_inv_dcache_all":         0x4A000B9C,
            "ADDR_CLEANUP_BEFORE_LINUX":0x4A000C7C,
            "t_memset":                 0x4A000FE0,
            "a_relocate_code":          0x4A00136C,
            "ADDR_SHUTDOWN_PRE":        0x4A0028CA,
            "ADDR_CERT_LEN":            0x4A002980,
            "ADDR_PART_BY_NAME":        0x4A004264,
            "ADDR_POWER_CHECK_FN":      0x4A005CB0,
            "ADDR_FLASH_HIT_RET":       0x4A00A35E,
            "ADDR_ENV_SET":             0x4A00CB14,
            "ADDR_ENV_GET":             0x4A00CDEC,
            "t_board_init_f":           0x4A00D61C,
            "ADDR_ETH_FIXUP_FN":        0x4A00E610,
            "ADDR_ANDROID_END":         0x4A010C88,
            "ADDR_RUN_COMMAND":         0x4A01138C,
            "ADDR_BLK_GET_DEV":         0x4A0161A4,
            "ADDR_LCD_POWER_OFF":       0x4A025C82,
            "ADDR_FDT_CHK":             0x4A05C1F8,
            "ADDR_FDT_NEXT_NODE":       0x4A05C368,
            "ADDR_FDT_FIRST_PROP":      0x4A05D3A0,
            "ADDR_FDT_NEXT_PROP":       0x4A05D3B8,
            "ADDR_FDT_GET_PH":          0x4A05D4F0,
            "ADDR_FDT_PATH_LEN":        0x4A05D5A0,
            "ADDR_FDT_MEMMOVE":         0x4A05F03A,
        },
        "hooks": {
            "boot_jump_clear":   0x4A00151E,
            "power_check_call":  0x4A002768,
            "autoupd_vol":       0x4A00282C,
            "shutdown_hook":     0x4A0028F6,
            "autoupd_rtc":       0x4A002FBC,
            "update_bootcmd":    0x4A00306C,
            "uli_p7_guard":      0x4A004E9A,
            "flash_preload_hit": 0x4A00A4D6,
            "eth_alias_guard":   0x4A011152,
            "mark_jd9168":       0x4A026738,
            "skip_cycle2_jd":    0x4A026668,
            "pwr_wait_overlap":  0x4A0268B4,
            "slpout_overlap":    0x4A02668A,
            "fdt_splice_inval":  0x4A05C5D0,
            "fdt_open_inval":    0x4A05C66A,
            "fdt_path_index":    0x4A05D62C,
            "fdt_phandle_index": 0x4A05D7B2,
        },
        "inline_patches": [
            (0x4A00F772, 2, 0xD201, 0xBF00, "su_quiet_pr_msg"),
            (0x4A0268D2, 2, 0x2078, 0x200A, "su_rst_low_10ms"),
            (0x4A09F0F4, 2, 0x0032, 0x000A, "su_jd_dispon_10ms"),
            (0x4A01868A, 2, 0x68E3, 0xE020, "mmc_exit_skip_cmd1"),
            (0x4A025DE6, 2, 0x220A, 0x2200, "step0_dly_0"),
            (0x4A0268E2, 2, 0x2014, 0x201E, "step0_end_30ms"),
        ],
    },
    "TG4040": {
        "stock_pkg_sha": "7e537bca7e5141d4536561d1041b869330f6d26f89d4c8c96ba26079c19c1aa2",
        "stock_ub_sha":  "1375a42088d35877df3aaaaf9bf1284abd864f8c44d069453f566dbdbb6e1856",
        "uboot_size": 0xC4000,
        "vol_gpio_pd": 1,
        "has_jd9168": 1,
        "pwr_wait_ms": 30,
        "prefix_secs": 0x1200,       # 2.25 MiB inside 30 ms post-reset tail wait
        "pwr_wait_tail": True,       # b.w at 0x4a026914
        "syms": {
            "t_inv_dcache_all":         0x4A000B9C,
            "ADDR_CLEANUP_BEFORE_LINUX":0x4A000C7C,
            "t_memset":                 0x4A000FE0,
            "a_relocate_code":          0x4A00136C,
            "ADDR_SHUTDOWN_PRE":        0x4A0028CA,
            "ADDR_CERT_LEN":            0x4A002980,
            "ADDR_PART_BY_NAME":        0x4A004264,
            "ADDR_POWER_CHECK_FN":      0x4A005CB0,
            "ADDR_FLASH_HIT_RET":       0x4A00A35E,
            "ADDR_ENV_SET":             0x4A00CB14,
            "ADDR_ENV_GET":             0x4A00CDEC,
            "t_board_init_f":           0x4A00D61C,
            "ADDR_ETH_FIXUP_FN":        0x4A00E610,
            "ADDR_ANDROID_END":         0x4A010C88,
            "ADDR_RUN_COMMAND":         0x4A01138C,
            "ADDR_BLK_GET_DEV":         0x4A0161A4,
            "ADDR_LCD_POWER_OFF":       0x4A025C82,
            "ADDR_FDT_CHK":             0x4A05C228,
            "ADDR_FDT_NEXT_NODE":       0x4A05C398,
            "ADDR_FDT_FIRST_PROP":      0x4A05D3D0,
            "ADDR_FDT_NEXT_PROP":       0x4A05D3E8,
            "ADDR_FDT_GET_PH":          0x4A05D520,
            "ADDR_FDT_PATH_LEN":        0x4A05D5D0,
            "ADDR_FDT_MEMMOVE":         0x4A05F06A,
        },
        "hooks": {
            "boot_jump_clear":   0x4A00151E,
            "power_check_call":  0x4A002768,
            "autoupd_vol":       0x4A00282C,
            "shutdown_hook":     0x4A0028F6,
            "autoupd_rtc":       0x4A002FBC,
            "update_bootcmd":    0x4A00306C,
            "uli_p7_guard":      0x4A004E9A,
            "flash_preload_hit": 0x4A00A4D6,
            "eth_alias_guard":   0x4A011152,
            "mark_jd9168":       0x4A026734,
            "skip_cycle2_jd":    0x4A026670,
            "pwr_wait_overlap":  0x4A026914,
            "slpout_overlap":    0x4A026692,
            "fdt_splice_inval":  0x4A05C600,
            "fdt_open_inval":    0x4A05C69A,
            "fdt_path_index":    0x4A05D65C,
            "fdt_phandle_index": 0x4A05D7E2,
        },
        "inline_patches": [
            (0x4A00F772, 2, 0xD201, 0xBF00, "su_quiet_pr_msg"),
            (0x4A0268FE, 2, 0x2078, 0x200A, "su_rst_low_10ms"),
            (0x4A0A207C, 2, 0x0032, 0x000A, "su_jd_dispon_10ms"),
            (0x4A0A177C, 2, 0x00FA, 0x000A, "su_gh_dispon_10ms"),
            (0x4A01868A, 2, 0x68E3, 0xE020, "mmc_exit_skip_cmd1"),
            (0x4A025DE6, 2, 0x220A, 0x2200, "step0_dly_0"),
            (0x4A02690E, 2, 0x2014, 0x201E, "step0_end_30ms"),
        ],
    },
    "TG5040": {
        "stock_pkg_sha": "c2d768ee71e722f4f6fabd766a1115f83f01d24f6c098c191a4bf6e9ee392c07",
        "stock_ub_sha":  "b726c82c7d0919ebd2e9bbad8c3e5877efdc54929d119c65b75539cd007cb746",
        "uboot_size": 0xC4000,
        "vol_gpio_pd": 0,            # Smart Pro uses LRADC for Vol-
        "has_jd9168": 0,             # Smart Pro has NO jd9168; keep full stock panel cycle & timings!
        "pwr_wait_ms": 50,
        "prefix_secs": 0x1800,       # 3.0 MiB inside unmodified 50 ms rail wait
        "pwr_wait_tail": False,      # bl at 0x4a026844
        "syms": {
            "t_inv_dcache_all":         0x4A000B9C,
            "ADDR_CLEANUP_BEFORE_LINUX":0x4A000C7C,
            "t_memset":                 0x4A000FE0,
            "a_relocate_code":          0x4A00136C,
            "ADDR_SHUTDOWN_PRE":        0x4A002832,
            "ADDR_CERT_LEN":            0x4A0028E8,
            "ADDR_PART_BY_NAME":        0x4A0041CC,
            "ADDR_POWER_CHECK_FN":      0x4A005C18,
            "ADDR_FLASH_HIT_RET":       0x4A00A2C6,
            "ADDR_ENV_SET":             0x4A00CA7C,
            "ADDR_ENV_GET":             0x4A00CD54,
            "t_board_init_f":           0x4A00D584,
            "ADDR_ETH_FIXUP_FN":        0x4A00E578,
            "ADDR_ANDROID_END":         0x4A010BF0,
            "ADDR_RUN_COMMAND":         0x4A0112F4,
            "ADDR_BLK_GET_DEV":         0x4A01610C,
            "ADDR_LCD_POWER_OFF":       0x4A025BEA,
            "ADDR_FDT_CHK":             0x4A05C1DC,
            "ADDR_FDT_NEXT_NODE":       0x4A05C34C,
            "ADDR_FDT_FIRST_PROP":      0x4A05D384,
            "ADDR_FDT_NEXT_PROP":       0x4A05D39C,
            "ADDR_FDT_GET_PH":          0x4A05D4D4,
            "ADDR_FDT_PATH_LEN":        0x4A05D584,
            "ADDR_FDT_MEMMOVE":         0x4A05F01E,
        },
        "hooks": {
            "boot_jump_clear":   0x4A00151E,
            "power_check_call":  0x4A002718,
            "autoupd_vol":       0x4A002794,
            "shutdown_hook":     0x4A00285E,
            "autoupd_rtc":       0x4A002F24,
            "update_bootcmd":    0x4A002FD4,
            "uli_p7_guard":      0x4A004E02,
            "flash_preload_hit": 0x4A00A43E,
            "eth_alias_guard":   0x4A0110BA,
            "pwr_wait_overlap":  0x4A026844,
            "slpout_overlap":    0x4A0265FA,
            "fdt_splice_inval":  0x4A05C5B4,
            "fdt_open_inval":    0x4A05C64E,
            "fdt_path_index":    0x4A05D610,
            "fdt_phandle_index": 0x4A05D796,
        },
        "inline_patches": [
            (0x4A00F6DA, 2, 0xD201, 0xBF00, "su_quiet_pr_msg"),
            (0x4A0185F2, 2, 0x68E3, 0xE020, "mmc_exit_skip_cmd1"),
            (0x4A025D4E, 2, 0x220A, 0x2200, "step0_dly_0"),
            (0x4A026872, 2, 0x2014, 0x201E, "step0_end_30ms"),
        ],
    },
}


def sunxi_sum(buf: bytes, sum_off: int) -> int:
    assert len(buf) % 4 == 0
    words = struct.unpack(f"<{len(buf)//4}I", buf)
    return (sum(words) - words[sum_off // 4] + STAMP) & 0xFFFFFFFF


def read_elf32_syms(path: Path) -> dict:
    data = path.read_bytes()
    e_shoff, = struct.unpack_from("<I", data, 32)
    e_shentsize, e_shnum = struct.unpack_from("<HH", data, 46)
    shdrs = [struct.unpack_from("<10I", data, e_shoff + i * e_shentsize) for i in range(e_shnum)]
    syms = {}
    for sh in shdrs:
        if sh[1] == 2:
            strtab = data[shdrs[sh[6]][4]:shdrs[sh[6]][4] + shdrs[sh[6]][5]]
            for off in range(sh[4], sh[4] + sh[5], sh[9]):
                st_name, st_value = struct.unpack_from("<II", data, off)
                if st_name:
                    syms[strtab[st_name:strtab.find(b"\x00", st_name)].decode()] = st_value
    return syms


def encode_arm_branch(src: int, dst: int, link: bool = True) -> int:
    diff = dst - (src + 8)
    assert (diff & 3) == 0 and -(1 << 25) <= diff < (1 << 25)
    return (0xEB000000 if link else 0xEA000000) | ((diff >> 2) & 0xFFFFFF)


def encode_thumb_branch_u32(src: int, dst: int, link: bool = True) -> int:
    off = dst - (src + 4)
    assert -(1 << 24) <= off < (1 << 24) and (off & 1) == 0
    s = (off >> 24) & 1
    i1 = (off >> 23) & 1
    i2 = (off >> 22) & 1
    j1 = (~(i1 ^ s)) & 1
    j2 = (~(i2 ^ s)) & 1
    imm10 = (off >> 12) & 0x3FF
    imm11 = (off >> 1) & 0x7FF
    hw2_base = 0xD000 if link else 0x9000
    hw1 = 0xF000 | (s << 10) | imm10
    hw2 = hw2_base | (j1 << 13) | (j2 << 11) | imm11
    return hw1 | (hw2 << 16)


def find_dtb_fields(dtb: bytes) -> dict:
    assert dtb[:4] == b"\xd0\x0d\xfe\xed"
    total, off_struct, off_strings = struct.unpack_from(">III", dtb, 4)
    pos, path, hits = off_struct, [], {}
    targets = {"burn_key": ("/target", 1), "debug_mode": ("/platform", 8)}
    while (tok := struct.unpack_from(">I", dtb, pos)[0]) != 9:
        pos += 4
        if tok == 1:
            end = dtb.index(b"\0", pos)
            path.append(dtb[pos:end].decode())
            pos = (end + 4) & ~3
        elif tok == 2:
            path.pop()
        elif tok == 3:
            ln, no = struct.unpack_from(">II", dtb, pos)
            pos += 8
            name = dtb[off_strings + no:dtb.index(b"\0", off_strings + no)].decode()
            if name in targets and ln == 4 and "/".join(path).endswith(targets[name][0]):
                assert struct.unpack_from(">I", dtb, pos)[0] == targets[name][1]
                hits[name] = pos
            pos = (pos + ln + 3) & ~3
        elif tok != 4:
            raise ValueError(f"bad fdt tok {tok}")
    assert len(hits) == 2
    return hits


def repack_toc1(orig_pkg: bytes, new_uboot: bytes, new_dtb: bytes) -> bytes:
    items_nr = struct.unpack_from("<I", orig_pkg, 0x20)[0]
    assert items_nr == 4
    items = []
    for i in range(items_nr):
        off = 0x40 + i * 0x170
        iname = orig_pkg[off:off + 64].split(b"\x00", 1)[0].decode()
        doff, dlen = struct.unpack_from("<II", orig_pkg, off + 64)
        payload = orig_pkg[doff:doff + dlen]
        if iname == "u-boot":
            payload = new_uboot
        elif iname == "dtb":
            payload = new_dtb
        items.append((off, iname, payload))
    out = bytearray(orig_pkg[:0x800])
    for hdr_off, iname, payload in items:
        while len(out) % 0x400 != 0:
            out.append(0)
        struct.pack_into("<II", out, hdr_off + 64, len(out), len(payload))
        out += payload
    while len(out) % 0x1000 != 0:
        out.append(0)
    struct.pack_into("<I", out, 0x24, len(out))
    struct.pack_into("<I", out, 0x14, sunxi_sum(bytes(out), 0x14))
    return bytes(out)


def build_model(model: str, pkg_path: Path):
    cfg = MODELS[model]
    stock_pkg = pkg_path.read_bytes()
    assert hashlib.sha256(stock_pkg).hexdigest() == cfg["stock_pkg_sha"], f"{model} stock pkg SHA mismatch"

    uboot_size = cfg["uboot_size"]
    payload_base = BASE + uboot_size
    item_size = uboot_size + PAYLOAD_SIZE

    # Extract stock u-boot and dtb from TOC1
    stock_ub = None
    stock_dtb = None
    for i in range(struct.unpack_from("<I", stock_pkg, 0x20)[0]):
        off = 0x40 + i * 0x170
        iname = stock_pkg[off:off + 64].split(b"\x00", 1)[0].decode()
        doff, dlen = struct.unpack_from("<II", stock_pkg, off + 64)
        if iname == "u-boot":
            stock_ub = stock_pkg[doff:doff + dlen]
        elif iname == "dtb":
            stock_dtb = stock_pkg[doff:doff + dlen]
    assert stock_ub is not None and len(stock_ub) == uboot_size
    assert hashlib.sha256(stock_ub).hexdigest() == cfg["stock_ub_sha"], f"{model} stock u-boot SHA mismatch"
    assert not any(stock_ub[0x558:0x640]), f"{model} veneer pad not zero!"

    # Assert fdt_nop_region_ (mov.w rX, #0x04000000 -> 4f f0 80 6x) is not linked into libfdt
    for o in range(0x5C000, 0x5F000, 2):
        assert not (stock_ub[o:o + 3] == b"\x4f\xf0\x80" and (stock_ub[o + 3] & 0xF0) == 0x60), f"{model} unexpected FDT_NOP in libfdt"

    # Build veneer order
    veneer_order = [
        ("v_boot_jump", "asm_boot_jump_clear"),
        ("v_shutdown",  "asm_shutdown_clear"),
        ("v_pwr_chk",   "asm_post_power_check"),
        ("v_autoupd",   "asm_disarm_wdt_run_cmd"),
        ("v_bootcmd",   "c_hook_update_bootcmd"),
        ("v_pwr_wait",  "c_hook_power_wait"),
        ("v_pnl_dly",   "c_hook_panel_delay"),
        ("v_fl_chk",    "asm_flash_read_hook"),
        ("v_uli_fat",   "c_hook_uli_fatls"),
        ("v_eth",       "c_hook_eth_fixup"),
        ("v_fdt_mm",    "c_hook_fdt_memmove"),
        ("v_fdt_path",  "c_hook_fdt_path_offset"),
        ("v_fdt_ph",    "c_hook_fdt_phandle"),
    ]
    if cfg["has_jd9168"]:
        veneer_order.insert(5, ("v_jd_mark", "asm_mark_jd9168"))
        veneer_order.insert(6, ("v_jd_skip", "asm_maybe_skip_cycle2"))

    veneer_end = VENEER_BASE + len(veneer_order) * 8
    assert veneer_end <= 0x4A000640, f"Veneers overflow header pad: {veneer_end:#x}"

    wdir = BUILD_ROOT / model
    wdir.mkdir(parents=True, exist_ok=True)

    # Emit model_cfg.h
    hdr_lines = [
        f"#ifndef MODEL_CFG_H",
        f"#define MODEL_CFG_H",
        f"#define CFG_UBOOT_SIZE      {uboot_size:#010x}",
        f"#define CFG_PAYLOAD_BASE    {payload_base:#010x}",
        f"#define CFG_ARM_VENEER_BASE {ARM_VENEER_BASE:#010x}",
        f"#define CFG_VENEER_END      {veneer_end:#010x}",
        f"#define CFG_VOL_GPIO_PD     {cfg['vol_gpio_pd']}",
        f"#define CFG_HAS_JD9168      {cfg['has_jd9168']}",
        f"#define CFG_PWR_WAIT_MS     {cfg['pwr_wait_ms']}u",
        f"#define CFG_PREFIX_SECS     {cfg['prefix_secs']:#x}u",
    ]
    for k, v in cfg["syms"].items():
        if k.startswith("ADDR_"):
            hdr_lines.append(f"#define {k:28s} {v:#010x}u")
    hdr_lines.append("#endif\n")
    (wdir / "model_cfg.h").write_text("\n".join(hdr_lines))

    # Emit linker script
    s = cfg["syms"]
    lds = f"""
SECTIONS {{
  . = {payload_base:#x};
  .text : {{
    *(.text.selector)
    . = ALIGN(4);
    *(.text.emmu)
    . = ALIGN(4);
    *(.text.hooks)
    . = ALIGN(4);
    *(.text*)
    . = ALIGN(4);
    *(.rodata*)
    . = ALIGN(4);
    *(.patchdata)
  }}
  /DISCARD/ : {{ *(.ARM.exidx*) *(.ARM.attributes*) *(.comment*) *(.bss*) *(.data*) }}
}}
PROVIDE(t_inv_dcache_all = {s['t_inv_dcache_all'] | 1:#x});
PROVIDE(t_board_init_f   = {s['t_board_init_f'] | 1:#x});
PROVIDE(a_relocate_code  = {s['a_relocate_code']:#x});
PROVIDE(t_memset         = {s['t_memset'] | 1:#x});
"""
    (wdir / "prod_fast.lds").write_text(lds)

    def build_tables_s(arm_bss_target, veneers_list, hw_patches):
        lines = [
            '.section .patchdata, "a", %progbits',
            '.balign 4',
            '.global veneers_src_start',
            'veneers_src_start:',
            f'  .word 0xe51ff004',
            f'  .word {arm_bss_target:#010x}',
        ]
        for vn, tgt in veneers_list:
            lines.append(f'  /* {vn} -> {tgt:#x} */')
            lines.append('  .hword 0xf8df, 0xf000')
            lines.append(f'  .word {tgt | 1:#010x}')
        lines.append('.global veneers_src_end')
        lines.append('veneers_src_end:')
        lines.append('.balign 4')
        lines.append('.global patch_table_start')
        lines.append('patch_table_start:')
        for addr, old_hw, new_hw, desc in hw_patches:
            assert (addr & 1) == 0
            lines.append(f'  /* {desc} @ {addr:#x} */')
            lines.append(f'  .word {addr:#010x}')
            lines.append(f'  .hword {old_hw:#06x}, {new_hw:#06x}')
        lines.append('  .word 0, 0')
        return "\n".join(lines) + "\n"

    def split_hw(raw):
        out = []
        for addr, sz, ov, nv, desc in raw:
            if sz == 2:
                out.append((addr, ov & 0xFFFF, nv & 0xFFFF, desc))
            elif sz == 4:
                out.append((addr, ov & 0xFFFF, nv & 0xFFFF, desc + "_lo"))
                out.append((addr + 2, (ov >> 16) & 0xFFFF, (nv >> 16) & 0xFFFF, desc + "_hi"))
            else:
                raise ValueError(sz)
        return out

    def compile_link(tables_asm: str):
        (wdir / "patch_tables.S").write_text(tables_asm)
        subprocess.run([
            "docker", "run", "--rm",
            "-v", f"{PRELINUX_SRC}:/src:ro",
            "-v", f"{wdir}:/work",
            BOOT_IMG, "sh", "-euc",
            "clang --target=armv7a-none-eabi -mcpu=cortex-a53 -I/work -c /src/fast_selector.S -o /work/fast_selector.o && "
            "clang --target=armv7a-none-eabi -mcpu=cortex-a53 -c /work/patch_tables.S -o /work/patch_tables.o && "
            "clang --target=armv7a-none-eabi -mthumb -march=armv7-a -Os -ffreestanding -fno-builtin -ffixed-r9 -fno-stack-protector -I/work -c /src/prelinux_fast.c -o /work/prelinux_fast.o && "
            "ld.lld -T /work/prod_fast.lds /work/fast_selector.o /work/prelinux_fast.o /work/patch_tables.o -o /work/prod_fast.elf && "
            "ld.lld -T /work/prod_fast.lds --oformat binary /work/fast_selector.o /work/prelinux_fast.o /work/patch_tables.o -o /work/prod_fast.bin"
        ], check=True)
        return read_elf32_syms(wdir / "prod_fast.elf")

    def old_val(addr, sz):
        off = addr - BASE
        return struct.unpack_from("<H" if sz == 2 else "<I", stock_ub, off)[0]

    def make_patches(syms):
        v_addrs = {}
        v_list = []
        for idx, (vn, sn) in enumerate(veneer_order):
            v_addrs[vn] = VENEER_BASE + idx * 8
            v_list.append((vn, syms[sn] & ~1))
        h = cfg["hooks"]
        raw = [
            (0x4A000F60, 4, old_val(0x4A000F60, 4), encode_arm_branch(0x4A000F60, syms["early_mmu_board_init_f"], True), "early_mmu_f"),
            (0x4A000F88, 4, old_val(0x4A000F88, 4), encode_arm_branch(0x4A000F88, syms["early_relocate_and_sync"], False), "early_mmu_reloc"),
            (0x4A000FA4, 4, old_val(0x4A000FA4, 4), encode_arm_branch(0x4A000FA4, ARM_VENEER_BASE, True), "early_mmu_bss"),
            (0x4A000FC0, 4, old_val(0x4A000FC0, 4), 0x4A1EFF00, "cached_dram_sp"),
            (h["boot_jump_clear"],   4, old_val(h["boot_jump_clear"], 4),   encode_thumb_branch_u32(h["boot_jump_clear"],   v_addrs["v_boot_jump"], True), "boot_jump_clear"),
            (h["shutdown_hook"],     4, old_val(h["shutdown_hook"], 4),     encode_thumb_branch_u32(h["shutdown_hook"],     v_addrs["v_shutdown"],  True), "shutdown_clear"),
            (h["power_check_call"],  4, old_val(h["power_check_call"], 4),  encode_thumb_branch_u32(h["power_check_call"],  v_addrs["v_pwr_chk"],   True), "charger_wdt"),
            (h["autoupd_vol"],       4, old_val(h["autoupd_vol"], 4),       encode_thumb_branch_u32(h["autoupd_vol"],       v_addrs["v_autoupd"],   True), "autoupd_vol"),
            (h["autoupd_rtc"],       4, old_val(h["autoupd_rtc"], 4),       encode_thumb_branch_u32(h["autoupd_rtc"],       v_addrs["v_autoupd"],   True), "autoupd_rtc"),
            (h["update_bootcmd"],    4, old_val(h["update_bootcmd"], 4),    encode_thumb_branch_u32(h["update_bootcmd"],    v_addrs["v_bootcmd"],   True), "update_bootcmd"),
            (h["uli_p7_guard"],      4, old_val(h["uli_p7_guard"], 4),      encode_thumb_branch_u32(h["uli_p7_guard"],      v_addrs["v_uli_fat"],   True), "uli_p7_guard"),
            (h["eth_alias_guard"],   4, old_val(h["eth_alias_guard"], 4),   encode_thumb_branch_u32(h["eth_alias_guard"],   v_addrs["v_eth"],       True), "eth_alias_guard"),
            (h["pwr_wait_overlap"],  4, old_val(h["pwr_wait_overlap"], 4),  encode_thumb_branch_u32(h["pwr_wait_overlap"],  v_addrs["v_pwr_wait"],  not cfg["pwr_wait_tail"]), "pwr_wait_overlap"),
            (h["slpout_overlap"],    4, old_val(h["slpout_overlap"], 4),    encode_thumb_branch_u32(h["slpout_overlap"],    v_addrs["v_pnl_dly"],   True), "slpout_overlap"),
            (h["flash_preload_hit"], 4, old_val(h["flash_preload_hit"], 4), encode_thumb_branch_u32(h["flash_preload_hit"], v_addrs["v_fl_chk"],    True), "flash_preload_hit"),
            (h["fdt_splice_inval"],  4, old_val(h["fdt_splice_inval"], 4),  encode_thumb_branch_u32(h["fdt_splice_inval"],  v_addrs["v_fdt_mm"],    True), "fdt_splice_inval"),
            (h["fdt_open_inval"],    4, old_val(h["fdt_open_inval"], 4),    encode_thumb_branch_u32(h["fdt_open_inval"],    v_addrs["v_fdt_mm"],    True), "fdt_open_inval"),
            (h["fdt_path_index"],    4, old_val(h["fdt_path_index"], 4),    encode_thumb_branch_u32(h["fdt_path_index"],    v_addrs["v_fdt_path"],  False), "fdt_path_index"),
            (h["fdt_phandle_index"], 4, old_val(h["fdt_phandle_index"], 4), encode_thumb_branch_u32(h["fdt_phandle_index"], v_addrs["v_fdt_ph"],    False), "fdt_phandle_index"),
        ]
        if cfg["has_jd9168"]:
            raw.append((h["mark_jd9168"],    4, old_val(h["mark_jd9168"], 4),    encode_thumb_branch_u32(h["mark_jd9168"],    v_addrs["v_jd_mark"], True), "mark_jd9168"))
            raw.append((h["skip_cycle2_jd"], 4, old_val(h["skip_cycle2_jd"], 4), encode_thumb_branch_u32(h["skip_cycle2_jd"], v_addrs["v_jd_skip"], True), "skip_cycle2_jd"))
        for addr, sz, want_old, new_v, desc in cfg["inline_patches"]:
            got_old = old_val(addr, sz)
            assert got_old == want_old, f"{model} {desc} @ {addr:#x}: got {got_old:#x}, want {want_old:#x}"
            raw.append((addr, sz, want_old, new_v, desc))
        return v_list, split_hw(raw)

    # Pass 1 dummy compile to measure symbol addresses
    dummy_v = [(vn, payload_base) for vn, _ in veneer_order]
    n_4b = 19 + (2 if cfg["has_jd9168"] else 0)
    n_2b = len(cfg["inline_patches"])
    dummy_hw = [(BASE, 0, 0, "dummy")] * (n_4b * 2 + n_2b)
    syms1 = compile_link(build_tables_s(payload_base, dummy_v, dummy_hw))

    v_list, hw_patches = make_patches(syms1)
    assert len(hw_patches) == len(dummy_hw)
    syms2 = compile_link(build_tables_s(syms1["early_memset_and_mmu_off"], v_list, hw_patches))
    for k in ["_selector_start", "early_mmu_board_init_f", "early_relocate_and_sync", "early_memset_and_mmu_off"] + [sn for _, sn in veneer_order]:
        assert syms1[k] == syms2[k], f"{model} symbol {k} shifted: {syms1[k]:#x} vs {syms2[k]:#x}"

    payload = (wdir / "prod_fast.bin").read_bytes()
    assert len(payload) <= PAYLOAD_SIZE, f"{model} payload too big: {len(payload)} > {PAYLOAD_SIZE}"

    # Build full repacked boot_package.fex (identical algorithm to on-device bin/repack_pkg)
    new_dtb = bytearray(stock_dtb)
    dtb_hits = find_dtb_fields(stock_dtb)
    struct.pack_into(">I", new_dtb, dtb_hits["burn_key"], 0)
    struct.pack_into(">I", new_dtb, dtb_hits["debug_mode"], 0)

    item = bytearray(item_size)
    item[0:uboot_size] = stock_ub
    struct.pack_into("<I", item, 0x00, encode_arm_branch(BASE, payload_base, link=False))
    struct.pack_into("<II", item, 0x14, item_size, item_size)
    item[uboot_size:uboot_size + len(payload)] = payload
    struct.pack_into("<I", item, 0x0C, sunxi_sum(bytes(item), 0x0C))

    tweaked_pkg = repack_toc1(stock_pkg, bytes(item), bytes(new_dtb))
    (wdir / "bootpkg-tweaked.fex").write_bytes(tweaked_pkg)
    tweaked_sha = hashlib.sha256(tweaked_pkg).hexdigest()

    # === GATE: Capstone + 14-PATH STRICT-ALIGNMENT ARMv7 MMU-OFF SIMULATOR ===
    veneer_len = veneer_end - ARM_VENEER_BASE
    sim_py = f"""
import struct
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB

pkg = open('/work/bootpkg-tweaked.fex', 'rb').read()
ub_init = pkg[0x800 : 0x800 + {item_size}]

# 1. Capstone Thumb code verification
md_t = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
ts = {syms2['asm_boot_jump_clear'] & ~1:#x} - 0x4a000000
te = {syms2['veneers_src_start']:#x} - 0x4a000000
bad_blx = []
r9_reads = 0
for ins in md_t.disasm(ub_init[ts:te], 0x4a000000 + ts):
    if ins.mnemonic == 'blx' and ins.op_str not in ('r0','r1','r2','r3','r4','r5','r6','r7','r8','r9','sl','fp','ip','lr'):
        bad_blx.append(f"{{ins.address:#x}}: {{ins.mnemonic}} {{ins.op_str}}")
    if ins.mnemonic == 'mov' and ', sb' in ins.op_str:
        r9_reads += 1
assert not bad_blx, f"BAD BLX: {{bad_blx}}"
assert r9_reads >= 8, f"Low r9 reads: {{r9_reads}}"

# 2. Strict-alignment ARMv7 MMU-off emulator
def run_selector(name, gpr5=0, gpr6=0, gpr7=0, pd_dat=0x007ff800, lradc_ints=0, lradc_data=0,
                 work_mode=0, storage=2, sec_os=0, dram_mb=1024, lradc=0, corrupt_off=None):
    mem = bytearray(ub_init)
    struct.pack_into('<I', mem, 0xe0, work_mode)
    struct.pack_into('<I', mem, 0xe4, storage)
    mem[0x4e8] = sec_os
    mem[0x4e9] = 1
    struct.pack_into('<I', mem, 0x4f8, dram_mb)
    struct.pack_into('<I', mem, 0x504, lradc)
    if corrupt_off is not None:
        mem[corrupt_off] ^= 0xff

    mmio = {{
        0x07000110: 0, 0x07000114: gpr5, 0x07000118: gpr6, 0x0700011c: gpr7,
        0x030090b0: 0, 0x030090b4: 0, 0x030090b8: 0,
        0x0300b074: 0x21000000, 0x0300b07c: pd_dat, 0x0300b08c: 0,
        0x05070808: lradc_ints, 0x0507080c: lradc_data,
    }}
    regs = [0] * 16
    regs[15] = {payload_base:#x}
    N = Z = C = V = 0
    cntpct = 15000000

    def rd(addr, sz):
        if sz == 4 and (addr & 3) != 0:
            raise AssertionError(f"[{{name}}] ALIGNMENT FAULT: 32-bit LDR {{addr:#x}} @ PC={{regs[15]:#x}}")
        if sz == 2 and (addr & 1) != 0:
            raise AssertionError(f"[{{name}}] ALIGNMENT FAULT: 16-bit LDRH {{addr:#x}} @ PC={{regs[15]:#x}}")
        if addr in mmio:
            assert sz == 4
            return mmio[addr]
        assert 0x4a000000 <= addr < 0x4a000000 + len(mem), f"OOB read {{addr:#x}}"
        return struct.unpack_from({{1:'<B', 2:'<H', 4:'<I'}}[sz], mem, addr - 0x4a000000)[0]

    def wr(addr, sz, val):
        if sz == 4 and (addr & 3) != 0:
            raise AssertionError(f"[{{name}}] ALIGNMENT FAULT: 32-bit STR {{addr:#x}} @ PC={{regs[15]:#x}}")
        if sz == 2 and (addr & 1) != 0:
            raise AssertionError(f"[{{name}}] ALIGNMENT FAULT: 16-bit STRH {{addr:#x}} @ PC={{regs[15]:#x}}")
        if addr in mmio:
            assert sz == 4
            mmio[addr] = val & 0xffffffff
            return
        assert 0x4a000000 <= addr < 0x4a000000 + len(mem), f"OOB write {{addr:#x}}"
        struct.pack_into({{1:'<B', 2:'<H', 4:'<I'}}[sz], mem, addr - 0x4a000000, val & ((1<<(sz*8))-1))

    def cond_ok(c):
        return [Z==1, Z==0, C==1, C==0, N==1, N==0, V==1, V==0, C==1 and Z==0, C==0 or Z==1, N==V, N!=V, Z==0 and N==V, Z==1 or N!=V, True, False][c]

    for _ in range(30000):
        pc = regs[15]
        if pc == 0x4a000640:
            return ("ENTER_UBOOT", mmio, mem)
        word = rd(pc, 4)
        regs[15] = pc + 4
        if word == 0xe320f003:
            return ("WFI", mmio, mem)
        if (word & 0xfffffff0) in (0xf57ff040, 0xf57ff060):
            continue
        if not cond_ok((word >> 28) & 0xf):
            continue
        if (word & 0x0ff00fff) == 0x0c500f0e:
            rt = (word >> 12) & 0xf; rt2 = (word >> 16) & 0xf
            cntpct += 600
            regs[rt] = cntpct & 0xffffffff; regs[rt2] = (cntpct >> 32) & 0xffffffff
            continue
        if (word & 0x0f000010) == 0x0e000010:
            continue
        if (word & 0x0f000000) == 0x0a000000:
            imm = word & 0xffffff
            if imm & 0x800000: imm -= 0x1000000
            regs[15] = (pc + 8 + (imm << 2)) & 0xffffffff
            continue
        if (word & 0x0ff00000) == 0x03000000:
            regs[(word >> 12) & 0xf] = ((word >> 4) & 0xf000) | (word & 0xfff)
            continue
        if (word & 0x0c000000) == 0x00000000:
            if (word & 0x0e0000f0) == 0x000000b0:
                P = (word >> 24) & 1; U = (word >> 23) & 1; I = (word >> 22) & 1; W = (word >> 21) & 1; L = (word >> 20) & 1
                rn = (word >> 16) & 0xf; rt = (word >> 12) & 0xf
                assert P == 1 and I == 1 and W == 0
                imm = ((word >> 4) & 0xf0) | (word & 0xf)
                base = (pc + 8) if rn == 15 else regs[rn]
                addr = (base + imm) if U else (base - imm)
                if L: regs[rt] = rd(addr, 2)
                else: wr(addr, 2, regs[rt])
                continue
            I = (word >> 25) & 1; op = (word >> 21) & 0xf; S = (word >> 20) & 1
            rn = (word >> 16) & 0xf; rd_i = (word >> 12) & 0xf
            if I:
                rot = ((word >> 8) & 0xf) * 2
                v = word & 0xff
                op2 = ((v >> rot) | (v << (32 - rot))) & 0xffffffff if rot else v
            else:
                assert (word & 0xff0) == 0
                op2 = regs[word & 0xf]
            a = regs[rn]
            if op == 0: res = a & op2; regs[rd_i] = res
            elif op == 2:
                res = (a - op2) & 0xffffffff; regs[rd_i] = res
                if S: C = 1 if a >= op2 else 0; V = 1 if ((a ^ op2) & (a ^ res) & 0x80000000) else 0
            elif op == 4:
                res = (a + op2) & 0xffffffff; regs[rd_i] = res
                if S: C = 1 if (a + op2) > 0xffffffff else 0
            elif op == 8: res = a & op2
            elif op == 10:
                res = (a - op2) & 0xffffffff
                C = 1 if a >= op2 else 0; V = 1 if ((a ^ op2) & (a ^ res) & 0x80000000) else 0
            elif op == 12: res = a | op2; regs[rd_i] = res
            elif op == 13: res = op2; regs[rd_i] = res
            elif op == 14: res = a & (~op2 & 0xffffffff); regs[rd_i] = res
            else: raise NotImplementedError(f"DP op {{op}} @ {{pc:#x}}")
            if S:
                N = 1 if (res & 0x80000000) else 0
                Z = 1 if res == 0 else 0
            continue
        if (word & 0x0c000000) == 0x04000000:
            P = (word >> 24) & 1; U = (word >> 23) & 1; B = (word >> 22) & 1; W = (word >> 21) & 1; L = (word >> 20) & 1
            rn = (word >> 16) & 0xf; rt = (word >> 12) & 0xf; imm = word & 0xfff
            base = (pc + 8) if rn == 15 else regs[rn]
            addr = (base + imm if U else base - imm) if P else base
            sz = 1 if B else 4
            if L: regs[rt] = rd(addr, sz)
            else: wr(addr, sz, regs[rt])
            if not P or W:
                regs[rn] = (base + imm if U else base - imm) & 0xffffffff
            continue
        raise NotImplementedError(f"Unhandled ARM ins {{word:#x}} @ {{pc:#x}}")
    raise AssertionError(f"[{{name}}] timeout")

zero_pad = b'\\x00' * {veneer_len}
vsrc = ub_init[{uboot_size} + {syms2['veneers_src_start'] - payload_base} : {uboot_size} + {syms2['veneers_src_end'] - payload_base}]
assert len(vsrc) == {veneer_len}

# 1. normal fast boot
st, mmio, mem = run_selector("normal_fast")
assert st == "ENTER_UBOOT" and mmio[0x0700011c] == 0x50454e44 and mmio[0x030090b8] == 0xb1
assert struct.unpack_from('<I', mem, 0)[0] == 0xea00018e
assert struct.unpack_from('<II', mem, 0x14) == ({uboot_size:#x}, {uboot_size:#x})
assert mem[0x558:0x558+{veneer_len}] == vsrc

# 2. Vol+ / Vol- (or LRADC on TG5040) clears FAIL & LNXF, enters stock with 0 WDT
if {cfg['vol_gpio_pd']}:
    # Vol+ (PD21=0)
    st, mmio, mem = run_selector("vol_plus", gpr7=0x4641494c, gpr5=0x4c4e5846, pd_dat=0x005ff800)
    assert st == "ENTER_UBOOT" and mmio[0x030090b8] == 0 and mmio[0x0700011c] == 0 and mmio[0x07000114] == 0 and mem[0x558:0x558+{veneer_len}] == zero_pad
    # Vol- (PD20=0)
    st, mmio, mem = run_selector("vol_minus", gpr7=0x50454e44, gpr5=0x4c4e5831, pd_dat=0x006ff800)
    assert st == "ENTER_UBOOT" and mmio[0x030090b8] == 0 and mmio[0x0700011c] == 0 and mmio[0x07000114] == 0 and mem[0x558:0x558+{veneer_len}] == zero_pad
else:
    # Smart Pro boot0 LRADC key
    st, mmio, mem = run_selector("lradc_boot0", gpr7=0x4641494c, gpr5=0x4c4e5846, lradc=20)
    assert st == "ENTER_UBOOT" and mmio[0x030090b8] == 0 and mmio[0x0700011c] == 0 and mmio[0x07000114] == 0 and mem[0x558:0x558+{veneer_len}] == zero_pad
    # Smart Pro live LRADC key
    st, mmio, mem = run_selector("lradc_live", gpr7=0x50454e44, gpr5=0x4c4e5831, lradc_ints=1, lradc_data=25)
    assert st == "ENTER_UBOOT" and mmio[0x030090b8] == 0 and mmio[0x0700011c] == 0 and mmio[0x07000114] == 0 and mem[0x558:0x558+{veneer_len}] == zero_pad

# 3..14: every other guard path
for lbl, kw in [
    ("stoc_cmd",    dict(gpr5=0x53544f43)),
    ("pend_to_fail",dict(gpr7=0x50454e44)),
    ("fail_latched",dict(gpr7=0x4641494c)),
    ("work_mode",   dict(work_mode=0x10)),
    ("storage_sd",  dict(storage=1)),
    ("secureos",    dict(sec_os=1)),
    ("dram_low",    dict(dram_mb=128)),
    ("dram_high",   dict(dram_mb=4096)),
    ("lradc_key",   dict(lradc=12)),
    ("gpr6_efex",   dict(gpr6=0x5c)),
    ("byte_corrupt",dict(corrupt_off=0x151e)),
]:
    st, mmio, mem = run_selector(lbl, **kw)
    assert st == "ENTER_UBOOT" and mmio[0x030090b8] == 0 and mem[0x558:0x558+{veneer_len}] == zero_pad, f"FAIL {{lbl}}"
    if lbl == "pend_to_fail": assert mmio[0x0700011c] == 0x4641494c
    if lbl == "stoc_cmd": assert mmio[0x07000114] == 0

# 15: HANG test -> 3s WDT + WFI
st, mmio, mem = run_selector("hang_test", gpr5=0x48414e47)
assert st == "WFI" and mmio[0x030090b8] == 0x31 and mmio[0x0700011c] == 0x50454e44 and mmio[0x07000114] == 0

# 16: LNX1 / LNXF in GPR5 does NOT block fast U-Boot (handled inside update_bootcmd hook!)
st, mmio, mem = run_selector("lnx1_passthrough", gpr5=0x4c4e5831)
assert st == "ENTER_UBOOT" and mmio[0x030090b8] == 0xb1 and mmio[0x07000114] == 0x4c4e5831 and mem[0x558:0x558+{veneer_len}] == vsrc

# 17: Cold boot writes u16 0xffff (-1 = no key) to +0x504 (and debug_mode to +0x507); MUST take fast path!
st, mmio, mem = run_selector("cold_boot_key_ffff", lradc=0x0800ffff)
assert st == "ENTER_UBOOT" and mmio[0x030090b8] == 0xb1 and mmio[0x0700011c] == 0x50454e44 and mem[0x558:0x558+{veneer_len}] == vsrc

# 18: Upper 6-bit LRADC key (63) with nonzero upper byte (+0x507) MUST fall back to stock with 0 WDT
st, mmio, mem = run_selector("lradc_key_63", lradc=0x0800003f)
assert st == "ENTER_UBOOT" and mmio[0x030090b8] == 0 and mem[0x558:0x558+{veneer_len}] == zero_pad

print("SIM PASS [{model}]: 18/18 strict-alignment MMU-off paths + Capstone verified (0 bad BLX, r9_reads=" + str(r9_reads) + ")!")
"""
    subprocess.run(["docker", "run", "--rm", "-i", "-v", f"{wdir}:/work:ro", CAPSTONE_IMG, "python3", "-"], input=sim_py, text=True, check=True)

    # Write deliverables into data/<MODEL>/
    out_dir = REPO / "data" / model
    out_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / "prod_fast.bin").write_bytes(payload)
    meta = (
        f"# Pre-Linux boot package metadata for {model} (TrimUI v1.1.1). Built by tools/gen-prelinux.py.\n"
        f"model {model}\n"
        f"stock_sectors {len(stock_pkg) // 512}\n"
        f"tweaked_sectors {len(tweaked_pkg) // 512}\n"
        f"uboot_size {uboot_size}\n"
        f"payload_size {PAYLOAD_SIZE}\n"
        f"stock_pkg_sha256 {cfg['stock_pkg_sha']}\n"
        f"tweaked_pkg_sha256 {tweaked_sha}\n"
        f"prod_fast_sha256 {hashlib.sha256(payload).hexdigest()}\n"
        f"dtb_burn_key_off {dtb_hits['burn_key']}\n"
        f"dtb_debug_mode_off {dtb_hits['debug_mode']}\n"
    )
    (out_dir / "pkg.meta").write_text(meta)
    print(f"[{model}] prod_fast.bin={len(payload)} B, pkg={len(tweaked_pkg)} B ({len(tweaked_pkg)//512} secs), sha256={tweaked_sha}")


if __name__ == "__main__":
    if len(sys.argv) != 3 or sys.argv[1] not in MODELS:
        sys.exit(__doc__)
    build_model(sys.argv[1], Path(sys.argv[2]))
