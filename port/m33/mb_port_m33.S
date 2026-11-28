// M33BEATOS の Cortex-M33 の切り替え（2026-10-17、SPEC_m33beatos.md）。実機（RP2350 の core1）と QEMU（mps2-an505）で共通。
// 保存は 3 段:
//   1. 整数: r4-r11 と EXC_RETURN（いつも。r0-r3・r12・lr・pc・xPSR はハードが積む）
//   2. 単精度の浮動小数点: s16-s31（EXC_RETURN の bit4 = 0、つまりタスクが浮動小数点を使ったときだけ。s0-s15・FPSCR はハードが
//      遅延で積む。vstmdb を実行するとハードが先に s0-s15 を書く）
//   3. 倍精度の計算機構 DCP（コプロセッサ 4）: タスクの印（cop の bit0）があるときだけ。印は、CPACR で CP4 を止めておき、
//      初めて使ったときの UsageFault（NOCP）で付ける（mb_usagefault）。保存・戻しは SDK（double_aeabi_dcp.S）と同じ命令
// タスクの置き場（m33beatos.h の mb_task）: +0 sp、+4 splim、+8 cop、+12 dcp[6]
    .syntax unified
    .cpu cortex-m33
    .fpu fpv5-sp-d16
    .thumb

#ifndef MB_HAS_DCP
#define MB_HAS_DCP 1
#endif
#ifndef MB_BASEPRI
#define MB_BASEPRI 0x20                 // カーネルの排他で止める優先度（これより高い割り込みはカーネルの関数を呼ばない）
#endif
#define CPACR   0xE000ED88
#define CFSR    0xE000ED28
#define CP4_BITS (3 << 8)
#define NOCP    (1 << 19)               // CFSR の UFSR.NOCP

    .extern mb_cur_core

#ifndef MB_NCORES
#define MB_NCORES 1
#endif
// reg <- &mb_cur_core[いまのコア]（SMP、2026-11-28）。RP2350 の SIO CPUID（0xD0000000）でコアの番号を取る。ip を使う
.macro cur_slot reg
    ldr     \reg, =mb_cur_core
#if MB_NCORES > 1
    ldr     ip, =0xD0000000
    ldr     ip, [ip]
    add     \reg, \reg, ip, lsl #2
#endif
.endm
    .extern mb_kernel_pick
    .extern mb_port_fault

// ---- CP4 の許可をタスクの印に合わせ、保存してあれば DCP の状態を戻す（r1 = タスク。r2・r3・r12 を壊す）----
    .macro dcp_restore
    ldr     r2, [r1, #8]
    ldr     r3, =CPACR
    ldr     r12, [r3]
    tst     r2, #1
    ite     ne
    orrne   r12, r12, #CP4_BITS
    biceq   r12, r12, #CP4_BITS
    str     r12, [r3]
    dsb
    isb
#if MB_HAS_DCP
    tst     r2, #2
    beq     7f
    bic     r2, r2, #2
    str     r2, [r1, #8]
    ldrd    r2, r3, [r1, #12]
    mcrr    p4, #0, r2, r3, c0          // WXMD
    ldrd    r2, r3, [r1, #20]
    mcrr    p4, #0, r2, r3, c1          // WYMD
    ldrd    r2, r3, [r1, #28]
    mcrr    p4, #0, r2, r3, c2          // WEFD
7:
#endif
    .endm

// ---- PendSV: 切り替え ----
    .section .text.mb_pendsv, "ax"
    .global mb_pendsv
    .type mb_pendsv, %function
    .thumb_func
mb_pendsv:
    mrs     r0, psp
    isb
    cur_slot r3
    ldr     r1, [r3]
    tst     lr, #0x10                   // 浮動小数点を使ったタスク: s16-s31
    it      eq
    vstmdbeq r0!, {s16-s31}
    stmdb   r0!, {r4-r11, lr}
    str     r0, [r1, #0]
#if MB_HAS_DCP
    ldr     r2, [r1, #8]
    tst     r2, #1                      // DCP を使ったタスク: X・Y・EF（SDK の保存と同じ順と命令）
    beq     1f
    mrrc2   p4, #0, r4, r5, c8          // PXMD
    mrrc2   p4, #0, r6, r7, c9          // PYMD
    mrrc    p4, #0, r8, r9, c10         // REFD
    strd    r4, r5, [r1, #12]
    strd    r6, r7, [r1, #20]
    strd    r8, r9, [r1, #28]
    orr     r2, r2, #2
    str     r2, [r1, #8]
1:
#endif
    mov     r0, #MB_BASEPRI             // 次を選ぶ間はカーネルの割り込みを止める
    msr     basepri, r0
    dsb
    isb
    bl      mb_kernel_pick              // r0 = 次のタスク（mb_cur も書き換わる）
    mov     r1, r0
    mov     r0, #0
    msr     basepri, r0
    dcp_restore
    ldr     r0, [r1, #0]
    ldr     r2, [r1, #4]
    msr     psplim, r2
    ldmia   r0!, {r4-r11, lr}
    tst     lr, #0x10
    it      eq
    vldmiaeq r0!, {s16-s31}
    msr     psp, r0
    isb
    bx      lr
    .size mb_pendsv, . - mb_pendsv

// ---- SVC: 0 = 最初のタスクへ（mb_port_start から、MSP）、1 = シグナルのハンドラから元の続きへ（mb_sig_trampoline から、PSP。2026-10-31）----
    .section .text.mb_svc, "ax"
    .global mb_svc
    .type mb_svc, %function
    .thumb_func
mb_svc:
    tst     lr, #4
    bne     .Lsvc_sig_ret               // タスク（PSP）から: シグナルから戻る（dcp_restore の数値ローカルラベルと衝突させない）
    cur_slot r3
    ldr     r1, [r3]
    dcp_restore
    ldr     r0, [r1, #0]
    ldr     r2, [r1, #4]
    msr     psplim, r2
    ldmia   r0!, {r4-r11, lr}
    msr     psp, r0
    isb
    bx      lr
.Lsvc_sig_ret:
    bl      mb_port_sig_return_c        // r0 = タスク（t->sp を控えの元の続きへ戻した）
    mov     r1, r0
    dcp_restore
    ldr     r0, [r1, #0]
    ldr     r2, [r1, #4]
    msr     psplim, r2
    ldmia   r0!, {r4-r11, lr}
    tst     lr, #0x10
    it      eq
    vldmiaeq r0!, {s16-s31}
    msr     psp, r0
    isb
    bx      lr
    .size mb_svc, . - mb_svc

// ---- シグナルのハンドラ（mb_sig_deliver）から戻る踏み台（スレッドで走る）----
    .section .text.mb_sig_trampoline, "ax"
    .global mb_sig_trampoline
    .type mb_sig_trampoline, %function
    .thumb_func
mb_sig_trampoline:
    svc     1
    b       .
    .size mb_sig_trampoline, . - mb_sig_trampoline

// ---- UsageFault: DCP（CP4）を初めて使った ----
// NOCP で、いまのタスクにまだ印が無いなら: 印を付け、CP4 を許し、同じ命令からやり直す。印があるのにまた NOCP なら本物の誤り
// （ほかのコプロセッサ、または CP4 の無い機械）なので mb_port_fault へ。CP4 が許してあるかを CPACR で見ないのは、実装されていない
// コプロセッサのビットは読むと 0 の機械がある（QEMU）ため。印で決めれば、捕まえて戻すのを繰り返すことが無い
    .section .text.mb_usagefault, "ax"
    .global mb_usagefault
    .type mb_usagefault, %function
    .thumb_func
mb_usagefault:
    ldr     r0, =CFSR
    ldr     r1, [r0]
    tst     r1, #NOCP
    beq     2f
    tst     lr, #4                      // タスク（PSP）で起きたときだけ
    beq     2f
    cur_slot r2
    ldr     r2, [r2]
    cbz     r2, 2f
    ldr     r3, [r2, #8]
    tst     r3, #1
    bne     2f                          // もう印がある: 本物の NOCP
    orr     r3, r3, #1
    str     r3, [r2, #8]
    mov     r1, #NOCP
    str     r1, [r0]                    // 1 を書いて下ろす
    ldr     r2, =CPACR
    ldr     r3, [r2]
    orr     r3, r3, #CP4_BITS
    str     r3, [r2]
    dsb
    isb
    bx      lr
// 本物の誤り。【2026-11-07】まずタスクだけを終わらせられるかを聞く（mb_port_fault_recover: 新しい PSP を返せばその枠へ戻る。
// 0 なら今までどおり mb_port_fault で止まる）。SGX のプログラムのスタックがあふれた（STKOF）とき、本体ごと止めずにそのプログラムだけを終わらせる
2:  push    {r4, lr}
    mov     r0, lr                      // r0 = EXC_RETURN（どちらのスタックか）
    mrs     r1, msp
    mrs     r2, psp
    bl      mb_port_fault_recover
    pop     {r4, lr}
    cbz     r0, 3f
    msr     psp, r0                     // 作り直した枠（タスクのスタックの下限の少し上）
    movs    r1, #0
    msr     basepri, r1                 // タスクが割り込みを止めた中で落ちていても、続きは止めないで走らせる
    cpsie   i
    orr     lr, lr, #0x10               // 浮動小数点の枠なし（FType = 1）で戻る
    bx      lr
3:  mov     r0, lr
    mrs     r1, msp
    mrs     r2, psp
    b       mb_port_fault
    .size mb_usagefault, . - mb_usagefault

// 既定（試しのファーム・QEMU）: 戻せない
    .section .text.mb_port_fault_recover_default, "ax"
    .weak mb_port_fault_recover
    .type mb_port_fault_recover, %function
    .thumb_func
mb_port_fault_recover:
    movs    r0, #0
    bx      lr
    .size mb_port_fault_recover, . - mb_port_fault_recover
