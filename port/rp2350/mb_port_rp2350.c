// M33BEATOS の RP2350 の移植の層（2026-10-17）。時計とアラームは TIMER1（1MHz）。
// SMP（2026-11-28、docs/SMP.md の 9 節・10.5 節）: 参加するコアごとに mb_port_rp2350_init() を呼ぶ（例外の表の写し・アラーム・IPI）。
//   アラームの番号はコアごと（既定 core0 = 0、core1 = 1。sgnano のように core1 だけで動かすなら 1 番だけを使い、0 番は Ruby の tick に残る）。
//   IPI は SIO の doorbell（pico-sdk で取る）。SIO_IRQ_BELL は専用のハンドラで受ける
//   （pico-sdk の共有ハンドラはスロット列が全コア共通なので、2 コア目で登録すると 1 コア目の入口スロットを
//   書き換えてしまう）。アプリが SIO_IRQ_BELL を使うときは MB_IPI_EXTERNAL=1 にして、アプリのハンドラから呼ぶ
// - 時刻: TIMER1 の 64 ビットの数（µs）。core0 の time_us_64（TIMER0）とは別の数なので、core0 と時刻を比べるときは TIMER0 を使う
// - アラーム: alarm[1] は下位 32 ビットとの比較。遠い期限は 2^30 µs で頭打ちにし、早く起きたらカーネルが張り直す
// - 例外の表: 両コアは既定で同じ表を使う。core1 には表の写しを持たせ（VTOR）、PendSV・SVC・UsageFault をそこにだけ入れる
//   （core0 の Ruby も PSP で走るので、同じ表だと core0 の誤りまで M33BEATOS が受けてしまう）。irq_set_exclusive_handler を
//   core1 から呼べば、この写しに書かれる（SDK は呼んだコアの VTOR の表へ書く）
#include "mb_port.h"
#include "hardware/structs/timer.h"
#include "hardware/structs/scb.h"
#include "hardware/irq.h"
#include "hardware/sync.h"
#include "hardware/regs/intctrl.h"
#include "pico/platform.h"
#include <stdio.h>
#include <string.h>

#ifndef MB_ALARM_IRQ_PRIO
#define MB_ALARM_IRQ_PRIO 0x40          // カーネルの排他（BASEPRI 0x20）で止まる
#endif
#ifndef MB_ALARM_NUM_CORE0
#define MB_ALARM_NUM_CORE0 0u
#endif
#ifndef MB_ALARM_NUM_CORE1
#define MB_ALARM_NUM_CORE1 1u
#endif
#ifndef MB_IPI_IRQ_PRIO
#define MB_IPI_IRQ_PRIO 0x40            // カーネルの排他（BASEPRI 0x20）で止まる
#endif
#ifndef MB_IPI_EXTERNAL
#define MB_IPI_EXTERNAL 0
#endif
static const uint8_t alarm_num[2] = { MB_ALARM_NUM_CORE0, MB_ALARM_NUM_CORE1 };
#define MB_ALARM_NUM ((unsigned)alarm_num[get_core_num()])   // 呼んだコアのアラーム
#define MB_VEC_WORDS (16u + NUM_IRQS)
_Static_assert(MB_VEC_WORDS <= 128u, "vector table copy must fit in 512 bytes");

extern void mb_pendsv(void), mb_svc(void), mb_usagefault(void);
static uint32_t core_vectors[2][128] __attribute__((aligned(512)));   // コアごとの例外の表の写し（512 バイト境界）

uint64_t __not_in_flash_func(mb_port_now_us)(void) {
    uint32_t hi = timer1_hw->timerawh, lo;
    for (;;) {                                          // 上位が変わらない間に読んだ下位だけを使う
        lo = timer1_hw->timerawl;
        const uint32_t hi2 = timer1_hw->timerawh;
        if (hi2 == hi) break;
        hi = hi2;
    }
    return ((uint64_t)hi << 32) | lo;
}

void __not_in_flash_func(mb_port_alarm_set)(uint64_t at) {
    const uint64_t now = mb_port_now_us();
    uint64_t d = at > now ? at - now : 0;
    if (d > (1u << 30)) d = 1u << 30;
    if (d < 2u) {                                       // もう来ている・すぐ: 比較を待たずに割り込みを起こす
        timer1_hw->armed = 1u << MB_ALARM_NUM;
        irq_set_pending(TIMER1_IRQ_0 + MB_ALARM_NUM);
        return;
    }
    timer1_hw->alarm[MB_ALARM_NUM] = (uint32_t)(now + d);
    // 書いている間に期限を過ぎていたら（d が小さいとき）、比較が一周するまで来ないので自分で起こす
    if ((int32_t)(timer1_hw->timerawl - (uint32_t)(now + d)) >= 0 && (timer1_hw->armed & (1u << MB_ALARM_NUM))) {
        timer1_hw->armed = 1u << MB_ALARM_NUM;
        irq_set_pending(TIMER1_IRQ_0 + MB_ALARM_NUM);
    }
}

unsigned __not_in_flash_func(mb_port_core)(void) { return get_core_num(); }

#if MB_NCORES > 1
// カーネルロックのコア間スピンロック（2026-11-28）。pico-sdk が OS 用に空けてある番号を使う（取る手続きは要らない）。
// RP2350 の既定はソフトウェアのスピンロック（RP2350-E2 を避ける）
#include "hardware/sync/spin_lock.h"
void __not_in_flash_func(mb_port_spin_lock)(void) { spin_lock_unsafe_blocking(spin_lock_instance(PICO_SPINLOCK_ID_OS1)); }
void __not_in_flash_func(mb_port_spin_unlock)(void) { spin_unlock_unsafe(spin_lock_instance(PICO_SPINLOCK_ID_OS1)); }
#endif

void __not_in_flash_func(mb_port_alarm_cancel)(void) {
    timer1_hw->armed = 1u << MB_ALARM_NUM;              // 1 を書くと外れる
    timer1_hw->intr = 1u << MB_ALARM_NUM;
}

#if MB_NCORES > 1
#include "hardware/structs/sio.h"
#include "pico/multicore.h"
static int ipi_db = -1;                 // IPI の doorbell（両コアの分として取る。sgnano の render.c の注: SDK 2.2.0 の取り方）
// doorbell の受け口（共有のハンドラ、または MB_IPI_EXTERNAL のときアプリのハンドラから）。自分の doorbell なら下ろして PendSV
void __not_in_flash_func(mb_port_ipi_isr)(void) {
    if (ipi_db < 0) return;
    const uint32_t bit = 1u << ipi_db;
    if (sio_hw->doorbell_in_set & bit) { sio_hw->doorbell_in_clr = bit; mb_port_pend_switch(); }
}
void __not_in_flash_func(mb_port_ipi)(unsigned core) {
    (void)core;                                         // 2 コアなので、もう一方のコアの doorbell を鳴らす
    if (ipi_db >= 0) sio_hw->doorbell_out_set = 1u << ipi_db;
}
#else
void mb_port_ipi(unsigned core) { (void)core; }
void mb_port_ipi_isr(void) {}
#endif

static void __not_in_flash_func(alarm_irq)(void) {
    timer1_hw->intr = 1u << MB_ALARM_NUM;
    mb_kernel_alarm();
}

// 落ちたときの記録（再起動をまたいで残すなど）。弱いシンボル: アプリが差し替える（sgnano の app/crash.c の代わり）
__attribute__((weak)) void mb_crash_note(int kind, const char *what, uint32_t pc, uint32_t lr) { (void)kind; (void)what; (void)pc; (void)lr; }

void __attribute__((noreturn)) mb_port_panic(const char *why) {
    __asm volatile ("cpsid i");
    mb_crash_note(0, why, 0, (uint32_t)(uintptr_t)__builtin_return_address(0));   // 再起動をまたいで残す（アプリが差し替える）
    printf("[rtos] PANIC: %s\n", why);
    for (;;) __asm volatile ("wfi");
}

// 誤りのあとタスクを続けさせる先（2026-11-07）。弱いシンボル: SGX が置き換える（そのタスクのプログラムを終わらせる口を返す）。0 = 続けさせない
__attribute__((weak)) uintptr_t mb_fault_resume_pc(mb_task_t *t, uint32_t cfsr) { (void)t; (void)cfsr; return 0; }

// UsageFault（mb_usagefault）から、止まる前に呼ぶ。タスク（PSP）で起きて、続けさせる先があるなら、そのタスクのスタックの
// 下限から 2KB 上に例外の枠を作り直し、その番地（新しい PSP）を返す。あふれた辺りはもう使わないので上書きしてよい
// （続きの関数は少しのスタックで longjmp し、タスクの頭の setjmp の位置へ戻る）。0 = 戻せない（今までどおり止まる）
uint32_t mb_port_fault_recover(uint32_t exc_return, uint32_t msp, uint32_t psp) {
    (void)msp; (void)psp;
    mb_task_t *t = mb_cur;
    if (!(exc_return & 4u) || !t || !t->stack || !t->splim) return 0;
    const uint32_t cfsr = scb_hw->cfsr;
    const uintptr_t pc = mb_fault_resume_pc(t, cfsr);
    // cppcheck-suppress knownConditionTrueFalse   // 弱い関数: 実機では SGX の mb_fault_resume_pc がリンク時に差し替わる
    if (!pc) return 0;
    const uintptr_t top = (uintptr_t)t->stack + t->stack_size;
    uintptr_t sp = ((uintptr_t)t->splim + 2048u) & ~(uintptr_t)7u;
    if (sp + 64u > top) return 0;
    uint32_t *f = (uint32_t *)sp;
    for (unsigned i = 0; i < 8u; i++) f[i] = 0;
    f[0] = (uint32_t)cfsr;                  // r0: 続きの関数の引数（誤りの印）
    f[5] = 0xFFFFFFFFu;                     // lr: 戻らない
    f[6] = (uint32_t)pc & ~1u;              // pc
    f[7] = 0x01000000u;                     // xPSR: Thumb
    scb_hw->cfsr = cfsr;                    // 1 を書いて下ろす
    *(volatile uint32_t *)0xE000EF34u &= ~1u;   // FPCCR.LSPACT: 遅らせた浮動小数点の保存を取りやめる（枠は捨てた）
    printf("[rtos] FAULT cfsr=%08lx in task %s: the task continues at %08lx to end its program\n",
           (unsigned long)cfsr, t->name ? t->name : "?", (unsigned long)pc);
    return (uint32_t)sp;
}

// 本物の誤り（UsageFault の NOCP 以外、印のあるタスクの NOCP、STKOF など）。弱いシンボル: 試しのファームが置き換える
__attribute__((weak, noreturn)) void mb_port_fault(uint32_t exc_return, uint32_t msp, uint32_t psp) {
    __asm volatile ("cpsid i");
    {   // 再起動をまたいで残す（app/crash.c）。積まれた枠の PC・LR
        const uint32_t *fr = (const uint32_t *)(uintptr_t)((exc_return & 4u) ? psp : msp);
        mb_crash_note(1, "UsageFault / STKOF", fr[6], fr[5]);
    }
    printf("[rtos] FAULT cfsr=%08lx exc_return=%08lx msp=%08lx psp=%08lx task=%s\n",
           (unsigned long)scb_hw->cfsr, (unsigned long)exc_return, (unsigned long)msp, (unsigned long)psp,
           mb_cur ? mb_cur->name : "-");
    for (;;) __asm volatile ("wfi");
}

// 参加するコアで、mb_start() / mb_start_secondary() より前に呼ぶ: 例外の表の写しを作って VTOR を替え、
// そのコアのアラームと IPI の割り込みをつなぐ（割り込みは呼んだコアにつながる）
void mb_port_rp2350_init(void) {
    const unsigned c = get_core_num();
    uint32_t *vec = core_vectors[c];
    memcpy(vec, (const void *)scb_hw->vtor, MB_VEC_WORDS * 4u);
    vec[6] = (uint32_t)(uintptr_t)mb_usagefault;
    vec[11] = (uint32_t)(uintptr_t)mb_svc;
    vec[14] = (uint32_t)(uintptr_t)mb_pendsv;
    __dsb();
    scb_hw->vtor = (uint32_t)(uintptr_t)vec;
    __dsb(); __isb();
    mb_port_alarm_cancel();
    const unsigned irq = TIMER1_IRQ_0 + MB_ALARM_NUM;
    hw_set_bits(&timer1_hw->inte, 1u << MB_ALARM_NUM);
    irq_set_exclusive_handler(irq, alarm_irq);
    irq_set_priority(irq, MB_ALARM_IRQ_PRIO);
    irq_set_enabled(irq, true);
#if MB_NCORES > 1
    {
        const uint32_t s = save_and_disable_interrupts();
        if (ipi_db < 0) ipi_db = (int)multicore_doorbell_claim_unused(0x3u, true);
        restore_interrupts(s);
    }
#if !MB_IPI_EXTERNAL
    // 共有ハンドラ（irq_add_shared_handler）は使わない: スロット列が全コア共通で、2 コア目が登録すると
    // 1 コア目のベクタが指す先頭スロットを「2 番目以降のスロット」の形に書き換えてしまう（2026-12-17、実機）
    irq_set_exclusive_handler(SIO_IRQ_BELL, mb_port_ipi_isr);
    irq_set_priority(SIO_IRQ_BELL, MB_IPI_IRQ_PRIO);
    irq_set_enabled(SIO_IRQ_BELL, true);
#endif
#endif
}

// スタックがフラッシュ・PSRAM（0x10000000〜0x1FFFFFFF）: 関所のいつもの印（mb_kernel.c、2026-10-31）
bool __not_in_flash_func(mb_port_stack_qmi)(const void *stack) { return ((uintptr_t)stack >> 28) == 1u; }
