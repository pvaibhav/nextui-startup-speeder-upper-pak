/* Startup Speeder Upper v2.0.1: Single-Image ARM Selector + Dynamic Early-MMU + Thumb-2 Hooks.
 *
 * Linked immediately after unmodified factory stock-u-boot.bin (PAYLOAD_BASE = 0x4a000000 + UBOOT_SIZE)
 * using per-model constants from generated model_cfg.h (TG3040, TG4040, TG5040).
 *
 * Safety invariants:
 *   1. Pure 16-bit halfword (ldrh/strh) patch verification & application (0 unaligned 32-bit
 *      accesses with MMU off on ARMv7 Strongly-Ordered memory).
 *   2. Physical recovery key check (PD20/PD21 Vol+- on TG3040/TG4040; LRADC key on TG5040) runs
 *      FIRST before RTC_GPR7 latch and WDT: clears FAIL/PEND/LNX latches and boots unmodified stock
 *      with NO watchdog so vendor eMMC reflash can never be interrupted.
 *   3. Boot-intent sanity checks (work_mode, storage_type, secureos, DRAM range, LRADC, RTC_GPR6)
 *      and all-or-none Pass-1 byte verification run BEFORE arming 16s WDT.
 *   4. WDT disarm + RTC_GPR7 clear hooked on:
 *        - boot_jump_linux (P0-5, right before SMC 0x8000ff04; also latches RTC_GPR5="LNX1" for p8)
 *        - sunxi_board_shutdown (P0-1, catches charger/low-battery power-off inside power_check!)
 *        - power_check return (P0-1, charger mode)
 *        - auto_update_check (P0-1, volume & RTC triggers)
 *        - update_bootcmd (P0-1 fastboot/recovery + persistent p8 LNX1->LNXF fallback to stock boot_normal)
 *   5. Panel cycle-2 skip strictly allowlisted to positively identified jd9168 (91 91 68 03) on
 *      TG3040/TG4040; all other panels execute the unmodified stock DSI power-off/on cycle.
 *   6. Zero USB code modified; all veneers live in verified all-zero header padding 0x4a000558..0x4a000600.
 */
#include "model_cfg.h"

.syntax unified
.arch armv7-a

.equ RTC_GPR4,        0x07000110
.equ RTC_GPR5,        0x07000114
.equ RTC_GPR6,        0x07000118
.equ RTC_GPR7,        0x0700011c

.equ WDT_CTRL,        0x030090b0
.equ WDT_CFG,         0x030090b4
.equ WDT_MODE,        0x030090b8
.equ WDT_KEY_RESTART, 0x000014af

.equ PD_CFG2,         0x0300b074
.equ PD_DAT,          0x0300b07c
.equ PD_PUL1,         0x0300b08c

.equ LRADC_INTS,      0x05070808
.equ LRADC_DATA0,     0x0507080c

.equ MAGIC_STOC,      0x53544f43  /* "STOC" -> one-shot forced unmodified stock */
.equ MAGIC_HANG,      0x48414e47  /* "HANG" -> one-shot 3s WDT hang test */
.equ MAGIC_PEND,      0x50454e44  /* "PEND" -> fast boot armed */
.equ MAGIC_FAIL,      0x4641494c  /* "FAIL" -> latched fallback after PEND failure */

.equ UBOOT_BASE,      0x4a000000
.equ STOCK_ENTRY_BR,  0xea00018e  /* b 0x4a000640 */

.equ PT_BASE,         0x4a1f4000
.equ SCTLR_SAVE,      0x4a1f3ff0

/* ==================== 1. ARM SELECTOR @ PAYLOAD_BASE ==================== */
.section .text.selector, "ax", %progbits
.arm
.global _selector_start
_selector_start:
    /* Timestamp entry in RTC_GPR4 (24 MHz CNTPCT_LO) */
    mrrc p15, 0, r0, r1, c14
    ldr r2, =RTC_GPR4
    str r0, [r2]

    /* Check one-shot test commands in RTC_GPR5 */
    ldr r2, =RTC_GPR5
    ldr r3, [r2]
    ldr r4, =MAGIC_STOC
    cmp r3, r4
    moveq r0, #0
    streq r0, [r2]
    beq fallback_stock

    ldr r4, =MAGIC_HANG
    cmp r3, r4
    bne 1f
    mov r0, #0
    str r0, [r2]
    ldr r5, =RTC_GPR7
    ldr r6, =MAGIC_PEND
    str r6, [r5]
    dsb sy
    /* Arm 3s WDT (interval=3 -> 3s: 0x31) and halt to prove recovery */
    ldr r7, =WDT_CFG
    mov r0, #1
    str r0, [r7]
    ldr r7, =WDT_MODE
    mov r0, #0x31
    str r0, [r7]
    ldr r7, =WDT_CTRL
    ldr r0, =WDT_KEY_RESTART
    str r0, [r7]
    dsb sy
hang_loop:
    wfi
    b hang_loop

1:
#if CFG_VOL_GPIO_PD
    /* TG3040/TG4040: Check Vol- (PD20) and Vol+ (PD21) active-low FIRST (before GPR7 latch & WDT).
     * If either is held: clear FAIL/PEND/LNX latches and enter unmodified stock WITHOUT WDT. */
    ldr r0, =PD_CFG2
    ldr r1, [r0]              /* save PD_CFG2 */
    ldr r2, =PD_PUL1
    ldr r3, [r2]              /* save PD_PUL1 */
    bic r4, r1, #(0xff << 16) /* PD20 & PD21 = INPUT (0) */
    str r4, [r0]
    bic r4, r3, #(0xf << 8)
    orr r4, r4, #(0x5 << 8)   /* PD20 & PD21 = PULL-UP (1) */
    str r4, [r2]
    dsb sy
    mrrc p15, 0, r5, r6, c14
    add r5, r5, #2400         /* 100 us settle */
2:
    mrrc p15, 0, r7, r8, c14
    subs r7, r7, r5
    bmi 2b
    ldr r4, =PD_DAT
    ldr r4, [r4]
    str r1, [r0]              /* restore PD_CFG2 */
    str r3, [r2]              /* restore PD_PUL1 */
    dsb sy
    and r4, r4, #(0x3 << 20)
    cmp r4, #(0x3 << 20)      /* both high == neither Vol+ nor Vol- held */
    beq 3f
    mov r0, #0
    ldr r5, =RTC_GPR7
    str r0, [r5]              /* physical Vol+- clears FAIL/PEND */
    ldr r5, =RTC_GPR5
    str r0, [r5]              /* physical Vol+- clears LNX1/LNXF */
    dsb sy
    b fallback_stock
#else
    /* TG5040 (Smart Pro): Vol- is read via LRADC (boot0 records u16 key in [0x4a000504],
     * 0 or 0xffff on cold boot = no key; valid 6-bit LRADC key values are 1..63;
     * live LRADC_INTS bit 0 / LRADC_DATA0 > 10 also indicates key held).
     * If held: clear FAIL/PEND/LNX latches and enter unmodified stock WITHOUT WDT. */
    ldr r9, =UBOOT_BASE
    add r1, r9, #0x500
    ldrh r0, [r1, #4]
    cmp r0, #0
    beq 31f
    cmp r0, #64
    blo clear_latches_stock
31:
    ldr r1, =LRADC_INTS
    ldr r0, [r1]
    tst r0, #1
    beq 3f
    ldr r1, =LRADC_DATA0
    ldr r0, [r1]
    and r0, r0, #0x3f
    cmp r0, #10
    ble 3f
clear_latches_stock:
    mov r0, #0
    ldr r5, =RTC_GPR7
    str r0, [r5]
    ldr r5, =RTC_GPR5
    str r0, [r5]
    dsb sy
    b fallback_stock
#endif

3:
    /* Check RTC_GPR7 latch (PEND -> mark FAIL & stock; FAIL -> stock) */
    ldr r5, =RTC_GPR7
    ldr r3, [r5]
    ldr r4, =MAGIC_PEND
    cmp r3, r4
    bne 4f
    ldr r4, =MAGIC_FAIL
    str r4, [r5]
    dsb sy
    b fallback_stock
4:
    ldr r4, =MAGIC_FAIL
    cmp r3, r4
    beq fallback_stock

    /* Check P0-1 boot-intent & hardware sanity BEFORE arming WDT! */
    ldr r9, =UBOOT_BASE
    ldr r0, [r9, #0xe0]       /* work_mode: 0 = normal */
    cmp r0, #0
    bne fallback_stock
    ldr r0, [r9, #0xe4]       /* storage_type: 2 = eMMC */
    cmp r0, #2
    bne fallback_stock
    ldrb r0, [r9, #0x4e8]     /* secureos_exist (byte!): 0 = none */
    cmp r0, #0
    bne fallback_stock
    ldr r0, [r9, #0x4f8]      /* dram_size MiB */
    cmp r0, #256
    blo fallback_stock
    cmp r0, #2048
    bhi fallback_stock
    add r1, r9, #0x500
    ldrh r0, [r1, #4]         /* u16 LRADC key_input: 0 or 0xffff (-1 on cold boot) = no key */
    cmp r0, #0
    beq 5f
    cmp r0, #64               /* valid 6-bit LRADC key values are 1..63 */
    blo fallback_stock
5:
    ldr r2, =RTC_GPR6         /* RTC reboot mode (efex/recovery/fastboot/0x5c) */
    ldr r0, [r2]
    cmp r0, #0
    bne fallback_stock

    /* Pass 1: Verify veneer target region (4B aligned) is all-zero AND every 16-bit patch matches!
     * Pure halfword (ldrh) accesses: 100% aligned on ARMv7 with MMU off (Strongly-Ordered). */
    ldr r0, =CFG_ARM_VENEER_BASE
    ldr r1, =CFG_VENEER_END
6:
    ldr r2, [r0], #4
    cmp r2, #0
    bne fallback_stock
    cmp r0, r1
    blo 6b

    ldr r0, =patch_table_start
7:
    ldr r1, [r0, #0]          /* addr (0 = end, always 2B aligned) */
    cmp r1, #0
    beq verify_ok
    ldrh r3, [r0, #4]         /* expected old halfword */
    ldrh r4, [r1]             /* STRICTLY 16-bit load (never faults on %4==2!) */
    cmp r4, r3
    bne fallback_stock
    add r0, r0, #8
    b 7b

verify_ok:
    /* All checks & expected-byte verifications passed! Latch PEND and arm 16s WDT. */
    ldr r5, =RTC_GPR7
    ldr r6, =MAGIC_PEND
    str r6, [r5]
    dsb sy

    ldr r7, =WDT_CFG
    mov r0, #1
    str r0, [r7]
    ldr r7, =WDT_MODE
    mov r0, #0xb1             /* interval=11 (~16s) + enable */
    str r0, [r7]
    ldr r7, =WDT_CTRL
    ldr r0, =WDT_KEY_RESTART
    str r0, [r7]
    dsb sy

    /* Copy ARM+Thumb veneers into zero header padding CFG_ARM_VENEER_BASE (4B aligned) */
    ldr r0, =veneers_src_start
    ldr r1, =veneers_src_end
    ldr r2, =CFG_ARM_VENEER_BASE
10:
    cmp r0, r1
    bhs 11f
    ldr r3, [r0], #4
    str r3, [r2], #4
    b 10b

11:
    /* Pass 2: Apply all verified 16-bit halfword patches (strictly strh!) */
    ldr r0, =patch_table_start
12:
    ldr r1, [r0, #0]
    cmp r1, #0
    beq enter_uboot
    ldrh r3, [r0, #6]         /* new halfword */
    strh r3, [r1]
    add r0, r0, #8
    b 12b

fallback_stock:
enter_uboot:
    /* Restore factory 0x4a000000 entry branch & stock lengths (+0x14, +0x18) */
    ldr r0, =UBOOT_BASE
    ldr r1, =STOCK_ENTRY_BR
    str r1, [r0, #0]
    ldr r1, =CFG_UBOOT_SIZE
    str r1, [r0, #0x14]
    str r1, [r0, #0x18]

    mov r2, #0
    dsb sy
    mcr p15, 0, r2, c7, c5, 0 /* ICIALLU */
    mcr p15, 0, r2, c7, c5, 6 /* BPIALL */
    dsb sy
    isb
    ldr pc, =0x4a000640       /* Enter unmodified U-Boot reset vector */

.ltorg

/* ==================== 2. EARLY-MMU v4 (ARM, dynamic DRAM size) ==================== */
.section .text.emmu, "ax", %progbits
.arm

.global clean_dcache_all
clean_dcache_all:
    dsb sy
    mrc p15, 1, r0, c0, c0, 1
    ands r3, r0, #0x07000000
    mov r3, r3, lsr #23
    beq 5f
    mov r4, #0
1:
    add r2, r4, r4, lsr #1
    mov r1, r0, lsr r2
    and r1, r1, #7
    cmp r1, #2
    blt 4f
    mcr p15, 2, r4, c0, c0, 0
    isb
    mrc p15, 1, r1, c0, c0, 0
    and r2, r1, #7
    add r2, r2, #4
    ubfx r5, r1, #3, #10
    clz r7, r5
    ubfx r8, r1, #13, #15
2:
    mov r11, r8
3:
    orr r12, r4, r5, lsl r7
    orr r12, r12, r11, lsl r2
    mcr p15, 0, r12, c7, c14, 2
    subs r11, r11, #1
    bge 3b
    subs r5, r5, #1
    bge 2b
4:
    add r4, r4, #2
    cmp r4, r3
    blt 1b
5:
    mov r0, #0
    mcr p15, 2, r0, c0, c0, 0
    dsb sy
    isb
    bx lr

.global early_mmu_board_init_f
early_mmu_board_init_f:
    push {r3-r8, r10-r12, lr}       /* 10 regs = 40 B (8-byte AAPCS aligned) */

    blx t_inv_dcache_all

    /* Dynamic DRAM end section = 0x400 + clamp([0x4a0004f8], 256, 2048) */
    ldr r5, =0x4a0004f8
    ldr r5, [r5]
    cmp r5, #256
    movlo r5, #1024
    cmp r5, #2048
    movhi r5, #2048
    add r5, r5, #0x400

    /* Build 1:1 L1 section page table @ 0x4a1f4000 (16 KiB) */
    ldr r0, =PT_BASE
    mov r1, #0
    ldr r2, =0x11c0e                /* Normal Shareable WBWA */
    ldr r3, =0x10c12                /* Strongly-Ordered MMIO */
10:
    cmp r1, #0x400
    blo 11f
    cmp r1, r5
    bhs 11f
    orr r4, r2, r1, lsl #20
    b 12f
11:
    orr r4, r3, r1, lsl #20
12:
    str r4, [r0, r1, lsl #2]
    add r1, r1, #1
    cmp r1, #0x1000
    blo 10b

    dsb sy
    mrc p15, 0, r10, c1, c0, 0
    ldr r0, =SCTLR_SAVE
    str r10, [r0]
    mov r0, #0
    mcr p15, 0, r0, c2, c0, 2       /* TTBCR = 0 */
    mcr p15, 0, r0, c8, c7, 0       /* TLBIALL */
    mcr p15, 0, r0, c7, c5, 0       /* ICIALLU */
    ldr r0, =PT_BASE
    orr r0, r0, #0x59
    mcr p15, 0, r0, c2, c0, 0       /* TTBR0 */
    mov r0, #1
    mcr p15, 0, r0, c3, c0, 0       /* DACR = client domain 0 */
    bic r0, r10, #0x30000000
    bic r0, r0, #2
    orr r0, r0, #0x00800000
    orr r0, r0, #1                  /* M */
    orr r0, r0, #4                  /* C */
    orr r0, r0, #0x1000             /* I */
    dsb sy
    isb
    mcr p15, 0, r0, c1, c0, 0
    isb

    mov r0, #0
    blx t_board_init_f
    pop {r3-r8, r10-r12, pc}

.global early_relocate_and_sync
early_relocate_and_sync:
    mov r6, lr
    bl a_relocate_code
    bl clean_dcache_all
    mov r0, #0
    mcr p15, 0, r0, c7, c5, 0
    mcr p15, 0, r0, c7, c5, 6
    dsb sy
    isb
    bx r6

.global early_memset_and_mmu_off
early_memset_and_mmu_off:
    push {r3-r8, r10-r12, lr}
    blx t_memset
    ldr r0, =SCTLR_SAVE
    ldr r10, [r0]
    bl clean_dcache_all
    mcr p15, 0, r10, c1, c0, 0
    isb
    mov r0, #0
    mcr p15, 0, r0, c8, c7, 0
    mcr p15, 0, r0, c7, c5, 0
    mcr p15, 0, r0, c7, c5, 6
    dsb sy
    isb
    pop {r3-r8, r10-r12, pc}

.ltorg

/* ==================== 3. THUMB-2 RUNTIME HOOKS ==================== */
.section .text.hooks, "ax", %progbits
.thumb

/* P0-5 + p8 LNX1 latch: Hook @ ADDR_BOOT_JUMP_CLEAR (replaces bl cleanup_before_linux). */
.global asm_boot_jump_clear
.thumb_func
asm_boot_jump_clear:
    push {r0-r4, lr}                /* 6 regs = 24 B (8-byte aligned) */
    ldr r3, [r9, #0x54]
    ldr r2, =(ADDR_CLEANUP_BEFORE_LINUX | 1)
    add r2, r2, r3
    blx r2
    ldr r4, [sp, #16]               /* caller's r4 (flag: 0 == GO) */
    cmp r4, #0
    bne 1f
    bl c_before_linux_jump
1:
    pop {r0-r4, pc}

/* P0-1 charger/low-battery shutdown: Hook @ ADDR_SHUTDOWN_HOOK inside sunxi_board_shutdown! */
.global asm_shutdown_clear
.thumb_func
asm_shutdown_clear:
    push {r4, lr}                   /* 2 regs = 8 B */
    movs r0, #0
    ldr r1, =WDT_MODE
    str r0, [r1]
    ldr r1, =RTC_GPR7
    str r0, [r1]
    dsb sy
    ldr r3, [r9, #0x54]
    ldr r2, =(ADDR_SHUTDOWN_PRE | 1)
    add r2, r2, r3
    blx r2
    pop {r4, pc}

/* P0-1 double-lock: Hook @ ADDR_POWER_CHECK_CALL (replaces bl power_check_fn). */
.global asm_post_power_check
.thumb_func
asm_post_power_check:
    push {r4, lr}                   /* 2 regs = 8 B */
    ldr r3, [r9, #0x54]
    ldr r2, =(ADDR_POWER_CHECK_FN | 1)
    add r2, r2, r3
    blx r2
    ldr.w r3, [r9, #0xd8]
    cbz r3, 2f
    movs r1, #0
    ldr r2, =WDT_MODE
    str r1, [r2]
    ldr r2, =RTC_GPR7
    str r1, [r2]
    dsb sy
2:
    pop {r4, pc}

/* P0-1 double-lock: Hook @ ADDR_AUTOUPD_VOL & ADDR_AUTOUPD_RTC (auto_update_check 1). */
.global asm_disarm_wdt_run_cmd
.thumb_func
asm_disarm_wdt_run_cmd:
    push {r0, r1, r4, lr}           /* 4 regs = 16 B */
    movs r2, #0
    ldr r3, =WDT_MODE
    str r2, [r3]
    ldr r3, =RTC_GPR7
    str r2, [r3]
    dsb sy
    pop {r0, r1}                    /* SP still 8-byte aligned (-8) */
    ldr r3, [r9, #0x54]
    ldr r2, =(ADDR_RUN_COMMAND | 1)
    add r2, r2, r3
    blx r2
    pop {r4, pc}

#if CFG_HAS_JD9168
/* Positive jd9168 ID match (91 91 68 03) */
.global asm_mark_jd9168
.thumb_func
asm_mark_jd9168:
    push {r0-r4, lr}
    bl c_mark_jd9168
    pop {r0-r4, pc}

/* Skip cycle 2 (LCD_power_off + LCD_power_on #2) ONLY when positive jd9168 matched;
 * every other panel runs 100% unmodified stock cycle 2.
 * lr points to `movs r0,#0 (2) + bl LCD_power_on (4)` = 6 B; returning to lr+6 MUST still
 * execute `mov r0,r7; bl sunxi_lcd_dsi_clk_enable` (dsi_start mode 5) so DSI exits LPRX
 * (mode 4) left by dsi_dcs_rd and TCON0 VSYNC/IOMMU smooth-boot handoff succeeds. */
.global asm_maybe_skip_cycle2
.thumb_func
asm_maybe_skip_cycle2:
    push {r1-r5, lr}
    mov r4, r0
    bl c_is_jd9168_matched
    cmp r0, #0
    beq 3f
    pop {r1-r5, lr}
    add.w lr, lr, #6
    bx lr
3:
    mov r0, r4
    ldr r3, [r9, #0x54]
    ldr r2, =(ADDR_LCD_POWER_OFF | 1)
    add r2, r2, r3
    blx r2
    pop {r1-r5, pc}
#endif

/* Foreground preloaded boot.img fast-hit @ ADDR_FLASH_PRELOAD_HIT */
.global asm_flash_read_hook
.thumb_func
asm_flash_read_hook:
    push {r1-r7, lr}
    sub sp, #8
    str r4, [sp, #0]
    mov r3, r5
    bl c_flash_read_check
    add sp, #8
    ldr r3, =0x7fffffff
    cmp r0, r3
    beq 4f
    pop {r1-r7, pc}
4:
    pop {r1-r7, lr}
    movs r4, #0
    ldr r3, [r9, #0x54]
    ldr r2, =(ADDR_FLASH_HIT_RET | 1)
    add r2, r2, r3
    bx r2

.ltorg
