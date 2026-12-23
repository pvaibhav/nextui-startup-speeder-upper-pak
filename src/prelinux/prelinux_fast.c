/* Startup Speeder Upper v2.0.0: Pre-Linux C Runtime Hooks (TG3040 / TG4040 / TG5040).
 *
 * Uses per-model link addresses from generated model_cfg.h (zero hardcoded model offsets).
 */
#include <stdint.h>
#include <stddef.h>
#include "model_cfg.h"

#define PREL_ADDR      0x4a1f2000u
#define PREL_MAGIC     0x5052454cu
#define FDT_IDX_ADDR   0x4a1d0000u  /* ~30 KiB @ 0x4a1d0000..0x4a1d8000 (below SP 0x4a1eff00 & DTB 0x4a200000) */
#define TARGET_ADDR    0x4007f800u
#define MAX_BOOT_SECS  0x5c00u

#define RTC_GPR4_ADDR  0x07000110u
#define RTC_GPR5_ADDR  0x07000114u
#define RTC_GPR7_ADDR  0x0700011cu
#define WDT_MODE_ADDR  0x030090b8u

#define MAGIC_LNX1     0x4c4e5831u  /* "LNX1": p8 Linux boot armed (cleared after 5s health check) */
#define MAGIC_LNXF     0x4c4e5846u  /* "LNXF": p8 Linux boot failed -> pass unmodified boot_normal to stock p5 */

#define MAX_NODES      1024u
#define MAX_ALIASES    128u
#define PH_SLOTS       2048u        /* power of 2; ~906 phandles -> <45% load */

struct preload_state {
    uint32_t magic;
    uint32_t phase;       /* 0=none, 1=prefix_done, 2=all_done, 3=consumed, 0xee=aborted */
    uint32_t jd_matched;
    uint32_t desc_addr;
    uint32_t part_lba;
    uint32_t total_sec;
    uint32_t done_sec;
    uint32_t p7_skipped;
    uint32_t eth_skipped;
    uint32_t t_p0, t_p1, t_p2, t_p3;
    uint32_t boot_gpr4;
    uint32_t path_hits;
    uint32_t path_misses; /* index builds */
    uint32_t ph_hits;
    uint32_t ph_misses;   /* fallback calls */
    uint32_t fdt_invals;
    uint32_t boot_fnv;    /* sampled FNV-1a check: full 4 KiB head/tail + 64B-strided body */
    uint32_t booting_p8;  /* 1 when update_bootcmd redirected to bo_baseos (LNXF not latched) */
};

struct fdt_node_rec {
    int32_t  off;
    int16_t  first_child;
    int16_t  last_child;
    int16_t  next_sib;
    uint16_t pad;
};

struct fdt_alias_rec {
    uint32_t name_off;
    uint32_t val_off;
};

struct fdt_ph_rec {
    uint32_t phandle;
    int32_t  node_off;
};

struct fdt_index_area {
    uint32_t boot_gpr4;
    uint32_t valid;
    uint32_t blob;
    uint32_t off_struct;
    uint32_t off_strings;
    uint32_t sz_struct_be;
    uint32_t n_nodes;
    uint32_t n_aliases;
    struct fdt_node_rec  nodes[MAX_NODES];
    struct fdt_alias_rec aliases[MAX_ALIASES];
    struct fdt_ph_rec    phs[PH_SLOTS];
};

struct disk_part_info {
    uint32_t start;
    uint32_t size;
    uint32_t pad[30];
};

static inline uint32_t get_reloc_off(void) {
    uint32_t gd;
    asm volatile("mov %0, r9" : "=r"(gd));
    uint32_t flags = *(volatile uint32_t *)(gd + 4u);
    return (flags & 1u) ? *(volatile uint32_t *)(gd + 0x54u) : 0u;
}

static inline uint32_t uboot_fn(uint32_t link_addr) {
    return (link_addr + get_reloc_off()) | 1u;
}

static inline uint64_t read_cntpct(void) {
    uint32_t lo, hi;
    asm volatile("mrrc p15, 0, %0, %1, c14" : "=r"(lo), "=r"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static inline uint32_t read_cpsr(void) {
    uint32_t v;
    asm volatile("mrs %0, cpsr" : "=r"(v));
    return v;
}

static void wait_until(uint64_t deadline) {
    while ((int64_t)(read_cntpct() - deadline) < 0) {
        asm volatile("" ::: "memory");
    }
}

static int str_eq(const char *a, const char *b) {
    while (*a && *b) {
        if (*a != *b) return 0;
        a++; b++;
    }
    return *a == *b;
}

static int str_contains(const char *hay, const char *ndl) {
    if (!hay || !ndl) return 0;
    for (; *hay; hay++) {
        const char *h = hay, *n = ndl;
        while (*h && *n && *h == *n) { h++; n++; }
        if (*n == '\0') return 1;
    }
    return 0;
}

static int mem_eq(const void *a, const void *b, uint32_t n) {
    const uint8_t *p = a, *q = b;
    for (uint32_t i = 0; i < n; i++) if (p[i] != q[i]) return 0;
    return 1;
}

static inline uint32_t be32(uint32_t v) {
    return __builtin_bswap32(v);
}

static uint32_t fnv1a_boot_integrity(uint32_t base_addr, uint32_t total_sec) {
    const uint32_t *words = (const uint32_t *)base_addr;
    uint32_t total_words = total_sec << 7; /* 512 / 4 = 128 words per sector */
    uint32_t h = 2166136261u;
    /* Full first 4 KiB header */
    for (uint32_t i = 0; i < 1024u; i++) {
        h ^= words[i];
        h *= 16777619u;
    }
    /* Full-image 64-byte cacheline-strided coverage */
    for (uint32_t i = 1024u; i + 1024u < total_words; i += 16u) {
        h ^= words[i];
        h *= 16777619u;
    }
    /* Full last 4 KiB tail */
    for (uint32_t i = total_words - 1024u; i < total_words; i++) {
        h ^= words[i];
        h *= 16777619u;
    }
    return h;
}

static inline struct fdt_index_area *get_fdt_idx(void) {
    struct fdt_index_area *ia = (struct fdt_index_area *)FDT_IDX_ADDR;
    uint32_t cur = *(volatile uint32_t *)RTC_GPR4_ADDR;
    if (ia->boot_gpr4 != cur) {
        ia->boot_gpr4 = cur;
        ia->valid = 0u;
        volatile struct preload_state *st = (void *)PREL_ADDR;
        if (st->boot_gpr4 != cur) {
            uint32_t *p = (uint32_t *)PREL_ADDR;
            for (uint32_t i = 0; i < 24u; i++) p[i] = 0;
            st->boot_gpr4 = cur;
        }
    }
    return ia;
}

typedef void *(*blk_get_dev_fn)(const char *, int);
typedef int (*part_info_fn)(void *, const char *, struct disk_part_info *);
typedef uint32_t (*blk_read_fn)(void *, uint32_t, uint32_t, void *);
typedef uint32_t (*u32_u32_fn)(uint32_t);
typedef int (*run_cmd_fn)(const char *, int);
typedef int (*env_set_fn)(const char *, const char *);
typedef const char *(*env_get_fn)(const char *);
typedef int (*fdt_path_len_fn)(const void *, const char *, int);
typedef int (*fdt_prop_off_fn)(const void *, int);
typedef void (*fdt_fixup_eth_fn)(void *);
typedef void *(*memmove_fn)(void *, const void *, uint32_t);
typedef int (*fdt_chk_fn)(const void *);
typedef int (*fdt_next_node_fn)(const void *, int, int *);
typedef uint32_t (*fdt_get_ph_fn)(const void *, int);

/* =================== P0-1 / P0-5 / p8 BOOT-LOOP GUARD HOOKS =================== */

/* Called from asm_boot_jump_clear right before SMC 0x8000ff04 (when flag == 0). */
void c_before_linux_jump(void) {
    volatile struct preload_state *st = (void *)PREL_ADDR;
    *(volatile uint32_t *)WDT_MODE_ADDR = 0u;
    *(volatile uint32_t *)RTC_GPR7_ADDR = 0u;
    if (st->booting_p8 == 1u) {
        *(volatile uint32_t *)RTC_GPR5_ADDR = MAGIC_LNX1;
    }
    asm volatile("dsb sy" ::: "memory");
}

/* Hook @ ADDR_UPDATE_BOOTCMD_SET (replaces bl env_set("bootcmd", val)).
 * boot_normal always remains at TrimUI's factory value so EVERY stock U-Boot path
 * (FAIL latch, Vol+-/LRADC held, sector-24576 fallback, or mid-install power cut)
 * boots unmodified stock p5 Linux.
 *
 * 1. If bootcmd is NOT normal boot (e.g. boot_fastboot / boot_recovery), disarm WDT & clear PEND.
 * 2. If previous p8 boot panicked/failed before 5s health check (RTC_GPR5 == "LNX1"),
 *    latch "LNXF" and pass unmodified val ("run setargs_mmc boot_normal") through to stock p5.
 * 3. If bo_baseos exists in env and LNXF is NOT latched, set booting_p8=1 and redirect
 *    bootcmd to "run setargs_mmc bo_baseos". */
int c_hook_update_bootcmd(const char *name, const char *val) {
    (void)get_fdt_idx();
    volatile struct preload_state *st = (void *)PREL_ADDR;
    env_set_fn do_env_set = (env_set_fn)uboot_fn(ADDR_ENV_SET);
    env_get_fn do_env_get = (env_get_fn)uboot_fn(ADDR_ENV_GET);

    st->booting_p8 = 0u;
    if (!val || !str_contains(val, "boot_normal")) {
        *(volatile uint32_t *)WDT_MODE_ADDR = 0u;
        *(volatile uint32_t *)RTC_GPR7_ADDR = 0u;
        asm volatile("dsb sy" ::: "memory");
        return do_env_set(name, val);
    }

    uint32_t gpr5 = *(volatile uint32_t *)RTC_GPR5_ADDR;
    if (gpr5 == MAGIC_LNX1) {
        *(volatile uint32_t *)RTC_GPR5_ADDR = MAGIC_LNXF;
        asm volatile("dsb sy" ::: "memory");
        gpr5 = MAGIC_LNXF;
    }
    if (gpr5 == MAGIC_LNXF) {
        return do_env_set(name, val);
    }

    const char *bb = do_env_get("bo_baseos");
    if (bb && bb[0] != '\0') {
        st->booting_p8 = 1u;
        return do_env_set(name, "run setargs_mmc bo_baseos");
    }
    return do_env_set(name, val);
}

/* =================== SINGLE-PASS DTB TREE + ALIAS + PHANDLE INDEX =================== */

static int build_fdt_index(struct fdt_index_area *ia, const void *blob) {
    const uint32_t *hdr = (const uint32_t *)blob;
    if (!blob || be32(hdr[0]) != 0xd00dfeedu) return 0;

    uint32_t off_struct  = be32(hdr[2]);
    uint32_t off_strings = be32(hdr[3]);
    uint32_t sz_struct   = be32(hdr[9]);
    if ((off_struct & 3u) || (sz_struct & 3u) || sz_struct < 8u) return 0;

    const uint8_t *base    = (const uint8_t *)blob;
    const uint32_t *p      = (const uint32_t *)(base + off_struct);
    const uint32_t *end    = (const uint32_t *)(base + off_struct + sz_struct);
    const char *strings    = (const char *)(base + off_strings);

    for (uint32_t i = 0; i < PH_SLOTS; i++) ia->phs[i].phandle = 0u;

    int16_t stack[16];
    uint32_t depth = 0u;
    uint32_t n_nodes = 0u;
    uint32_t n_aliases = 0u;
    int in_aliases = 0;

    while (p < end) {
        uint32_t tok = *p++;
        if (tok == 0x01000000u) {
            if (n_nodes >= MAX_NODES || depth >= 16u) return 0;
            int32_t noff = (int32_t)((const uint8_t *)(p - 1) - (base + off_struct));
            int16_t idx = (int16_t)n_nodes++;
            ia->nodes[idx].off = noff;
            ia->nodes[idx].first_child = -1;
            ia->nodes[idx].last_child  = -1;
            ia->nodes[idx].next_sib    = -1;

            if (depth > 0u) {
                int16_t par = stack[depth - 1u];
                int16_t lc = ia->nodes[par].last_child;
                if (lc < 0) ia->nodes[par].first_child = idx;
                else        ia->nodes[lc].next_sib     = idx;
                ia->nodes[par].last_child = idx;
            }

            const char *name = (const char *)p;
            if (depth == 1u && name[0] == 'a' && str_eq(name, "aliases")) {
                in_aliases = 1;
            }
            stack[depth++] = idx;

            const uint8_t *c = (const uint8_t *)p;
            while (*c) c++;
            p = (const uint32_t *)(((uintptr_t)(c + 4u)) & ~3u);
        } else if (tok == 0x02000000u) {
            if (depth == 0u) return 0;
            if (depth == 2u && in_aliases) in_aliases = 0;
            depth--;
        } else if (tok == 0x03000000u) {
            if (p + 2 > end) return 0;
            uint32_t plen    = be32(p[0]);
            uint32_t nameoff = be32(p[1]);
            const uint8_t *val = (const uint8_t *)(p + 2);
            if (in_aliases && depth == 2u) {
                if (n_aliases >= MAX_ALIASES) return 0;
                ia->aliases[n_aliases].name_off = nameoff;
                ia->aliases[n_aliases].val_off  = (uint32_t)(val - base);
                n_aliases++;
            } else if (plen == 4u && depth > 0u) {
                const char *pn = strings + nameoff;
                if ((pn[0] == 'p' && str_eq(pn, "phandle")) ||
                    (pn[0] == 'l' && str_eq(pn, "linux,phandle"))) {
                    uint32_t ph = be32(*(const uint32_t *)val);
                    if (ph != 0u && ph != 0xffffffffu) {
                        uint32_t slot = (ph * 2654435761u) & (PH_SLOTS - 1u);
                        int32_t cur_noff = ia->nodes[stack[depth - 1u]].off;
                        for (uint32_t k = 0; k < PH_SLOTS; k++) {
                            uint32_t s = (slot + k) & (PH_SLOTS - 1u);
                            if (ia->phs[s].phandle == 0u) {
                                ia->phs[s].phandle  = ph;
                                ia->phs[s].node_off = cur_noff;
                                break;
                            }
                            if (ia->phs[s].phandle == ph) break;
                        }
                    }
                }
            }
            p += 2u + ((plen + 3u) >> 2);
        } else if (tok == 0x04000000u) {
            continue;
        } else if (tok == 0x09000000u) {
            break;
        } else {
            return 0;
        }
    }

    if (n_nodes == 0u) return 0;
    ia->blob         = (uint32_t)(uintptr_t)blob;
    ia->off_struct   = off_struct;
    ia->off_strings  = off_strings;
    ia->sz_struct_be = hdr[9];
    ia->n_nodes      = n_nodes;
    ia->n_aliases    = n_aliases;
    ia->valid        = 1u;

    volatile struct preload_state *st = (void *)PREL_ADDR;
    st->path_misses++;
    return 1;
}

static inline int ensure_fdt_index(struct fdt_index_area *ia, const void *blob) {
    if (!blob) return 0;
    const uint32_t *hdr = (const uint32_t *)blob;
    if (ia->valid && ia->blob == (uint32_t)(uintptr_t)blob &&
        ia->sz_struct_be == hdr[9] && be32(hdr[0]) == 0xd00dfeedu &&
        ia->off_struct == be32(hdr[2]) && ia->off_strings == be32(hdr[3])) {
        return 1;
    }
    return build_fdt_index(ia, blob);
}

static int walk_indexed_path(const struct fdt_index_area *ia, const uint8_t *base,
                             int16_t cur, const char *p) {
    const uint8_t *st_base = base + ia->off_struct;
    while (*p && *p != ':') {
        while (*p == '/') p++;
        if (*p == '\0' || *p == ':') break;
        const char *seg = p;
        int has_at = 0;
        while (*p && *p != '/' && *p != ':') {
            if (*p == '@') has_at = 1;
            p++;
        }
        uint32_t slen = (uint32_t)(p - seg);
        int16_t ch = ia->nodes[cur].first_child;
        int16_t found = -1;
        while (ch >= 0) {
            const char *cname = (const char *)(st_base + ia->nodes[ch].off + 4u);
            if (mem_eq(cname, seg, slen)) {
                char tc = cname[slen];
                if (tc == '\0' || (tc == '@' && !has_at)) {
                    found = ch;
                    break;
                }
            }
            ch = ia->nodes[ch].next_sib;
        }
        if (found < 0) return -1;
        cur = found;
    }
    return ia->nodes[cur].off;
}

void *c_hook_fdt_memmove(void *dst, const void *src, uint32_t n) {
    if (dst != src && n > 0u) {
        struct fdt_index_area *ia = get_fdt_idx();
        if (ia->valid) {
            ia->valid = 0u;
            volatile struct preload_state *st = (void *)PREL_ADDR;
            st->fdt_invals++;
        }
    }
    memmove_fn mm = (memmove_fn)uboot_fn(ADDR_FDT_MEMMOVE);
    return mm(dst, src, n);
}

int c_hook_fdt_path_offset(const void *blob, const char *path) {
    struct fdt_index_area *ia = get_fdt_idx();
    volatile struct preload_state *st = (void *)PREL_ADDR;

    if (path && ensure_fdt_index(ia, blob)) {
        const uint8_t *base = (const uint8_t *)blob;
        const char *p = path;
        int16_t cur = 0;

        if (*p != '/') {
            const char *seg = p;
            while (*p && *p != '/' && *p != ':') p++;
            uint32_t alen = (uint32_t)(p - seg);
            const char *strings = (const char *)(base + ia->off_strings);
            const char *target = NULL;
            for (uint32_t i = 0; i < ia->n_aliases; i++) {
                const char *an = strings + ia->aliases[i].name_off;
                if (mem_eq(an, seg, alen) && an[alen] == '\0') {
                    target = (const char *)(base + ia->aliases[i].val_off);
                    break;
                }
            }
            if (!target) {
                st->path_hits++;
                return -5;
            }
            if (target[0] != '/') goto fallback;
            int toff = walk_indexed_path(ia, base, 0, target);
            if (toff < 0) {
                st->path_hits++;
                return toff;
            }
            if (*p == '\0' || *p == ':') {
                st->path_hits++;
                return toff;
            }
            int16_t tidx = -1;
            for (uint32_t i = 0; i < ia->n_nodes; i++) {
                if (ia->nodes[i].off == toff) { tidx = (int16_t)i; break; }
            }
            if (tidx < 0) goto fallback;
            cur = tidx;
        }
        int res = walk_indexed_path(ia, base, cur, p);
        if (res < 0 || *(const uint32_t *)(base + ia->off_struct + (uint32_t)res) == 0x01000000u) {
            st->path_hits++;
            return res;
        }
    }

fallback:
    st->ph_misses++;
    uint32_t len = 0;
    while (path[len]) len++;
    fdt_path_len_fn fn = (fdt_path_len_fn)uboot_fn(ADDR_FDT_PATH_LEN);
    return fn(blob, path, (int)len);
}

int c_hook_fdt_phandle(const void *blob, uint32_t phandle) {
    if (phandle == 0u || phandle == 0xffffffffu) return -6;
    struct fdt_index_area *ia = get_fdt_idx();
    volatile struct preload_state *st = (void *)PREL_ADDR;

    if (ensure_fdt_index(ia, blob)) {
        const uint8_t *base = (const uint8_t *)blob;
        uint32_t slot = (phandle * 2654435761u) & (PH_SLOTS - 1u);
        for (uint32_t k = 0; k < PH_SLOTS; k++) {
            uint32_t s = (slot + k) & (PH_SLOTS - 1u);
            uint32_t kph = ia->phs[s].phandle;
            if (kph == 0u) {
                st->ph_hits++;
                return -1;
            }
            if (kph == phandle) {
                int32_t off = ia->phs[s].node_off;
                if (*(const uint32_t *)(base + ia->off_struct + (uint32_t)off) == 0x01000000u) {
                    st->ph_hits++;
                    return off;
                }
                break;
            }
        }
    }

    st->ph_misses++;
    fdt_chk_fn chk = (fdt_chk_fn)uboot_fn(ADDR_FDT_CHK);
    int err = chk(blob);
    if (err != 0) return err;
    fdt_next_node_fn next_n = (fdt_next_node_fn)uboot_fn(ADDR_FDT_NEXT_NODE);
    fdt_get_ph_fn get_ph = (fdt_get_ph_fn)uboot_fn(ADDR_FDT_GET_PH);
    int off = -1;
    for (;;) {
        off = next_n(blob, off, NULL);
        if (off < 0) return off;
        if (get_ph(blob, off) == phandle) return off;
    }
}

/* =================== PANEL & FOREGROUND KERNEL OVERLAP HOOKS =================== */

#if CFG_HAS_JD9168
void c_mark_jd9168(void) {
    volatile struct preload_state *st = (void *)PREL_ADDR;
    st->jd_matched = 1u;
}

uint32_t c_is_jd9168_matched(void) {
    volatile struct preload_state *st = (void *)PREL_ADDR;
    return st->jd_matched == 1u;
}
#endif

void c_hook_power_wait(uint32_t ms) {
    uint64_t t0 = read_cntpct();
    uint64_t deadline = t0 + (uint64_t)ms * 24000ull;
    (void)get_fdt_idx();
    volatile struct preload_state *st = (void *)PREL_ADDR;

    uint32_t work_mode = *(volatile uint32_t *)0x4a0000e0u;
    uint32_t storage   = *(volatile uint32_t *)0x4a0000e4u;
    if (ms != CFG_PWR_WAIT_MS || work_mode != 0u || storage != 2u ||
        (read_cpsr() & 0x1fu) != 0x13u || st->magic == PREL_MAGIC) {
        wait_until(deadline);
        return;
    }

    st->magic = PREL_MAGIC;
    st->phase = 0xee;
    st->t_p0 = (uint32_t)t0;

    blk_get_dev_fn blk_get_dev = (blk_get_dev_fn)uboot_fn(ADDR_BLK_GET_DEV);
    part_info_fn part_by_name  = (part_info_fn)uboot_fn(ADDR_PART_BY_NAME);
    void *desc = blk_get_dev("sunxi_flash", 0);
    if (!desc) { wait_until(deadline); return; }

    struct disk_part_info info;
    if (part_by_name(desc, "boot", &info) < 0 || info.size < CFG_PREFIX_SECS) {
        wait_until(deadline);
        return;
    }

    blk_read_fn bread = *(blk_read_fn *)((uint8_t *)desc + 0x78u);
    if (!bread) { wait_until(deadline); return; }

    if (bread(desc, info.start, 0x40u, (void *)TARGET_ADDR) != 0x40u) {
        wait_until(deadline);
        return;
    }

    const uint8_t *hdr = (const uint8_t *)TARGET_ADDR;
    uint32_t kernel_addr = *(const uint32_t *)(hdr + 12u);
    uint32_t page_size   = *(const uint32_t *)(hdr + 36u);
    if (!mem_eq(hdr, "ANDROID!", 8u) || page_size != 0x800u || kernel_addr != 0x40080000u) {
        wait_until(deadline);
        return;
    }

    u32_u32_fn android_end = (u32_u32_fn)uboot_fn(ADDR_ANDROID_END);
    u32_u32_fn cert_len    = (u32_u32_fn)uboot_fn(ADDR_CERT_LEN);
    uint32_t end_addr = android_end(TARGET_ADDR);
    if (end_addr <= TARGET_ADDR) { wait_until(deadline); return; }
    uint32_t total_bytes = (end_addr - TARGET_ADDR) + cert_len(TARGET_ADDR);
    uint32_t total_sec = (total_bytes + 511u) >> 9;
    if (total_sec < CFG_PREFIX_SECS || total_sec > info.size || total_sec > MAX_BOOT_SECS) {
        wait_until(deadline);
        return;
    }

    uint32_t rem_pre = CFG_PREFIX_SECS - 0x40u;
    if (bread(desc, info.start + 0x40u, rem_pre, (void *)(TARGET_ADDR + 0x8000u)) != rem_pre) {
        wait_until(deadline);
        return;
    }

    st->desc_addr = (uint32_t)(uintptr_t)desc;
    st->part_lba  = info.start;
    st->total_sec = total_sec;
    st->done_sec  = CFG_PREFIX_SECS;
    st->phase     = 1u;
    st->t_p1      = (uint32_t)read_cntpct();

    wait_until(deadline);
}

/* Overlaps remaining boot.img read inside SLPOUT delay (>= 100 ms: 120 ms jd9168, 250 ms gh7003,
 * or 120 ms Smart Pro panels), always preserving full electrical delay via wait_until(deadline). */
void c_hook_panel_delay(uint32_t ms) {
    uint64_t t0 = read_cntpct();
    uint64_t deadline = t0 + (uint64_t)ms * 24000ull;
    volatile struct preload_state *st = (void *)PREL_ADDR;

    if (st->magic == PREL_MAGIC && st->phase == 1u &&
        ms >= 100u && (read_cpsr() & 0x1fu) == 0x13u) {
        st->t_p2 = (uint32_t)t0;
        void *desc = (void *)(uintptr_t)st->desc_addr;
        blk_read_fn bread = *(blk_read_fn *)((uint8_t *)desc + 0x78u);
        uint32_t rem = st->total_sec - st->done_sec;
        uint32_t dst = TARGET_ADDR + (st->done_sec << 9);
        if (bread && rem > 0u && bread(desc, st->part_lba + st->done_sec, rem, (void *)dst) == rem) {
            st->done_sec = st->total_sec;
            st->boot_fnv = fnv1a_boot_integrity(TARGET_ADDR, st->total_sec);
            st->phase = 2u;
        } else {
            st->phase = 0xee;
        }
        st->t_p3 = (uint32_t)read_cntpct();
    }

    wait_until(deadline);
}

int c_flash_read_check(void *desc, const char *name, struct disk_part_info *info,
                       uint32_t dst_addr, uint32_t explicit_len) {
    part_info_fn part_by_name = (part_info_fn)uboot_fn(ADDR_PART_BY_NAME);
    int rc = part_by_name(desc, name, info);
    if (rc < 0) return rc;

    volatile struct preload_state *st = (void *)PREL_ADDR;
    if (st->magic == PREL_MAGIC && st->phase == 2u &&
        dst_addr == TARGET_ADDR && explicit_len == 0u &&
        info->start == st->part_lba && str_eq(name, "boot") &&
        mem_eq((const void *)TARGET_ADDR, "ANDROID!", 8u) &&
        fnv1a_boot_integrity(TARGET_ADDR, st->total_sec) == st->boot_fnv) {
        st->phase = 3u;
        return 0x7fffffff;
    }
    return rc;
}

int c_hook_uli_fatls(const char *cmd, int flag) {
    volatile struct preload_state *st = (void *)PREL_ADDR;
    blk_get_dev_fn blk_get_dev = (blk_get_dev_fn)uboot_fn(ADDR_BLK_GET_DEV);
    part_info_fn part_by_name  = (part_info_fn)uboot_fn(ADDR_PART_BY_NAME);
    void *desc = blk_get_dev("sunxi_flash", 0);
    if (desc) {
        struct disk_part_info info;
        blk_read_fn bread = *(blk_read_fn *)((uint8_t *)desc + 0x78u);
        uint8_t sec0[512] __attribute__((aligned(64)));
        if (bread && part_by_name(desc, "private", &info) >= 0 && info.size > 0 &&
            bread(desc, info.start, 1u, sec0) == 1u) {
            if (sec0[510] != 0x55u || sec0[511] != 0xaau) {
                st->p7_skipped = 1u;
                return 1;
            }
        }
    }
    run_cmd_fn run_cmd = (run_cmd_fn)uboot_fn(ADDR_RUN_COMMAND);
    return run_cmd(cmd, flag);
}

void c_hook_eth_fixup(void *blob) {
    volatile struct preload_state *st = (void *)PREL_ADDR;
    fdt_prop_off_fn first_pr = (fdt_prop_off_fn)uboot_fn(ADDR_FDT_FIRST_PROP);
    fdt_prop_off_fn next_pr  = (fdt_prop_off_fn)uboot_fn(ADDR_FDT_NEXT_PROP);

    int aliases = c_hook_fdt_path_offset(blob, "/aliases");
    if (aliases >= 0) {
        const uint32_t *hdr = (const uint32_t *)blob;
        if (be32(hdr[0]) == 0xd00dfeedu) {
            const uint8_t *base = (const uint8_t *)blob;
            uint32_t off_struct  = be32(hdr[2]);
            uint32_t off_strings = be32(hdr[3]);
            int found = 0;
            for (int po = first_pr(blob, aliases); po >= 0; po = next_pr(blob, po)) {
                const uint32_t *pr = (const uint32_t *)(base + off_struct + (uint32_t)po);
                uint32_t nameoff = be32(pr[2]);
                const char *pname = (const char *)(base + off_strings + nameoff);
                if (mem_eq(pname, "ethernet", 8u)) {
                    found = 1;
                    break;
                }
            }
            if (!found) {
                st->eth_skipped = 1u;
                return;
            }
        }
    }
    fdt_fixup_eth_fn stock_eth = (fdt_fixup_eth_fn)uboot_fn(ADDR_ETH_FIXUP_FN);
    stock_eth(blob);
}
