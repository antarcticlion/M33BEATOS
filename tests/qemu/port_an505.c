// QEMU mps2-an505 の時計・アラーム・起動（2026-10-17）。CMSDK のタイマー 0 を回しっぱなしの時計に、タイマー 1 を 1 回きりのアラームに。
// 出力と終わりはセミホスティング（-semihosting）。周辺は Secure の窓（0x5000_0000）から触る
#include "mb_port.h"
#include <stdint.h>

#define TIMER0 0x50000000u
#define TIMER1 0x50001000u
#define REG(a) (*(volatile uint32_t *)(a))
#define T_CTRL 0x0u
#define T_VALUE 0x4u
#define T_RELOAD 0x8u
#define T_INT 0xCu
#define MHZ 20u                         // QEMU の an505 の SYSCLK（20 MHz）
#define ALARM_IRQ 4u

extern void mb_pendsv(void), mb_svc(void), mb_usagefault(void);
extern int main(void);
extern uint32_t __bss_start, __bss_end, __stack_top;
void reset_handler(void);
void alarm_handler(void);
static void hard_fault(void);

__attribute__((section(".vectors"), used)) static void (*const vectors[16 + 64])(void) = {
    (void (*)(void))&__stack_top, reset_handler, hard_fault, hard_fault, hard_fault, hard_fault, mb_usagefault, hard_fault,
    0, 0, 0, mb_svc, 0, 0, mb_pendsv, 0,
    [16 + ALARM_IRQ] = alarm_handler,
};

// ---- セミホスティング ----
static int semi(int op, void *arg) {
    register int r0 __asm("r0") = op; register void *r1 __asm("r1") = arg;
    __asm volatile ("bkpt 0xab" : "+r"(r0) : "r"(r1) : "memory");
    return r0;
}
void qputs(const char *s) { semi(0x04, (void *)s); }
__attribute__((noreturn)) void qexit(int code) { uint32_t a[2] = { 0x20026u, (uint32_t)code }; semi(0x20, a); for (;;) {} }   // SYS_EXIT_EXTENDED

void reset_handler(void) {
    for (uint32_t *p = &__bss_start; p < &__bss_end; p++) *p = 0;
    REG(0xE000ED88u) |= 0xFu << 20;     // 浮動小数点
    __asm volatile ("dsb\n isb");
    REG(TIMER0 + T_CTRL) = 0; REG(TIMER0 + T_RELOAD) = 0xFFFFFFFFu; REG(TIMER0 + T_VALUE) = 0xFFFFFFFFu; REG(TIMER0 + T_CTRL) = 1u;
    REG(TIMER1 + T_CTRL) = 0;
    REG(0xE000E400u + ALARM_IRQ) = 0x40u;   // アラームの優先度（BASEPRI 0x20 で止まる）
    REG(0xE000E100u) = 1u << ALARM_IRQ;
    qexit(main());
}

// ---- 時計（回しっぱなしの 32 ビットの下りの数を 64 ビットに）----
static uint32_t last; static uint64_t hi;
uint64_t mb_port_now_us(void) {
    const uint32_t s = mb_port_irq_save();
    const uint32_t v = ~REG(TIMER0 + T_VALUE);          // 上りに
    if (v < last) hi += 1ull << 32;
    last = v;
    const uint64_t t = (hi | v) / MHZ;
    mb_port_irq_restore(s);
    return t;
}
void mb_port_alarm_set(uint64_t at) {
    const uint64_t now = mb_port_now_us();
    uint64_t d = at > now ? (at - now) * MHZ : MHZ;
    if (d > 0xF0000000u) d = 0xF0000000u;
    REG(TIMER1 + T_CTRL) = 0; REG(TIMER1 + T_INT) = 1u;
    REG(TIMER1 + T_RELOAD) = 0xFFFFFFFFu; REG(TIMER1 + T_VALUE) = (uint32_t)d; REG(TIMER1 + T_CTRL) = 1u | 8u;
}
void mb_port_alarm_cancel(void) { REG(TIMER1 + T_CTRL) = 0; REG(TIMER1 + T_INT) = 1u; }
void alarm_handler(void) { REG(TIMER1 + T_CTRL) = 0; REG(TIMER1 + T_INT) = 1u; mb_kernel_alarm(); }

void mb_port_panic(const char *why) { qputs("PANIC: "); qputs(why); qputs("\n"); qexit(3); for (;;) {} }
volatile int qemu_expect_stkof, qemu_expect_undef, qemu_undef_seen;
void mb_port_fault(uint32_t exc_return, uint32_t msp, uint32_t psp) {
    (void)msp;
    const uint32_t cfsr = REG(0xE000ED28u);
    // DCP の試し: QEMU には CP4 が無いので、印を付けたあとの 2 回目の NOCP を受け、その命令（32 ビット）を飛ばして続ける
    if (qemu_expect_undef && (cfsr & (1u << 19)) && (exc_return & 4u)) {
        REG(0xE000ED28u) = 1u << 19;
        ((volatile uint32_t *)psp)[6] += 4u;
        qemu_undef_seen++;
        return;
    }
    if (qemu_expect_stkof && (cfsr & (1u << 20))) {
        extern int qemu_fails;
        qputs("  OK  stack overflow caught by PSPLIM (UsageFault STKOF)\n");
        qputs(qemu_fails ? "m33 port: NG\n" : "m33 port: OK\n");
        qexit(qemu_fails ? 1 : 0);
    }
    qputs("FAULT: UsageFault\n"); qexit(4);
}
static void hard_fault(void) { qputs("FAULT: HardFault or other\n"); qexit(5); }

unsigned mb_port_core(void) { return 0u; }   // SMP（2026-11-28）: mps2-an505 は 1 コア

void mb_port_ipi(unsigned core) { (void)core; }   // mps2-an505 は 1 コア
