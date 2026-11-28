// M33BEATOS のホストの模擬器・2 コア版（SMP、2026-11-28、docs/SMP.md の 11 節）。
// 1 コア版（port_host.c）と同じく ucontext と仮想の時計で、仮想の 2 コアを 1 本のスレッドで交互に進める。
// - コアごとに時計（lc[]）を持ち、遅れているコアを先に進める（同じなら乱数）。タスクの計算（sim_work）は細かく刻んで、刻みごとに入れ替える
// - 割り込み・PendSV・カーネルロックはコアごと（masked / pending / in_isr）。カーネルの中ではコアを入れ替えないので、ロックは自然に守られる
// - IPI（mb_port_ipi）は相手のコアの「切り替えを頼まれている」を立てる。眠っている（アイドルで出来事の無い）コアは起こす
// - コアを入れ替える区切りごとに、試しの側のフック（smp_hook）で不変の条件を確かめる
#define _XOPEN_SOURCE 700
#include "mb_port.h"
#include "port_host_smp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>

#define HOST_STACK (256u * 1024u)
#define NEVER UINT64_MAX
#define NC MB_NCORES

static ucontext_t main_ctx;
static unsigned cur_core;
static uint64_t lc[NC];                 // コアごとの時計
static uint64_t last_lc;                // 眠る前の時計のいちばん進んだ値（模擬の終わりの時刻）
static uint64_t alarm_at[NC];
static int masked[NC];
static bool pending[NC], in_isr[NC], sleeping[NC], booted[NC];
static bool ending;
static uint32_t rng = 1;
static void (*core_entry[NC])(void);
static ucontext_t boot_ctx[NC];
static void *boot_stk[NC];
uint32_t smp_alarms_fired, smp_switches[NC], smp_ipis, smp_core_swaps;
void (*smp_hook)(void);

typedef struct { uint64_t at; unsigned core; void (*fn)(void *); void *arg; bool used; } ev_t;
static ev_t evs[64];
typedef struct { ucontext_t uc; void *stk; } hctx_t;

static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }
unsigned mb_port_core(void) { return cur_core; }
uint64_t mb_port_now_us(void) { return lc[cur_core]; }
uint64_t smp_now(void) { return lc[cur_core] == NEVER ? last_lc : lc[cur_core]; }
bool smp_pending(unsigned c) { return pending[c] || masked[c] || in_isr[c]; }
bool smp_booted(unsigned c) { return booted[c]; }

void mb_port_sig_inject(mb_task_t *t) { t->port[1] = 1u; }
static void sig_run(void) {
    mb_task_t *t = mb_cur;
    if (!t || !t->port[1] || in_isr[cur_core] || masked[cur_core]) return;
    t->port[1] = 0u;
    mb_sig_deliver();
}

static ucontext_t *ctx_of(mb_task_t *t) { return &((hctx_t *)t->port[0])->uc; }

static void do_switch(void) {
    const unsigned c = cur_core;
    pending[c] = false;
    mb_task_t *prev = mb_cur_core[c];
    masked[c] = 1;
    mb_task_t *next = mb_kernel_pick();
    masked[c] = 0;
    if (next != prev) {
        smp_switches[c]++;
        if (swapcontext(ctx_of(prev), ctx_of(next))) { perror("swapcontext"); exit(2); }
    }
    sig_run();
}

uint32_t mb_port_irq_save(void) { const int o = masked[cur_core]; masked[cur_core] = 1; return (uint32_t)o; }
void mb_port_irq_restore(uint32_t s) {
    const unsigned c = cur_core;
    masked[c] = (int)s;
    if (!masked[c] && !in_isr[c] && pending[c] && !ending) do_switch();
}
void mb_port_pend_switch(void) {
    const unsigned c = cur_core;
    pending[c] = true;
    if (!masked[c] && !in_isr[c] && !ending) do_switch();
}
void mb_port_ipi(unsigned k) {
    smp_ipis++;
    pending[k] = true;
    sleeping[k] = false;
    if (lc[k] == NEVER || lc[k] < lc[cur_core]) lc[k] = lc[cur_core];   // 受けたコアは、送った時刻より前には処理できない
}
bool mb_port_in_isr(void) { return in_isr[cur_core]; }
bool mb_port_irqs_masked(void) { return false; }
void mb_port_set_stack_limit(uint32_t limit) { (void)limit; }
void mb_port_alarm_set(uint64_t at) { alarm_at[cur_core] = at; }
void mb_port_alarm_cancel(void) { alarm_at[cur_core] = NEVER; }
void mb_port_panic(const char *why) { fprintf(stderr, "PANIC: %s (core %u, t=%llu us)\n", why, cur_core, (unsigned long long)lc[cur_core]); exit(2); }

static void trampoline(unsigned hi, unsigned lo) {
    mb_task_t *t = (mb_task_t *)(((uintptr_t)hi << 32) | lo);
    sig_run();
    t->entry(t->arg);
    mb_task_exit();
}

void mb_port_task_init(mb_task_t *t) {
    for (uint32_t i = 0; i < t->stack_size / 4u; i++) ((uint32_t *)t->stack)[i] = MB_STACK_FILL;
    hctx_t *const c = calloc(1, sizeof *c);
    c->stk = malloc(HOST_STACK);
    getcontext(&c->uc);
    c->uc.uc_stack.ss_sp = c->stk; c->uc.uc_stack.ss_size = HOST_STACK; c->uc.uc_link = NULL;
    makecontext(&c->uc, (void (*)(void))trampoline, 2, (unsigned)((uintptr_t)t >> 32), (unsigned)(uintptr_t)t);
    t->port[0] = (uintptr_t)c;
}

// いまの文脈（どこかのタスクか、起動の文脈）を、コア k の続きへ
static ucontext_t *cur_ctx_of(unsigned k) { return booted[k] ? ctx_of(mb_cur_core[k]) : &boot_ctx[k]; }

// コアを選び直す（遅れているコアから）。戻ってきたら、そのコアで頼まれていた切り替えをする
static uint64_t next_event(unsigned c, int *which);
static void yield_cores(void) {
    if (smp_hook) smp_hook();
    for (unsigned k = 0; k < NC; k++) {                 // 眠っているコアにも割り込みの予約があれば起こす
        int w;
        if (sleeping[k] && booted[k]) { const uint64_t at = next_event(k, &w); if (at != NEVER) { sleeping[k] = false; lc[k] = at; } }
    }
    unsigned best = cur_core;
    for (unsigned k = 0; k < NC; k++) {
        if (sleeping[k] && k != cur_core) continue;
        const uint64_t a = sleeping[best] ? NEVER : lc[best], b = sleeping[k] ? NEVER : lc[k];
        if (b < a || (b == a && k != best && (rnd() & 1u))) best = k;
    }
    if (sleeping[best]) {                               // どのコアも眠っている（出来事が無い）: 模擬を終える
        ending = true;
        swapcontext(cur_ctx_of(cur_core), &main_ctx);
        return;
    }
    if (best != cur_core) {
        smp_core_swaps++;
        ucontext_t *from = cur_ctx_of(cur_core);
        cur_core = best;
        swapcontext(from, cur_ctx_of(best));            // ここで止まり、いつかこのコアに戻ってくる（cur_core は戻した側が書いた）
    }
    const unsigned c = cur_core;
    if (pending[c] && !masked[c] && !in_isr[c] && !ending) do_switch();
}

static void isr(void (*fn)(void *), void *arg) {
    const unsigned c = cur_core;
    in_isr[c] = true;
    fn(arg);
    in_isr[c] = false;
    if (pending[c] && !masked[c]) do_switch();
}
static void alarm_isr(void *a) { (void)a; smp_alarms_fired++; mb_kernel_alarm(); }

static uint64_t next_event(unsigned c, int *which) {
    uint64_t at = alarm_at[c]; *which = -1;
    for (int i = 0; i < 64; i++) if (evs[i].used && evs[i].core == c && evs[i].at < at) { at = evs[i].at; *which = i; }
    return at;
}
static void fire(int which) {
    if (which < 0) { alarm_at[cur_core] = NEVER; isr(alarm_isr, NULL); return; }
    ev_t e = evs[which]; evs[which].used = false;
    isr(e.fn, e.arg);
}

void sim_work(uint64_t us) {
    uint64_t rem = us;
    while (rem) {
        const unsigned c = cur_core;
        uint64_t step = 1u + rnd() % 8u;                // 刻み（1〜8µs）ごとにコアを入れ替えうる
        if (step > rem) step = rem;
        int w; const uint64_t at = next_event(c, &w);
        if (!masked[c] && at != NEVER && at <= lc[c] + step) {
            if (at > lc[c]) { rem -= at - lc[c]; lc[c] = at; }
            fire(w);
        } else {
            lc[c] += step; rem -= step;
        }
        yield_cores();
    }
}

void mb_port_idle(void) {
    const unsigned c = cur_core;
    int w; const uint64_t at = next_event(c, &w);
    if (at == NEVER) { if (lc[c] > last_lc) last_lc = lc[c]; sleeping[c] = true; lc[c] = NEVER; yield_cores(); return; }
    if (at > lc[c]) { lc[c] = at; yield_cores(); if (cur_core != c) return; }
    if (next_event(c, &w) <= lc[c]) fire(w);
}

void mb_port_relax(void) { lc[cur_core] += 1u; yield_cores(); }

void mb_port_start(mb_task_t *first) {
    booted[cur_core] = true;
    if (cur_core == 0) { swapcontext(&main_ctx, ctx_of(first)); return; }   // 模擬の終わりで戻ってくる
    setcontext(ctx_of(first));
}

static void boot_tramp(unsigned k) { core_entry[k](); for (;;) { fprintf(stderr, "core %u entry returned\n", k); exit(2); } }

void smp_set_core_entry(unsigned k, void (*entry)(void)) {
    core_entry[k] = entry;
    if (!boot_stk[k]) boot_stk[k] = malloc(HOST_STACK);
    getcontext(&boot_ctx[k]);
    boot_ctx[k].uc_stack.ss_sp = boot_stk[k]; boot_ctx[k].uc_stack.ss_size = HOST_STACK; boot_ctx[k].uc_link = NULL;
    makecontext(&boot_ctx[k], (void (*)(void))boot_tramp, 1, k);
    sleeping[k] = false;
}

void sim_at_core(unsigned core, uint64_t at, void (*fn)(void *), void *arg) {
    for (int i = 0; i < 64; i++) if (!evs[i].used) { evs[i] = (ev_t){ at, core, fn, arg, true }; return; }
    fprintf(stderr, "sim_at_core: too many events\n"); exit(2);
}

void smp_reset(uint32_t seed) {
    cur_core = 0; ending = false; rng = seed ? seed : 1u; last_lc = 0;
    for (unsigned k = 0; k < NC; k++) {
        lc[k] = 0; alarm_at[k] = NEVER; masked[k] = 0; pending[k] = in_isr[k] = false;
        booted[k] = false; sleeping[k] = (k != 0);       // core0 は mb_start で、ほかは smp_set_core_entry で起こす
    }
    memset(evs, 0, sizeof evs);
    smp_alarms_fired = smp_ipis = smp_core_swaps = 0;
    for (unsigned k = 0; k < NC; k++) smp_switches[k] = 0;
    smp_hook = NULL;
}
