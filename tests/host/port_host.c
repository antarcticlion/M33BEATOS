// M33BEATOS のホストの模擬器（2026-10-17）。src/rtos/mb_port.h の口を、Linux の ucontext と仮想の時計で作る。
// - タスクごとに ucontext（スタックはホストの malloc。タスクに渡したスタックは模様を塗るだけ）
// - 割り込みは「時計を進めたとき」に起きる: sim_work(us)（タスクが計算に時間を使うふり）とアイドルのタスクの mb_port_idle()
//   が、期限の来たアラームと、sim_at() で予約した外からの割り込み（core0 からの合図のつもり）を順に起こす
// - 切り替え（PendSV）は、割り込みを戻したとき・割り込みを抜けたときに起きる（実機と同じ形）
// - 走れるタスクも起こすものも無くなったら（アイドルで、アラームも予約も無い）、模擬を終えて sim_run() へ戻る
#define _XOPEN_SOURCE 700
#include "mb_port.h"
#include "port_host.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>

#define HOST_STACK (256u * 1024u)
#define NEVER UINT64_MAX

static ucontext_t main_ctx;
static uint64_t now_us, alarm_at = NEVER;
static int masked;                      // 割り込みを止めている
static bool pending;                    // 切り替えを頼まれている
static bool in_isr;
static bool ending;
uint32_t sim_alarms_fired, sim_alarm_sets, sim_switches, sim_isrs;

typedef struct { uint64_t at; void (*fn)(void *); void *arg; bool used; } ev_t;
static ev_t evs[64];

typedef struct { ucontext_t uc; void *stk; } hctx_t;

// シグナル（2026-10-31）: 模擬器では、積まれたタスクが走り出したところ（切り替えから戻ったところ）で mb_sig_deliver を呼ぶ
void mb_port_sig_inject(mb_task_t *t) { t->port[1] = 1u; }
static void sig_run(void) {
    mb_task_t *t = mb_cur;
    if (!t || !t->port[1] || in_isr || masked) return;
    t->port[1] = 0u;
    mb_sig_deliver();
}

static void do_switch(void) {
    pending = false;
    mb_task_t *prev = mb_cur;
    masked = 1;
    mb_task_t *next = mb_kernel_pick();
    masked = 0;
    if (next != prev) {
        sim_switches++;
        hctx_t *pc = (hctx_t *)prev->port[0], *nc = (hctx_t *)next->port[0];
        if (swapcontext(&pc->uc, &nc->uc)) { perror("swapcontext"); exit(2); }
    }
    sig_run();                                          // 戻ってきたタスクに積まれたシグナル（mb_port_sig_inject）
}

uint32_t mb_port_irq_save(void) { const int o = masked; masked = 1; return (uint32_t)o; }
void mb_port_irq_restore(uint32_t s) {
    masked = (int)s;
    if (!masked && !in_isr && pending && !ending) do_switch();
}
void mb_port_pend_switch(void) {
    pending = true;
    if (!masked && !in_isr && !ending) do_switch();
}
bool mb_port_in_isr(void) { return in_isr; }
bool mb_port_irqs_masked(void) { return false; }   // 模擬器には PRIMASK が無い（2026-10-23）
void mb_port_set_stack_limit(uint32_t limit) { (void)limit; }
uint64_t mb_port_now_us(void) { return now_us; }
void mb_port_alarm_set(uint64_t at) { alarm_at = at; sim_alarm_sets++; }
void mb_port_alarm_cancel(void) { alarm_at = NEVER; }
void mb_port_panic(const char *why) { fprintf(stderr, "PANIC: %s (t=%llu us)\n", why, (unsigned long long)now_us); exit(2); }

static void trampoline(unsigned hi, unsigned lo) {
    mb_task_t *t = (mb_task_t *)(((uintptr_t)hi << 32) | lo);
    sig_run();
    t->entry(t->arg);
    mb_task_exit();
}

void mb_port_task_init(mb_task_t *t) {
    for (uint32_t i = 0; i < t->stack_size / 4u; i++) ((uint32_t *)t->stack)[i] = MB_STACK_FILL;
    hctx_t *c = calloc(1, sizeof *c);
    c->stk = malloc(HOST_STACK);
    getcontext(&c->uc);
    c->uc.uc_stack.ss_sp = c->stk; c->uc.uc_stack.ss_size = HOST_STACK; c->uc.uc_link = NULL;
    makecontext(&c->uc, (void (*)(void))trampoline, 2, (unsigned)((uintptr_t)t >> 32), (unsigned)(uintptr_t)t);
    t->port[0] = (uintptr_t)c;
}

void mb_port_start(mb_task_t *first) {
    hctx_t *c = (hctx_t *)first->port[0];
    swapcontext(&main_ctx, &c->uc);                     // 模擬の終わりで戻ってくる
}

// 割り込みを 1 つ起こす（割り込みの中で切り替えを頼まれたら、抜けたときに切り替える）
static void isr(void (*fn)(void *), void *arg) {
    in_isr = true; sim_isrs++;
    fn(arg);
    in_isr = false;
    if (pending && !masked) do_switch();
}
static void alarm_isr(void *a) { (void)a; sim_alarms_fired++; mb_kernel_alarm(); }

// 次の出来事（アラームか予約）の時刻。無ければ NEVER
static uint64_t next_event(int *which) {
    uint64_t at = alarm_at; *which = -1;
    for (int i = 0; i < 64; i++) if (evs[i].used && evs[i].at < at) { at = evs[i].at; *which = i; }
    return at;
}
static void fire(int which) {
    if (which < 0) { alarm_at = NEVER; isr(alarm_isr, NULL); return; }
    ev_t e = evs[which]; evs[which].used = false;
    isr(e.fn, e.arg);
}

void sim_work(uint64_t us) {                            // いまのタスクが us だけ計算する（その間に割り込みが起きうる）
    uint64_t rem = us;                                  // 残りの計算の量（切り替えられている間は減らない）
    for (;;) {
        int w; const uint64_t at = next_event(&w);
        // 計算の終わりちょうどの出来事は、計算を終えてから（次の sim_work / 割り込みを戻したとき）
        if (masked || at == NEVER || at >= now_us + rem) { now_us += rem; return; }
        if (at > now_us) { rem -= at - now_us; now_us = at; }
        fire(w);                                        // ここで別のタスクへ切り替わり、時計が進んでから戻ってくることがある
    }
}

void mb_port_idle(void) {
    int w; const uint64_t at = next_event(&w);
    if (at == NEVER) {                                  // もう何も起きない: 模擬を終える
        ending = true;
        hctx_t *c = (hctx_t *)mb_cur->port[0];
        swapcontext(&c->uc, &main_ctx);
        return;
    }
    if (at > now_us) now_us = at;
    fire(w);
}

void sim_at(uint64_t at, void (*fn)(void *), void *arg) {
    for (int i = 0; i < 64; i++) if (!evs[i].used) { evs[i] = (ev_t){ at, fn, arg, true }; return; }
    fprintf(stderr, "sim_at: too many events\n"); exit(2);
}

void sim_reset(void) {
    now_us = 0; alarm_at = NEVER; masked = 0; pending = false; in_isr = false; ending = false;
    memset(evs, 0, sizeof evs);
    sim_alarms_fired = sim_alarm_sets = sim_switches = sim_isrs = 0;
}
uint64_t sim_now(void) { return now_us; }

unsigned mb_port_core(void) { return 0u; }   // SMP（2026-11-28）: 模擬器は 1 コア

void mb_port_ipi(unsigned core) { (void)core; }   // 1 コアの模擬器では呼ばれない
