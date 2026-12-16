// M33BEATOS の Cortex-M33 の移植の層（2026-10-17）。実機と QEMU で共通の部分（割り込みの禁止・切り替えの依頼・最初のスタック・起動）。
// 時計とアラームは機械ごと（実機 mb_port_rp2350.c、QEMU scripts/qemu_rtos/port_an505.c）
#include "mb_port.h"
#include <stdint.h>

#ifndef MB_BASEPRI
#define MB_BASEPRI 0x20
#endif
#define SCB_ICSR   (*(volatile uint32_t *)0xE000ED04u)
#define SCB_SHPR2  (*(volatile uint32_t *)0xE000ED1Cu)
#define SCB_SHPR3  (*(volatile uint32_t *)0xE000ED20u)
#define SCB_SHCSR  (*(volatile uint32_t *)0xE000ED24u)
#define SCB_CPACR  (*(volatile uint32_t *)0xE000ED88u)
#define FPU_FPCCR  (*(volatile uint32_t *)0xE000EF34u)
#define EXC_RETURN_THREAD_PSP 0xFFFFFFFDu   // スレッド・PSP・浮動小数点の積みなし・Secure

#if MB_NCORES > 1
// コア間のスピンロック（機械ごと: RP2350 は mb_port_rp2350.c）。カーネルロックの入れ子はコアごとに数える
void mb_port_spin_lock(void);
void mb_port_spin_unlock(void);
static volatile uint8_t lock_nest[MB_NCORES];
#endif

uint32_t mb_port_irq_save(void) {
    uint32_t o;
    __asm volatile ("mrs %0, basepri" : "=r"(o));
    const uint32_t v = MB_BASEPRI;
    __asm volatile ("msr basepri_max, %0\n dsb\n isb" :: "r"(v) : "memory");
#if MB_NCORES > 1
    if (lock_nest[mb_port_core()]++ == 0u) mb_port_spin_lock();
#endif
    return o;
}
void mb_port_irq_restore(uint32_t s) {
#if MB_NCORES > 1
    if (--lock_nest[mb_port_core()] == 0u) mb_port_spin_unlock();
#endif
    __asm volatile ("msr basepri, %0\n dsb\n isb" :: "r"(s) : "memory");
}
uint32_t mb_port_irq_mask(void) { uint32_t p; __asm volatile ("mrs %0, primask\n cpsid i" : "=r"(p) :: "memory"); return p; }
void mb_port_irq_unmask(uint32_t p) { __asm volatile ("msr primask, %0" :: "r"(p) : "memory"); }
void mb_port_pend_switch(void) { SCB_ICSR = 1u << 28; __asm volatile ("dsb\n isb" ::: "memory"); }
bool mb_port_in_isr(void) { uint32_t i; __asm volatile ("mrs %0, ipsr" : "=r"(i)); return i != 0; }
bool mb_port_irqs_masked(void) { uint32_t p; __asm volatile ("mrs %0, primask" : "=r"(p)); return (p & 1u) != 0; }
void mb_port_set_stack_limit(uint32_t limit) { __asm volatile ("msr psplim, %0\n isb" :: "r"(limit) : "memory"); }
void mb_port_idle(void) { __asm volatile ("dsb\n wfi" ::: "memory"); }

extern void mb_task_exit(void);

// ---- シグナル（2026-10-31）----
// t の保存してある続き（t->sp = r4-r11・EXC_RETURN・(s16-s31)・ハードの枠）の下に、(1) 控え 8 語（cop・DCP の状態 6 語・元の sp）、
// (2) mb_sig_deliver を呼ぶハードの枠（8 バイト境界、戻り先 lr = mb_sig_trampoline）、(3) r4-r11 と EXC_RETURN（スレッド・PSP・浮動小数点なし）を積む。
// t は次に走るとき mb_sig_deliver から始まり、戻ると svc 1 で mb_port_sig_return_c が控えから元の続きへ戻す（ハンドラが DCP を使っても元の状態に戻る）
extern void mb_sig_trampoline(void);
void mb_port_sig_inject(mb_task_t *t) {
    uint32_t *orig = t->sp;
    uint32_t *keep = orig - 8;
    uint32_t *f = (uint32_t *)(((uintptr_t)keep - 32u) & ~(uintptr_t)7);
    uint32_t *s = f - 9;
    if ((uintptr_t)s < (uintptr_t)t->splim + 64u) { t->sig_active = 0u; return; }   // スタックに余りが無い: 今回は積まない（次に切り替えたとき）
    keep[0] = t->cop;
    for (int i = 0; i < 6; i++) keep[1 + i] = t->dcp[i];
    keep[7] = (uint32_t)(uintptr_t)orig;
    f[0] = f[1] = f[2] = f[3] = f[4] = 0;
    f[5] = (uint32_t)(uintptr_t)mb_sig_trampoline | 1u;
    f[6] = (uint32_t)(uintptr_t)mb_sig_deliver & ~1u;
    f[7] = 0x01000000u;
    for (int i = 0; i < 8; i++) s[i] = 0;
    s[8] = EXC_RETURN_THREAD_PSP;
    t->sig_ret = (uintptr_t)keep;
    t->sig_injected = 1u;
    t->sp = s;
}
// svc 1（mb_sig_trampoline から、SVC の中で）: 控えから元の続きへ。ハンドラの浮動小数点の遅延の積み（LSPACT）は捨てる
mb_task_t *mb_port_sig_return_c(void) {
    mb_task_t *t = mb_cur;
    const uint32_t *keep = (const uint32_t *)t->sig_ret;
    t->cop = keep[0];
    for (int i = 0; i < 6; i++) t->dcp[i] = keep[1 + i];
    t->sp = (uint32_t *)(uintptr_t)keep[7];
    // 【2026-12-04、監査 H2-7】sig_active はここで下ろす。mb_sig_deliver が戻る前に下ろすと、
    // svc 1 までの数命令の間に切り替わったとき sig_check がもう 1 つ枠を積み、sig_ret（元の続き）を
    // 上書きして戻れなくなっていた（ミューテックスを持っている間の STOP で起きやすい）
    t->sig_injected = 0u;
    t->sig_active = 0u;
    FPU_FPCCR &= ~1u;
    __asm volatile ("dsb\n isb" ::: "memory");
    return t;
}

void mb_port_task_init(mb_task_t *t) {
    uint32_t *base = (uint32_t *)t->stack;
    for (uint32_t i = 0; i < t->stack_size / 4u; i++) base[i] = MB_STACK_FILL;
    uint32_t *top = (uint32_t *)(((uintptr_t)t->stack + t->stack_size) & ~(uintptr_t)7);
    uint32_t *f = top - 8;                              // ハードが戻すフレーム
    f[0] = (uint32_t)(uintptr_t)t->arg;                 // r0
    f[1] = f[2] = f[3] = f[4] = 0;                      // r1 r2 r3 r12
    f[5] = (uint32_t)(uintptr_t)mb_task_exit | 1u;      // lr: タスクの関数から戻ったら終わる
    f[6] = (uint32_t)(uintptr_t)t->entry & ~1u;         // pc
    f[7] = 0x01000000u;                                 // xPSR（Thumb）
    uint32_t *s = f - 9;                                // r4-r11 と EXC_RETURN
    for (int i = 0; i < 8; i++) s[i] = 0x04040404u * (uint32_t)(i + 4);
    s[8] = EXC_RETURN_THREAD_PSP;
    t->sp = s;
    t->splim = ((uint32_t)(uintptr_t)t->stack + 7u) & ~7u;
    t->cop = 0;
}

void mb_port_start(mb_task_t *first) {
    (void)first;
    SCB_SHPR3 = (SCB_SHPR3 & 0x0000FFFFu) | (0xFFu << 16) | (0xFFu << 24);   // PendSV・SysTick はいちばん低く
    SCB_SHPR2 = (SCB_SHPR2 & 0x00FFFFFFu);                                    // SVC はいちばん高く
    SCB_SHCSR |= 1u << 18;                              // UsageFault を有効に（DCP の使い始めを捕まえる）
    SCB_CPACR &= ~(3u << 8);                            // CP4（DCP）は止めておく
    SCB_CPACR |= 0xFu << 20;                            // CP10/11（浮動小数点）は許す
    FPU_FPCCR |= (1u << 31) | (1u << 30);               // ASPEN・LSPEN（遅延保存）
    __asm volatile ("dsb\n isb\n cpsie i\n svc 0" ::: "memory");
    for (;;) {}
}
