#!/usr/bin/env python3
"""Build hardened p8-baseos.sqfs and data/<MODEL>/p8.meta for TG3040, TG4040, and TG5040.

Usage:
  python3 tools/gen-p8.py \\
    --tg3040-pvr ... --tg3040-dc ... --tg3040-kern ... \\
    --tg4040-pvr ... --tg4040-dc ... --tg4040-kern ... \\
    --tg5040-pvr ... --tg5040-dc ... --tg5040-kern ... \\
    --kconfig ... --procd-child ...
"""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
P8_SRC = REPO / "src" / "p8"
BUILD_P8 = REPO / "build" / "p8"

TOOLS_IMG = os.environ.get("TOOLS_IMG", "baseos-tools:arm64-70cc432c3543122a2d96b4a8a2f64090b9e6e2f409d8d1fd59bec9c16aac443c")
FS_IMG = os.environ.get("FS_IMG", "baseos-filesystems:arm64-70cc432c3543122a2d96b4a8a2f64090b9e6e2f409d8d1fd59bec9c16aac443c")
KBUILD_TOOLCHAIN = os.environ.get("KBUILD_TOOLCHAIN", "ghcr.io/loveretro/tg5040-toolchain:latest")
LINUX_ARCHIVE = Path(os.environ.get("LINUX_ARCHIVE", "/Users/pvaibhav/Code/Me/BaseOS/work/audio-build/linux-4.9.170.tar.xz"))
LINUX_ARCHIVE_SHA = "33887b40fc8e0b71f423bb7afe112a4ae190378145f4a3f3892c563b7e43131d"


def sha256_file(p: Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


def build_init() -> Path:
    BUILD_P8.mkdir(parents=True, exist_ok=True)
    subprocess.run([
        "docker", "run", "--rm",
        "-v", f"{P8_SRC}:/src:ro",
        "-v", f"{BUILD_P8}:/out",
        TOOLS_IMG, "sh", "-euc",
        "aarch64-alpine-linux-musl-gcc -static -Os -Wall -Wextra -Werror -o /out/init /src/init.c && "
        "strip /out/init && ls -la /out/init"
    ], check=True)
    return BUILD_P8 / "init"


def build_late_modules(kconfig: Path) -> tuple[Path, Path]:
    kmod_dir = BUILD_P8 / "kmods"
    kmod_dir.mkdir(parents=True, exist_ok=True)
    for fn in ("a133_late_usb.c", "a133_late_sdc1.c", "Makefile"):
        shutil.copy2(P8_SRC / fn, kmod_dir / fn)
    shutil.copy2(kconfig, kmod_dir / "kernel.config")

    assert LINUX_ARCHIVE.exists(), f"Missing {LINUX_ARCHIVE}"
    assert sha256_file(LINUX_ARCHIVE) == LINUX_ARCHIVE_SHA

    subprocess.run([
        "docker", "run", "--rm", "--platform", "linux/arm64",
        "-v", f"{kmod_dir}:/mod",
        "-v", f"{LINUX_ARCHIVE.parent}:/cache:ro",
        KBUILD_TOOLCHAIN, "sh", "-euc",
        """
        if ! command -v bc >/dev/null; then
            apt-get update -qq && apt-get install -y -qq bc >/dev/null
        fi
        tar -xJf /cache/linux-4.9.170.tar.xz -C /tmp
        cd /tmp/linux-4.9.170
        sed -i 's/^SUBLEVEL = .*/SUBLEVEL = 191/' Makefile
        sed -i 's/^YYLTYPE yylloc;/extern YYLTYPE yylloc;/' scripts/dtc/dtc-lexer.lex.c_shipped || true
        cp /mod/kernel.config .config
        export ARCH=arm64 CROSS_COMPILE=aarch64-nextui-linux-gnu-
        yes "" | make HOSTCFLAGS="-fcommon" olddefconfig >/dev/null
        make -j$(nproc) HOSTCFLAGS="-fcommon" modules_prepare >/dev/null
        make HOSTCFLAGS="-fcommon" M=/mod modules
        ${CROSS_COMPILE}strip --strip-debug /mod/a133_late_usb.ko -o /mod/a133_late_usb.stripped.ko
        ${CROSS_COMPILE}strip --strip-debug /mod/a133_late_sdc1.ko -o /mod/a133_late_sdc1.stripped.ko
        ls -la /mod/*.stripped.ko
        strings /mod/a133_late_usb.stripped.ko | grep '^vermagic='
        strings /mod/a133_late_sdc1.stripped.ko | grep '^vermagic='
        """
    ], check=True)
    usb = kmod_dir / "a133_late_usb.stripped.ko"
    sdc1 = kmod_dir / "a133_late_sdc1.stripped.ko"
    for ko in (usb, sdc1):
        assert b"vermagic=4.9.191 SMP preempt mod_unload aarch64" in ko.read_bytes(), f"Bad vermagic in {ko}"
    return usb, sdc1


def build_model_sqfs(model: str, init_bin: Path, procd_bin: Path, usb_ko: Path, sdc1_ko: Path,
                     pvr_ko: Path, dc_ko: Path, kern_img: Path):
    root = BUILD_P8 / f"sqroot-{model}"
    if root.exists():
        shutil.rmtree(root)
    for d in ["dev", "proc", "sys", "tmp", "rom", "overlay", "newroot",
              "mnt/SDCARD", "mnt/UDISK", "sbin", "lib/modules"]:
        (root / d).mkdir(parents=True, exist_ok=True)

    shutil.copy2(init_bin, root / "init")
    shutil.copy2(procd_bin, root / "sbin/procd-child")
    shutil.copy2(pvr_ko, root / "lib/modules/pvrsrvkm.ko")
    shutil.copy2(dc_ko, root / "lib/modules/dc_sunxi.ko")
    shutil.copy2(usb_ko, root / "lib/modules/a133_late_usb.ko")
    shutil.copy2(sdc1_ko, root / "lib/modules/a133_late_sdc1.ko")
    (root / "init").chmod(0o755)
    (root / "sbin/procd-child").chmod(0o755)
    for ko in (root / "lib/modules").glob("*.ko"):
        ko.chmod(0o644)

    manifest = {
        "model": model,
        "version": json.loads((REPO / "pak.json").read_text())["version"],
        "kernel_release": "4.9.191",
        "kernel_sha256": sha256_file(kern_img),
        "pvrsrvkm_sha256": sha256_file(pvr_ko),
        "dc_sunxi_sha256": sha256_file(dc_ko),
        "a133_late_usb_sha256": sha256_file(usb_ko),
        "a133_late_sdc1_sha256": sha256_file(sdc1_ko),
        "init_sha256": sha256_file(init_bin),
        "procd_child_sha256": sha256_file(procd_bin),
    }
    (root / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")

    out_dir = REPO / "data" / model
    out_dir.mkdir(parents=True, exist_ok=True)
    sqfs_tmp = BUILD_P8 / f"p8-baseos-{model}.sqfs"
    if sqfs_tmp.exists():
        sqfs_tmp.unlink()

    subprocess.run([
        "docker", "run", "--rm",
        "-v", f"{BUILD_P8}:/work",
        FS_IMG,
        "mksquashfs", f"/work/sqroot-{model}", f"/work/p8-baseos-{model}.sqfs",
        "-comp", "lz4", "-b", "131072", "-noappend", "-all-root", "-no-xattrs", "-mkfs-time", "0", "-all-time", "0"
    ], check=True)

    sqfs_dst = out_dir / "p8-baseos.sqfs"
    shutil.copy2(sqfs_tmp, sqfs_dst)
    size = sqfs_dst.stat().st_size
    assert size % 4096 == 0, f"Unexpected non-4K squashfs size {size}"
    assert size <= 16 * 1024 * 1024, f"p8 squashfs exceeds 16 MiB partition: {size}"
    sq_sha = sha256_file(sqfs_dst)

    meta = (
        f"# p8 BaseOS-for-Stock squashfs metadata for {model} (TrimUI v1.1.1). Built by tools/gen-p8.py.\n"
        f"model {model}\n"
        f"p8_size {size}\n"
        f"p8_sectors {size // 512}\n"
        f"p8_sha256 {sq_sha}\n"
        f"kernel_sha256 {manifest['kernel_sha256']}\n"
        f"pvrsrvkm_sha256 {manifest['pvrsrvkm_sha256']}\n"
        f"dc_sunxi_sha256 {manifest['dc_sunxi_sha256']}\n"
    )
    (out_dir / "p8.meta").write_text(meta)
    print(f"[{model}] p8-baseos.sqfs={size} B ({size//512} secs), sha256={sq_sha}")


def main():
    ap = argparse.ArgumentParser()
    for m in ("tg3040", "tg4040", "tg5040"):
        ap.add_argument(f"--{m}-pvr", type=Path, required=True)
        ap.add_argument(f"--{m}-dc", type=Path, required=True)
        ap.add_argument(f"--{m}-kern", type=Path, required=True)
    ap.add_argument("--kconfig", type=Path, required=True)
    ap.add_argument("--procd-child", type=Path, required=True)
    args = ap.parse_args()

    init_bin = build_init()
    usb_ko, sdc1_ko = build_late_modules(args.kconfig)

    for m in ("TG3040", "TG4040", "TG5040"):
        ml = m.lower()
        build_model_sqfs(
            m, init_bin, args.procd_child, usb_ko, sdc1_ko,
            getattr(args, f"{ml}_pvr"),
            getattr(args, f"{ml}_dc"),
            getattr(args, f"{ml}_kern"),
        )


if __name__ == "__main__":
    main()
