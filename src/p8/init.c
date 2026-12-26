/* Startup Speeder Upper v2.0.0: Static C PID 1 for p8-baseos.sqfs (TG3040 / TG4040 / TG5040).
 *
 * Mounts TrimUI's unmodified p5 (/rom), p6 (/overlay), overlayfs (/newroot), UDISK, and SDCARD
 * in parallel with stripped GPU modules, pivots into TrimUI's stock rootfs, hands off to the
 * frontend (NextUI, MinUI, Spruce, CrossMix, or TrimUI MainUI), and runs Tina Linux services
 * in the background via procd-child + ubusd.
 *
 * Safety & recovery:
 *   - Any fatal mount/GPU/pivot failure reboots immediately while RTC_GPR5 still holds "LNX1",
 *     causing U-Boot's update_bootcmd hook to latch "LNXF" and fall back to stock p5 Linux.
 *   - Never substitutes tmpfs when p6 fails to mount (prevents silent persistence loss).
 *   - Clears RTC_GPR5 ("LNX1" -> 0) only after the 5 s health check passes (real p6 overlay,
 *     /dev/dri/renderD128 present, and frontend process alive) or on clean shutdown.
 *   - Remounts /overlay and /mnt/UDISK with MS_SYNCHRONOUS only when /etc/config/fstab specifies
 *     sync for each mountpoint, matching stock durability on every model (TG3040/TG4040/TG5040).
 *   - Starts /etc/init.d/startup-speeder-trial when present so web installer trial timeout works.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/watchdog.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define RTC_BASE_PHYS   0x07000000UL
#define RTC_GPR5_OFF    0x114UL
#define MAGIC_LNX1      0x4c4e5831U

static volatile sig_atomic_t g_shutdown_cmd = 0;

static inline uint64_t cntvct(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
}

static inline uint64_t cntfrq(void) {
    uint64_t f;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f ? f : 24000000ULL;
}

static double ticks_ms(uint64_t dt, uint64_t freq) {
    return (double)dt * 1000.0 / (double)freq;
}

static void klog(const char *msg) {
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)write(fd, msg, strlen(msg));
        close(fd);
    }
}

static void fatal_reboot_to_stock(const char *reason) {
    char buf[256];
    snprintf(buf, sizeof(buf), "<2>BASEOS_INIT: FATAL (%s), rebooting to stock fallback\n", reason);
    klog(buf);
    /* Leave RTC_GPR5 == "LNX1" so U-Boot latches "LNXF" and boots stock p5 on next startup! */
    sync();
    reboot(RB_AUTOBOOT);
    for (;;) sleep(60);
}

static void clear_rtc_lnx_latch(void) {
    int fd = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
    if (fd < 0) return;
    void *map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, RTC_BASE_PHYS);
    close(fd);
    if (map == MAP_FAILED) return;
    volatile uint32_t *gpr5 = (volatile uint32_t *)((uint8_t *)map + RTC_GPR5_OFF);
    if (*gpr5 == MAGIC_LNX1) {
        *gpr5 = 0;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    munmap(map, 4096);
}

static void on_sig_shutdown(int sig) {
    if (sig == SIGTERM) g_shutdown_cmd = RB_AUTOBOOT;
    else if (sig == SIGUSR2) g_shutdown_cmd = RB_POWER_OFF;
    else if (sig == SIGUSR1) g_shutdown_cmd = RB_HALT_SYSTEM;
}

static void on_sigchld(int sig) {
    (void)sig;
}

static void sleep_ms(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

static int load_module(const char *path, const char *params) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -errno;
    int rc = (int)syscall(SYS_finit_module, fd, params ? params : "", 0);
    int err = (rc < 0) ? -errno : 0;
    close(fd);
    return err;
}

static int copy_file(const char *src, const char *dst, mode_t mode) {
    int in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0) return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (out < 0) {
        close(in);
        return -1;
    }
    char buf[32768];
    ssize_t n;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w <= 0) {
                close(in);
                close(out);
                return -1;
            }
            off += w;
        }
    }
    close(in);
    close(out);
    return (n < 0) ? -1 : 0;
}

static int write_text(const char *path, const char *text) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    ssize_t n = write(fd, text, strlen(text));
    close(fd);
    return (n >= 0) ? 0 : -1;
}

static int file_contains(const char *path, const char *needle) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char buf[8192];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = '\0';
    return strstr(buf, needle) != NULL;
}

/* Parse OpenWrt UCI /etc/config/fstab to check whether `target` specifies sync (not async). */
static int fstab_wants_sync(const char *target) {
    FILE *fp = fopen("/etc/config/fstab", "re");
    if (!fp) return 1; /* conservative default: sync */
    char line[256];
    int in_block = 0;
    int matched = 0;
    int wants_sync = 1;
    while (fgets(line, sizeof(line), fp)) {
        if (strstr(line, "config ") && strstr(line, "mount")) {
            if (matched) break;
            in_block = 1;
            matched = 0;
            continue;
        }
        if (!in_block) continue;
        if (strstr(line, "option") && strstr(line, "target")) {
            char needle[128];
            snprintf(needle, sizeof(needle), "'%s'", target);
            if (strstr(line, needle) || strstr(line, target)) {
                matched = 1;
            }
        } else if (matched && strstr(line, "option") && strstr(line, "options")) {
            if (strstr(line, "async")) wants_sync = 0;
            else if (strstr(line, "sync")) wants_sync = 1;
            break;
        }
    }
    fclose(fp);
    return wants_sync;
}

static void apply_system_config(void) {
    char hostname[64] = "TinaLinux";
    char tz[64] = "CST-8";
    char zone[64] = "Asia/Shanghai";

    FILE *fp = fopen("/etc/config/system", "re");
    if (fp) {
        char line[256];
        while (fgets(line, sizeof(line), fp)) {
            char k[32], v[64];
            if (sscanf(line, " option %31s %63s", k, v) == 2) {
                char *s = v;
                size_t l = strlen(s);
                if (l >= 2 && (s[0] == '\'' || s[0] == '"')) {
                    s++;
                    l--;
                    if (l > 0 && (s[l - 1] == '\'' || s[l - 1] == '"')) s[l - 1] = '\0';
                }
                if (strcmp(k, "hostname") == 0 && s[0]) snprintf(hostname, sizeof(hostname), "%s", s);
                else if (strcmp(k, "timezone") == 0 && s[0]) snprintf(tz, sizeof(tz), "%s", s);
                else if (strcmp(k, "zonename") == 0 && s[0]) snprintf(zone, sizeof(zone), "%s", s);
            }
        }
        fclose(fp);
    }

    char out[80];
    snprintf(out, sizeof(out), "%s\n", hostname);
    (void)write_text("/proc/sys/kernel/hostname", out);
    snprintf(out, sizeof(out), "%s\n", tz);
    (void)write_text("/tmp/TZ", out);

    char zpath[128];
    snprintf(zpath, sizeof(zpath), "/usr/share/zoneinfo/%s", zone);
    if (access(zpath, R_OK) == 0) {
        (void)unlink("/tmp/localtime");
        (void)symlink(zpath, "/tmp/localtime");
    }
}

static void create_by_name_links(void) {
    int fd = open("/proc/cmdline", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    char buf[2048];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return;
    buf[n] = '\0';

    const char *p = strstr(buf, "partitions=");
    if (!p) return;
    p += 11;
    const char *end = p;
    while (*end && *end != ' ' && *end != '\n' && *end != '\t') end++;

    char parts[1024];
    size_t plen = (size_t)(end - p);
    if (plen >= sizeof(parts)) plen = sizeof(parts) - 1;
    memcpy(parts, p, plen);
    parts[plen] = '\0';

    mkdir("/dev/by-name", 0755);
    char *save = NULL;
    for (char *tok = strtok_r(parts, ":", &save); tok; tok = strtok_r(NULL, ":", &save)) {
        char *at = strchr(tok, '@');
        if (!at) continue;
        *at = '\0';
        const char *name = tok;
        const char *dev = at + 1;
        char target[128], linkpath[128];
        snprintf(target, sizeof(target), "/dev/%s", dev);
        snprintf(linkpath, sizeof(linkpath), "/dev/by-name/%s", name);
        (void)unlink(linkpath);
        (void)symlink(target, linkpath);
    }
}

/* ---- exFAT BLKBSZSET(512) + buffered pread() prefetch ---- */

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static void pread_range(int fd, uint64_t off, uint64_t len, uint8_t *buf, size_t bufsz) {
    while (len > 0) {
        size_t chunk = (len > bufsz) ? bufsz : (size_t)len;
        ssize_t r = pread(fd, buf, chunk, (off_t)off);
        if (r <= 0) break;
        off += (uint64_t)r;
        len -= (uint64_t)r;
    }
}

static int prefetch_exfat_fd(int fd) {
    uint8_t bs[512];
    if (pread(fd, bs, 512, 0) != 512) return -1;
    if (memcmp(bs + 3, "EXFAT   ", 8) != 0) return -2;

    uint32_t sec_shift = bs[108];
    uint32_t clu_shift = bs[109];
    if (sec_shift < 9 || sec_shift > 12 || clu_shift > 16) return -3;

    int sec_size = 1 << sec_shift;
    uint64_t clu_size = (uint64_t)sec_size << clu_shift;
    uint64_t heap_off = (uint64_t)rd32(bs + 88) << sec_shift;
    uint32_t clu_cnt = rd32(bs + 92);
    uint32_t root_clu = rd32(bs + 96);

    if (ioctl(fd, BLKBSZSET, &sec_size) != 0) return -4;

    size_t bufsz = 262144;
    uint8_t *buf = malloc(bufsz);
    if (!buf) return -5;

    pread_range(fd, 0, (uint64_t)sec_size * 12ULL, buf, bufsz);
    if (root_clu >= 2) {
        uint64_t root_off = heap_off + (uint64_t)(root_clu - 2) * clu_size;
        size_t rlen = (clu_size > bufsz) ? bufsz : (size_t)clu_size;
        ssize_t n = pread(fd, buf, rlen, (off_t)root_off);

        uint32_t bm_clu = 0, up_clu = 0;
        uint64_t bm_len = 0, up_len = 0;
        if (n >= 32) {
            for (ssize_t off = 0; off + 32 <= n; off += 32) {
                uint8_t type = buf[off];
                if (type == 0x00) break;
                if (type == 0x81) {
                    bm_clu = rd32(buf + off + 20);
                    bm_len = rd64(buf + off + 24);
                } else if (type == 0x82) {
                    up_clu = rd32(buf + off + 20);
                    up_len = rd64(buf + off + 24);
                }
            }
        }
        if (bm_clu >= 2 && bm_len > 0 && bm_len <= 16ULL * 1024 * 1024) {
            uint64_t boff = heap_off + (uint64_t)(bm_clu - 2) * clu_size;
            uint64_t aligned = (bm_len + (uint64_t)sec_size - 1) & ~((uint64_t)sec_size - 1);
            pread_range(fd, boff, aligned, buf, bufsz);
        } else {
            uint64_t est = ((uint64_t)clu_cnt + 7) / 8;
            if (est > 4ULL * 1024 * 1024) est = 4ULL * 1024 * 1024;
            pread_range(fd, heap_off, est, buf, bufsz);
        }
        if (up_clu >= 2 && up_len > 0 && up_len <= 1024ULL * 1024) {
            uint64_t uoff = heap_off + (uint64_t)(up_clu - 2) * clu_size;
            uint64_t aligned = (up_len + (uint64_t)sec_size - 1) & ~((uint64_t)sec_size - 1);
            pread_range(fd, uoff, aligned, buf, bufsz);
        }
    }
    free(buf);
    return 0;
}

static int sd_slot_known_empty(void) {
    int fd = open("/sys/kernel/debug/gpio", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char buf[4096];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = '\0';
    const char *p = strstr(buf, "|cd");
    if (!p) return 0;
    const char *eol = strchr(p, '\n');
    size_t len = eol ? (size_t)(eol - p) : strlen(p);
    char line[128];
    if (len >= sizeof(line)) len = sizeof(line) - 1;
    memcpy(line, p, len);
    line[len] = '\0';
    return (strstr(line, "in  hi") != NULL);
}

static int sector0_is_superfloppy(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    uint8_t bs[512];
    ssize_t n = pread(fd, bs, 512, 0);
    close(fd);
    if (n != 512) return 0;
    if (memcmp(bs + 3, "EXFAT   ", 8) == 0) return 1;
    if (memcmp(bs + 54, "FAT", 3) == 0 || memcmp(bs + 82, "FAT32", 5) == 0) {
        /* Validate FAT BPB: jump opcode, 512 B sectors, power-of-2 sectors/cluster, valid media byte */
        uint32_t bps = (uint32_t)bs[11] | ((uint32_t)bs[12] << 8);
        uint32_t spc = bs[13];
        int valid_bpb = (bs[0] == 0xeb || bs[0] == 0xe9) &&
                        bps == 512 && spc != 0 && (spc & (spc - 1)) == 0 && bs[21] >= 0xf0;
        if (valid_bpb) return 1;
    }
    return 0;
}

static int mount_sdcard_worker(uint64_t t_init, uint64_t freq) {
    struct stat st;
    const char *dev = NULL;
    int saw_disk_at = -1;

    if (stat("/dev/mmcblk1", &st) != 0 && sd_slot_known_empty()) {
        write_text("/tmp/.baseos/t_sd", "sd_dev=none slot=empty\n");
        return 1;
    }

    for (int i = 0; i < 1500; i++) {
        if (stat("/dev/mmcblk1p1", &st) == 0) {
            dev = "/dev/mmcblk1p1";
            break;
        }
        if (stat("/dev/mmcblk1", &st) == 0) {
            if (saw_disk_at < 0) saw_disk_at = i;
            /* Wait 250 ms after seeing mmcblk1 and only pick whole disk if sector 0 is a superfloppy */
            if (i - saw_disk_at >= 125 && sector0_is_superfloppy("/dev/mmcblk1")) {
                dev = "/dev/mmcblk1";
                break;
            }
        }
        sleep_ms(2);
    }
    uint64_t t_ready = cntvct();
    if (!dev) return 1;

    int fd = open(dev, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 2;

    uint8_t bs[512];
    ssize_t n = pread(fd, bs, 512, 0);
    int rc = -1;
    const char *fstype = "unknown";

    if (n == 512 && memcmp(bs + 3, "EXFAT   ", 8) == 0) {
        fstype = "exfat";
        (void)prefetch_exfat_fd(fd);
        rc = mount(dev, "/mnt/SDCARD", "exfat", MS_RELATIME, "iocharset=utf8");
        close(fd);
    } else if (n == 512 &&
               (memcmp(bs + 54, "FAT", 3) == 0 || memcmp(bs + 82, "FAT32", 5) == 0)) {
        fstype = "vfat";
        close(fd);
        rc = mount(dev, "/mnt/SDCARD", "vfat", MS_RELATIME, "iocharset=utf8,errors=continue");
    } else {
        close(fd);
        return 3;
    }

    uint64_t t_done = cntvct();
    char msg[256];
    snprintf(msg, sizeof(msg), "sd_dev=%s fs=%s ready=%.1fms mnt=%.1fms rc=%d\n",
             dev, fstype, ticks_ms(t_ready - t_init, freq), ticks_ms(t_done - t_ready, freq), rc);
    write_text("/tmp/.baseos/t_sd", msg);
    return (rc == 0) ? 0 : 4;
}

static void run_cmd(char *const argv[], int wait_done) {
    pid_t pid = fork();
    if (pid == 0) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            dup2(dn, 0);
            dup2(dn, 1);
            dup2(dn, 2);
            if (dn > 2) close(dn);
        }
        execv(argv[0], argv);
        _exit(127);
    }
    if (pid > 0 && wait_done) {
        int st;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    }
}

static void run_sh(const char *cmd, int wait_done) {
    char *argv[] = {"/bin/sh", "-c", (char *)cmd, NULL};
    run_cmd(argv, wait_done);
}

static void remount_sync_checked(const char *path) {
    if (!fstab_wants_sync(path)) return;
    if (mount(NULL, path, NULL, MS_REMOUNT | MS_SYNCHRONOUS | MS_RELATIME, NULL) != 0) {
        sleep_ms(50);
        if (mount(NULL, path, NULL, MS_REMOUNT | MS_SYNCHRONOUS | MS_RELATIME, NULL) != 0) {
            char msg[128];
            snprintf(msg, sizeof(msg), "<3>BASEOS_INIT: remount,sync failed on %s (errno=%d)\n", path, errno);
            klog(msg);
        }
    }
}

static void run_t3_background(void) {
    int dn = open("/dev/null", O_RDWR);
    if (dn >= 0) {
        dup2(dn, 0);
        dup2(dn, 1);
        dup2(dn, 2);
        if (dn > 2) close(dn);
    }

    /* Lower priority so frontend gets priority for its first frame. */
    (void)setpriority(PRIO_PROCESS, 0, 5);

    /* 1. Copy T3 assets from /tmp/.p8_old into tmpfs and detach p8 cleanly. */
    if (copy_file("/tmp/.p8_old/sbin/procd-child", "/tmp/.baseos/procd-child", 0755) != 0)
        klog("<3>BASEOS_INIT: copy procd-child failed\n");
    if (copy_file("/tmp/.p8_old/lib/modules/a133_late_usb.ko", "/tmp/.baseos/a133_late_usb.ko", 0644) != 0)
        klog("<3>BASEOS_INIT: copy a133_late_usb.ko failed\n");
    if (copy_file("/tmp/.p8_old/lib/modules/a133_late_sdc1.ko", "/tmp/.baseos/a133_late_sdc1.ko", 0644) != 0)
        klog("<3>BASEOS_INIT: copy a133_late_sdc1.ko failed\n");
    (void)umount2("/tmp/.p8_old", MNT_DETACH);
    (void)rmdir("/tmp/.p8_old");

    /* 2. Restore stock rw,sync durability according to this model's /etc/config/fstab. */
    remount_sync_checked("/overlay");
    remount_sync_checked("/mnt/UDISK");

    /* 3. Start ubusd + procd-child right away. */
    {
        char *ub_argv[] = {"/sbin/ubusd", NULL};
        run_cmd(ub_argv, 0);
        for (int i = 0; i < 100; i++) {
            if (access("/var/run/ubus.sock", F_OK) == 0) break;
            sleep_ms(10);
        }
        char *pc_argv[] = {"/tmp/.baseos/procd-child", NULL};
        run_cmd(pc_argv, 0);
        if (access("/etc/hotplug.json", R_OK) == 0) {
            char *hp_argv[] = {"/tmp/.baseos/procd-child", "-h", "/etc/hotplug.json", NULL};
            run_cmd(hp_argv, 0);
        }
        sleep_ms(40);
    }

    /* 4. Sub-worker A: deferred sdc1 SDIO + Wi-Fi (xradio) immediately. */
    if (fork() == 0) {
        if (load_module("/tmp/.baseos/a133_late_sdc1.ko", "") != 0)
            klog("<3>BASEOS_INIT: a133_late_sdc1.ko load failed\n");
        (void)load_module("/lib/modules/4.9.191/xradio_mac.ko", "");
        (void)load_module("/lib/modules/4.9.191/xradio_core.ko", "");
        (void)load_module("/lib/modules/4.9.191/xradio_wlan.ko", "");
        _exit(0);
    }

    /* 5. Sub-worker B: ADB + web-installer trial timer + audio/short-press. */
    if (fork() == 0) {
        run_sh("/etc/init.d/adbd start", 1);
        run_sh("[ -e /etc/rc.d/S98startup-speeder-trial ] && /etc/init.d/startup-speeder-trial start", 1);
        run_sh("[ -x /usr/sbin/axp-off ] && /usr/sbin/axp-off --short-press", 1);
        run_sh("[ -f /etc/rc.local ] && /bin/sh /etc/rc.local", 1);
        sleep_ms(400);
        run_sh("pidof adbd >/dev/null || (/bin/adbd -D &)", 1);
        _exit(0);
    }

    /* 6. Sub-worker C: USB1 host (paced past first frame) + udevd + remaining stock daemons. */
    if (fork() == 0) {
        sleep_ms(450);
        if (load_module("/tmp/.baseos/a133_late_usb.ko", "") != 0)
            klog("<3>BASEOS_INIT: a133_late_usb.ko load failed\n");
        run_sh("/etc/init.d/sysctl start", 1);
        run_sh("/etc/init.d/system start", 1);
        run_sh("/etc/init.d/dbus start", 1);
        run_sh("/etc/init.d/log start", 1);
        run_sh("/etc/init.d/network start", 1);
        run_sh("/etc/init.d/hciattach start", 1);
        run_sh("/etc/init.d/udev start", 1);
        run_sh("/etc/init.d/mtp start", 1);
        run_sh("/etc/init.d/sysntpd start", 1);
        run_sh("/etc/init.d/cron start", 1);
        /* Fallback mount for NTFS or non-FAT/exFAT cards via stock 10-mount */
        run_sh("[ -b /dev/mmcblk1p1 ] && ! grep -q ' /mnt/SDCARD ' /proc/mounts && ACTION=add DEVNAME=mmcblk1p1 DEVTYPE=partition /bin/sh /etc/hotplug.d/block/10-mount", 1);
        run_sh("[ -b /dev/mmcblk1 ] && [ ! -b /dev/mmcblk1p1 ] && ! grep -q ' /mnt/SDCARD ' /proc/mounts && ACTION=add DEVNAME=mmcblk1 DEVTYPE=disk /bin/sh /etc/hotplug.d/block/10-mount", 1);
        run_sh("grep -q ' /mnt/SDCARD ' /proc/mounts && [ -x /usr/trimui/bin/init_lang.sh ] && /usr/trimui/bin/init_lang.sh", 1);
        _exit(0);
    }

    _exit(0);
}

static int quiesce_fs(const char *path) {
    if (g_shutdown_cmd) return 0;
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -1;
    int ok = 0;
    if (ioctl(fd, FIFREEZE, 0) == 0) {
        int thawed = 0;
        for (int i = 0; i < 5; i++) {
            if (ioctl(fd, FITHAW, 0) == 0 || errno == EINVAL) {
                thawed = 1;
                break;
            }
            sleep_ms(20);
        }
        if (!thawed) {
            char msg[128];
            snprintf(msg, sizeof(msg), "<2>BASEOS_INIT: FITHAW failed on %s (errno=%d)\n", path, errno);
            klog(msg);
            ok = -1;
        }
    }
    close(fd);
    return ok;
}

static void do_clean_shutdown(int cmd, int wdt_fd) {
    /* Clean shutdown before 5 s health point must NOT falsely trigger LNXF fallback. */
    clear_rtc_lnx_latch();
    if (wdt_fd >= 0) {
        (void)write(wdt_fd, "V", 1);
        close(wdt_fd);
    }
    sync();
    (void)kill(-1, SIGTERM);
    sleep_ms(300);
    (void)kill(-1, SIGKILL);
    sleep_ms(100);
    sync();
    (void)umount2("/mnt/SDCARD", MNT_DETACH);
    (void)mount(NULL, "/mnt/UDISK", NULL, MS_REMOUNT | MS_RDONLY, NULL);
    (void)mount(NULL, "/overlay", NULL, MS_REMOUNT | MS_RDONLY, NULL);
    (void)umount2("/mnt/UDISK", MNT_DETACH);
    sync();
    reboot(cmd);
    for (;;) sleep(60);
}

static int is_known_nextui_hook(void) {
    struct stat st;
    if (stat("/usr/trimui/bin/runtrimui.sh", &st) != 0 || st.st_size <= 0 || st.st_size > 1024)
        return 0;
    return file_contains("/usr/trimui/bin/runtrimui.sh", "# becomes /usr/trimui/bin/runtrimui.sh on tg5040/") &&
           file_contains("/usr/trimui/bin/runtrimui.sh", "UPDATER_PATH=/mnt/SDCARD/.tmp_update/updater");
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    uint64_t freq = cntfrq();
    uint64_t t_init = cntvct();

    /* --- T0: Virtual mounts & symlinks (~5 ms) --- */
    (void)mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    int cfd = open("/dev/console", O_RDWR);
    if (cfd >= 0) {
        dup2(cfd, 0);
        dup2(cfd, 1);
        dup2(cfd, 2);
        if (cfd > 2) close(cfd);
    }
    setenv("PATH", "/usr/sbin:/usr/bin:/sbin:/bin", 1);
    setenv("HOME", "/", 1);
    setenv("TERM", "linux", 1);

    (void)mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_NOATIME, NULL);
    (void)mount("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_NOATIME, NULL);
    (void)mount("tmpfs", "/tmp", "tmpfs", MS_NOSUID | MS_NODEV | MS_NOATIME, NULL);

    mkdir("/dev/pts", 0755);
    (void)mount("devpts", "/dev/pts", "devpts", MS_NOSUID | MS_NOEXEC | MS_RELATIME, "mode=600,ptmxmode=000");
    (void)mount("debugfs", "/sys/kernel/debug", "debugfs", MS_NOATIME, NULL);
    (void)mount("pstore", "/sys/fs/pstore", "pstore", MS_RELATIME, NULL);
    (void)mount("cgroup", "/sys/fs/cgroup", "cgroup", MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_RELATIME, "cpu");

    mkdir("/tmp/run", 0755);
    mkdir("/tmp/empty", 0700);
    mkdir("/tmp/lock", 0755);
    mkdir("/tmp/log", 0755);
    mkdir("/tmp/state", 0755);
    mkdir("/tmp/tmp", 01777);
    mkdir("/tmp/.uci", 0700);
    mkdir("/tmp/shm", 01777);
    mkdir("/tmp/.baseos", 0755);
    (void)unlink("/dev/shm");
    (void)symlink("/tmp/shm", "/dev/shm");
    (void)write_text("/tmp/resolv.conf.auto", "");
    (void)symlink("/tmp/resolv.conf.auto", "/tmp/resolv.conf");

    create_by_name_links();
    (void)unlink("/dev/root");
    (void)symlink("/dev/mmcblk0p5", "/dev/root");

    const struct timespec t1[2] = {{1, 0}, {1, 0}};
    (void)utimensat(AT_FDCWD, "/dev/input", t1, AT_SYMLINK_NOFOLLOW);

    int force_stock_ui = file_contains("/proc/cmdline", "baseos_force_stock_ui=1");
    uint64_t t_t0 = cntvct();

    /* --- T1: Parallel workers --- */
    pid_t gpu_pid = fork();
    if (gpu_pid < 0) fatal_reboot_to_stock("fork gpu");
    if (gpu_pid == 0) {
        uint64_t g0 = cntvct();
        int r1 = load_module("/lib/modules/pvrsrvkm.ko", "");
        int r2 = (r1 == 0) ? load_module("/lib/modules/dc_sunxi.ko", "") : -1;
        uint64_t g1 = cntvct();
        char b[128];
        snprintf(b, sizeof(b), "gpu_ms=%.1f r1=%d r2=%d\n", ticks_ms(g1 - g0, freq), r1, r2);
        write_text("/tmp/.baseos/t_gpu", b);
        _exit((r1 == 0 && r2 == 0) ? 0 : 1);
    }

    pid_t sd_pid = fork();
    if (sd_pid == 0) {
        _exit(mount_sdcard_worker(t_init, freq));
    }

    pid_t udisk_pid = fork();
    if (udisk_pid == 0) {
        uint64_t u0 = cntvct();
        int rc = mount("/dev/mmcblk0p10", "/mnt/UDISK", "ext4", MS_RELATIME, "data=ordered");
        uint64_t u1 = cntvct();
        char b[128];
        snprintf(b, sizeof(b), "udisk_ms=%.1f rc=%d\n", ticks_ms(u1 - u0, freq), rc);
        write_text("/tmp/.baseos/t_udisk", b);
        _exit(rc == 0 ? 0 : 1);
    }

    /* Core 0: Mount p5 (ro /rom), p6 (async /overlay, remounted sync in T3), and overlayfs (/newroot). */
    uint64_t p5_0 = cntvct();
    if (mount("/dev/mmcblk0p5", "/rom", "ext4", MS_RDONLY | MS_NOATIME, NULL) != 0)
        fatal_reboot_to_stock("mount p5 /rom");
    uint64_t p5_1 = cntvct();
    if (mount("/dev/mmcblk0p6", "/overlay", "ext4", MS_RELATIME, "data=ordered") != 0)
        fatal_reboot_to_stock("mount p6 /overlay");
    uint64_t p6_1 = cntvct();
    mkdir("/overlay/upper", 0755);
    mkdir("/overlay/work", 0755);
    if (mount("overlayfs:/overlay", "/newroot", "overlay", MS_NOATIME,
              "lowerdir=/rom,upperdir=/overlay/upper,workdir=/overlay/work") != 0)
        fatal_reboot_to_stock("mount overlay /newroot");
    uint64_t ov_1 = cntvct();

    /* --- T2: Join workers, pivot_root (defer p8 umount to T3), handoff --- */
    int st_gpu = -1, st_sd = -1, st_ud = -1;
    while (waitpid(gpu_pid, &st_gpu, 0) < 0 && errno == EINTR) {}
    if (sd_pid > 0) while (waitpid(sd_pid, &st_sd, 0) < 0 && errno == EINTR) {}
    if (udisk_pid > 0) while (waitpid(udisk_pid, &st_ud, 0) < 0 && errno == EINTR) {}
    uint64_t t_join = cntvct();

    if (!(WIFEXITED(st_gpu) && WEXITSTATUS(st_gpu) == 0))
        fatal_reboot_to_stock("gpu modules");

    int sd_ok = (sd_pid > 0 && WIFEXITED(st_sd) && WEXITSTATUS(st_sd) == 0);
    int ud_ok = (udisk_pid > 0 && WIFEXITED(st_ud) && WEXITSTATUS(st_ud) == 0);

    mkdir("/newroot/dev", 0755);
    mkdir("/newroot/proc", 0755);
    mkdir("/newroot/sys", 0755);
    mkdir("/newroot/tmp", 01777);
    mkdir("/newroot/rom", 0755);
    mkdir("/newroot/overlay", 0755);
    mkdir("/newroot/mnt", 0755);
    mkdir("/newroot/mnt/SDCARD", 0755);
    mkdir("/newroot/mnt/UDISK", 0755);

    if (mount("/dev", "/newroot/dev", NULL, MS_MOVE, NULL) != 0 ||
        mount("/proc", "/newroot/proc", NULL, MS_MOVE, NULL) != 0 ||
        mount("/sys", "/newroot/sys", NULL, MS_MOVE, NULL) != 0 ||
        mount("/tmp", "/newroot/tmp", NULL, MS_MOVE, NULL) != 0 ||
        mount("/rom", "/newroot/rom", NULL, MS_MOVE, NULL) != 0 ||
        mount("/overlay", "/newroot/overlay", NULL, MS_MOVE, NULL) != 0) {
        fatal_reboot_to_stock("MS_MOVE core mounts");
    }
    if (sd_ok && mount("/mnt/SDCARD", "/newroot/mnt/SDCARD", NULL, MS_MOVE, NULL) != 0) sd_ok = 0;
    if (ud_ok && mount("/mnt/UDISK", "/newroot/mnt/UDISK", NULL, MS_MOVE, NULL) != 0) ud_ok = 0;

    mkdir("/newroot/tmp/.p8_old", 0755);
    if (chdir("/newroot") != 0 || syscall(SYS_pivot_root, ".", "tmp/.p8_old") != 0)
        fatal_reboot_to_stock("pivot_root");
    if (chroot(".") != 0 || chdir("/") != 0)
        fatal_reboot_to_stock("chroot");

    /* Pin PID 1's ~132 KiB image in RAM so overwriting p8 during uninstall cannot SIGBUS PID 1. */
    (void)mlockall(MCL_CURRENT | MCL_FUTURE);

    apply_system_config();

    /* NativeSSH can start or stop sshd in auto.sh before background services run. */
    run_sh("for type in rsa ecdsa ed25519; do "
           "key=/etc/ssh/ssh_host_${type}_key; "
           "[ -f \"$key\" ] || /usr/bin/ssh-keygen -N '' -t \"$type\" -f \"$key\"; "
           "done; "
           "[ -x /etc/rc.d/S50sshd ] && [ \"$(/usr/trimui/bin/systemval enablessh)\" = 1 ] && "
           "exec /usr/sbin/sshd", 1);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig_shutdown;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGUSR2, &sa, NULL);
    sigaction(SIGUSR1, &sa, NULL);
    sa.sa_handler = on_sigchld;
    sa.sa_flags = SA_NOCLDSTOP;
    sigaction(SIGCHLD, &sa, NULL);

    uint64_t t_handoff = cntvct();
    {
        char kmsg[384];
        snprintf(kmsg, sizeof(kmsg),
                 "<5>BASEOS_INIT: t0=%.1fms p5=%.1fms p6=%.1fms ovfs=%.1fms join=%.1fms "
                 "handoff=%.1fms abs_init=%.1fms abs_handoff=%.1fms sd_ok=%d ud_ok=%d\n",
                 ticks_ms(t_t0 - t_init, freq),
                 ticks_ms(p5_1 - p5_0, freq),
                 ticks_ms(p6_1 - p5_1, freq),
                 ticks_ms(ov_1 - p6_1, freq),
                 ticks_ms(t_join - t_init, freq),
                 ticks_ms(t_handoff - t_init, freq),
                 ticks_ms(t_init, freq),
                 ticks_ms(t_handoff, freq),
                 sd_ok, ud_ok);
        klog(kmsg);
        write_text("/tmp/.baseos/summary", kmsg);
    }

    pid_t fe_pid = fork();
    if (fe_pid < 0) fatal_reboot_to_stock("fork frontend");
    if (fe_pid == 0) {
        setsid();
        if (force_stock_ui && access("/usr/trimui/bin/runtrimui-original.sh", R_OK) == 0) {
            char *s_argv[] = {"/bin/sh", "/usr/trimui/bin/runtrimui-original.sh", NULL};
            execv(s_argv[0], s_argv);
        }
        if (sd_ok && access("/mnt/SDCARD/.tmp_update/updater", F_OK) == 0 && is_known_nextui_hook()) {
            char *u_argv[] = {"/mnt/SDCARD/.tmp_update/updater", NULL};
            execv(u_argv[0], u_argv);
            char *sh_argv[] = {"/bin/sh", "/mnt/SDCARD/.tmp_update/updater", NULL};
            execv(sh_argv[0], sh_argv);
        }
        char *r_argv[] = {"/bin/sh", "/usr/trimui/bin/runtrimui.sh", NULL};
        execv(r_argv[0], r_argv);
        _exit(127);
    }

    if (fork() == 0) {
        run_t3_background();
        _exit(0);
    }

    int wdt_fd = -1;
    int fe_alive = 1;
    int health_ticks = 0;
    int health_passed = 0;
    int quiesced = 0;

    for (;;) {
        if (g_shutdown_cmd) {
            do_clean_shutdown(g_shutdown_cmd, wdt_fd);
        }

        int st;
        pid_t dead;
        while ((dead = waitpid(-1, &st, WNOHANG)) > 0) {
            if (dead == fe_pid) {
                fe_alive = 0;
            }
        }

        if (!health_passed) {
            health_ticks++;
            if (health_ticks >= 5) {
                int healthy = file_contains("/proc/mounts", "/dev/mmcblk0p6 /overlay ") &&
                              access("/dev/dri/renderD128", F_OK) == 0 &&
                              fe_alive;
                if (healthy) {
                    health_passed = 1;
                    clear_rtc_lnx_latch();
                    wdt_fd = open("/dev/watchdog", O_WRONLY | O_CLOEXEC);
                    if (wdt_fd >= 0) {
                        int timeout = 16;
                        (void)ioctl(wdt_fd, WDIOC_SETTIMEOUT, &timeout);
                        (void)ioctl(wdt_fd, WDIOC_KEEPALIVE, 0);
                        klog("<5>BASEOS_INIT: health passed, LNX1 cleared, watchdog armed & feeding\n");
                    } else {
                        klog("<5>BASEOS_INIT: health passed, LNX1 cleared (no /dev/watchdog)\n");
                    }
                } else if (health_ticks >= 15) {
                    /* Frontend never stayed alive for 5 s after 15 s -> fall back to stock p5! */
                    fatal_reboot_to_stock("frontend health timeout");
                }
            }
        } else {
            if (wdt_fd >= 0) {
                (void)ioctl(wdt_fd, WDIOC_KEEPALIVE, 0);
            }
            if (!quiesced && !g_shutdown_cmd && ++health_ticks >= 8) {
                quiesced = 1;
                int q1 = quiesce_fs("/overlay");
                int q2 = quiesce_fs("/mnt/UDISK");
                if (q1 == 0 && q2 == 0) {
                    klog("<5>BASEOS_INIT: quiesced /overlay and /mnt/UDISK journals\n");
                }
            }
        }

        sleep_ms(1000);
    }
    return 0;
}
