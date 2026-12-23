/* repack_pkg: deterministic Allwinner TOC1 boot_package repacker and RTC latch helper.
 *
 * Usage:
 *   repack_pkg repack <stock.fex> <prod_fast.bin> <pkg.meta> <out.fex>
 *   repack_pkg clear-latches
 *   repack_pkg read-latches
 *
 * Repacks a verified stock TOC1 boot_package by appending prod_fast.bin immediately after
 * stock u-boot, updating the u-boot entry branch, lengths and Allwinner checksum, zeroing
 * burn_key and debug_mode in the DTB, realigning TOC1 items on 0x400 boundaries, and
 * recomputing the TOC1 package checksum. Produces a byte-for-byte deterministic package
 * matching tools/gen-prelinux.py's pinned tweaked_pkg_sha256.
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define STAMP           0x5f0a6c39U
#define TOC1_MAGIC_LO   0x89119800U
#define TOC1_HDR_SIZE   0x800U
#define TOC1_ENTRY_OFF  0x40U
#define TOC1_ENTRY_LEN  0x170U

#define RTC_BASE_PHYS   0x07000000UL
#define RTC_GPR5_OFF    0x114UL
#define RTC_GPR7_OFF    0x11cUL

static uint32_t get_le32(const uint8_t *p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_le32(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t)(v & 0xffU);
	p[1] = (uint8_t)((v >> 8) & 0xffU);
	p[2] = (uint8_t)((v >> 16) & 0xffU);
	p[3] = (uint8_t)((v >> 24) & 0xffU);
}

static uint32_t get_be32(const uint8_t *p) {
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void put_be32(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t)((v >> 24) & 0xffU);
	p[1] = (uint8_t)((v >> 16) & 0xffU);
	p[2] = (uint8_t)((v >> 8) & 0xffU);
	p[3] = (uint8_t)(v & 0xffU);
}

static uint32_t sunxi_sum(const uint8_t *buf, size_t len, size_t sum_off) {
	uint32_t acc = 0;
	for (size_t i = 0; i < len; i += 4) {
		acc += (i == sum_off) ? STAMP : get_le32(buf + i);
	}
	return acc;
}

static uint8_t *read_all(const char *path, size_t *out_len) {
	FILE *fp = fopen(path, "rb");
	if (!fp) return NULL;
	struct stat st;
	if (fstat(fileno(fp), &st) != 0 || st.st_size <= 0 || st.st_size > 16 * 1024 * 1024) {
		fclose(fp);
		return NULL;
	}
	size_t n = (size_t)st.st_size;
	uint8_t *buf = malloc(n);
	if (!buf) {
		fclose(fp);
		return NULL;
	}
	if (fread(buf, 1, n, fp) != n) {
		free(buf);
		fclose(fp);
		return NULL;
	}
	fclose(fp);
	*out_len = n;
	return buf;
}

struct pkg_meta {
	uint32_t uboot_size;
	uint32_t payload_size;
	uint32_t burn_key_off;
	uint32_t debug_mode_off;
	int have_ub, have_pl, have_bk, have_dm;
};

static int parse_meta(const char *path, struct pkg_meta *m) {
	memset(m, 0, sizeof(*m));
	FILE *fp = fopen(path, "r");
	if (!fp) return -1;
	char line[256];
	while (fgets(line, sizeof(line), fp)) {
		char key[64];
		unsigned long val;
		if (line[0] == '#' || line[0] == '\n') continue;
		if (sscanf(line, "%63s %lu", key, &val) == 2) {
			if (strcmp(key, "uboot_size") == 0) { m->uboot_size = (uint32_t)val; m->have_ub = 1; }
			else if (strcmp(key, "payload_size") == 0) { m->payload_size = (uint32_t)val; m->have_pl = 1; }
			else if (strcmp(key, "dtb_burn_key_off") == 0) { m->burn_key_off = (uint32_t)val; m->have_bk = 1; }
			else if (strcmp(key, "dtb_debug_mode_off") == 0) { m->debug_mode_off = (uint32_t)val; m->have_dm = 1; }
		}
	}
	fclose(fp);
	return (m->have_ub && m->have_pl && m->have_bk && m->have_dm) ? 0 : -1;
}

static int cmd_repack(const char *stock_path, const char *payload_path,
                      const char *meta_path, const char *out_path) {
	struct pkg_meta meta;
	if (parse_meta(meta_path, &meta) != 0) {
		fprintf(stderr, "repack_pkg: invalid meta file %s\n", meta_path);
		return 1;
	}
	size_t stock_len = 0, payload_len = 0;
	uint8_t *stock = read_all(stock_path, &stock_len);
	uint8_t *payload = read_all(payload_path, &payload_len);
	if (!stock || !payload) {
		fprintf(stderr, "repack_pkg: cannot read inputs\n");
		free(stock);
		free(payload);
		return 1;
	}

	if (stock_len < TOC1_HDR_SIZE || (stock_len & 3U) != 0 ||
	    memcmp(stock, "sunx", 4) != 0 ||
	    get_le32(stock + 0x10) != TOC1_MAGIC_LO) {
		fprintf(stderr, "repack_pkg: invalid TOC1 header\n");
		goto err;
	}
	uint32_t items_nr = get_le32(stock + 0x20);
	uint32_t valid_len = get_le32(stock + 0x24);
	if (items_nr != 4 || valid_len != stock_len ||
	    sunxi_sum(stock, valid_len, 0x14) != get_le32(stock + 0x14)) {
		fprintf(stderr, "repack_pkg: TOC1 checksum or layout mismatch\n");
		goto err;
	}
	if (payload_len > meta.payload_size || (meta.uboot_size & 0xfffU) != 0 ||
	    (meta.payload_size & 0xfffU) != 0) {
		fprintf(stderr, "repack_pkg: invalid payload/uboot sizes\n");
		goto err;
	}

	uint32_t new_ub_len = meta.uboot_size + meta.payload_size;
	size_t out_cap = stock_len + meta.payload_size + 0x4000U;
	uint8_t *out = calloc(1, out_cap);
	if (!out) goto err;
	memcpy(out, stock, TOC1_HDR_SIZE);
	size_t pos = TOC1_HDR_SIZE;

	int found_ub = 0, found_dtb = 0;
	for (uint32_t i = 0; i < items_nr; i++) {
		size_t hoff = TOC1_ENTRY_OFF + i * TOC1_ENTRY_LEN;
		char name[65];
		memcpy(name, stock + hoff, 64);
		name[64] = '\0';
		uint32_t doff = get_le32(stock + hoff + 64);
		uint32_t dlen = get_le32(stock + hoff + 68);
		if ((size_t)doff + dlen > stock_len) {
			fprintf(stderr, "repack_pkg: item %s out of bounds\n", name);
			free(out);
			goto err;
		}
		pos = (pos + 0x3ffU) & ~0x3ffU;

		if (strcmp(name, "u-boot") == 0) {
			if (dlen != meta.uboot_size || dlen < 0x640 ||
			    memcmp(stock + doff + 4, "uboot", 5) != 0) {
				fprintf(stderr, "repack_pkg: u-boot item mismatch\n");
				free(out);
				goto err;
			}
			if (pos + new_ub_len > out_cap) { free(out); goto err; }
			uint8_t *ub = out + pos;
			memcpy(ub, stock + doff, meta.uboot_size);
			uint32_t br = 0xea000000U | (((meta.uboot_size - 8U) >> 2) & 0x00ffffffU);
			put_le32(ub + 0x00, br);
			put_le32(ub + 0x14, new_ub_len);
			put_le32(ub + 0x18, new_ub_len);
			memcpy(ub + meta.uboot_size, payload, payload_len);
			put_le32(ub + 0x0c, sunxi_sum(ub, new_ub_len, 0x0c));
			put_le32(out + hoff + 64, (uint32_t)pos);
			put_le32(out + hoff + 68, new_ub_len);
			pos += new_ub_len;
			found_ub = 1;
		} else if (strcmp(name, "dtb") == 0) {
			if (pos + dlen > out_cap ||
			    meta.burn_key_off + 4 > dlen || meta.debug_mode_off + 4 > dlen ||
			    get_be32(stock + doff) != 0xd00dfeedU ||
			    get_be32(stock + doff + meta.burn_key_off) != 1U ||
			    get_be32(stock + doff + meta.debug_mode_off) != 8U) {
				fprintf(stderr, "repack_pkg: dtb item or field mismatch\n");
				free(out);
				goto err;
			}
			memcpy(out + pos, stock + doff, dlen);
			put_be32(out + pos + meta.burn_key_off, 0U);
			put_be32(out + pos + meta.debug_mode_off, 0U);
			put_le32(out + hoff + 64, (uint32_t)pos);
			put_le32(out + hoff + 68, dlen);
			pos += dlen;
			found_dtb = 1;
		} else {
			if (pos + dlen > out_cap) { free(out); goto err; }
			memcpy(out + pos, stock + doff, dlen);
			put_le32(out + hoff + 64, (uint32_t)pos);
			put_le32(out + hoff + 68, dlen);
			pos += dlen;
		}
	}

	if (!found_ub || !found_dtb) {
		fprintf(stderr, "repack_pkg: missing u-boot or dtb item\n");
		free(out);
		goto err;
	}

	pos = (pos + 0xfffU) & ~0xfffU;
	if (pos > out_cap) { free(out); goto err; }
	put_le32(out + 0x24, (uint32_t)pos);
	put_le32(out + 0x14, sunxi_sum(out, pos, 0x14));

	FILE *ofp = fopen(out_path, "wb");
	if (!ofp || fwrite(out, 1, pos, ofp) != pos || fflush(ofp) != 0 || fclose(ofp) != 0) {
		fprintf(stderr, "repack_pkg: failed writing %s\n", out_path);
		if (ofp) fclose(ofp);
		free(out);
		goto err;
	}
	free(out);
	free(stock);
	free(payload);
	return 0;

err:
	free(stock);
	free(payload);
	return 1;
}

static int cmd_latches(int clear) {
	int fd = open("/dev/mem", (clear ? O_RDWR : O_RDONLY) | O_SYNC);
	if (fd < 0) return 1;
	void *map = mmap(NULL, 4096, clear ? (PROT_READ | PROT_WRITE) : PROT_READ,
	                 MAP_SHARED, fd, RTC_BASE_PHYS);
	close(fd);
	if (map == MAP_FAILED) return 1;
	volatile uint32_t *gpr5 = (volatile uint32_t *)((uint8_t *)map + RTC_GPR5_OFF);
	volatile uint32_t *gpr7 = (volatile uint32_t *)((uint8_t *)map + RTC_GPR7_OFF);
	if (clear) {
		*gpr5 = 0;
		*gpr7 = 0;
#if defined(__aarch64__) || defined(__arm__)
		__asm__ volatile("dsb sy" ::: "memory");
#endif
	} else {
		printf("gpr5=0x%08x gpr7=0x%08x\n", *gpr5, *gpr7);
	}
	munmap(map, 4096);
	return 0;
}

int main(int argc, char **argv) {
	if (argc == 6 && strcmp(argv[1], "repack") == 0) {
		return cmd_repack(argv[2], argv[3], argv[4], argv[5]);
	}
	if (argc == 2 && strcmp(argv[1], "clear-latches") == 0) {
		return cmd_latches(1);
	}
	if (argc == 2 && strcmp(argv[1], "read-latches") == 0) {
		return cmd_latches(0);
	}
	fprintf(stderr, "usage: repack_pkg repack <stock> <payload> <meta> <out> | clear-latches | read-latches\n");
	return 2;
}
