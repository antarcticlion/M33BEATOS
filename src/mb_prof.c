// M33BEATOS のプロファイル（2026-10-23）。説明は m33beatos.h の「プロファイル」の節
//
// 【2026-10-31】環（mb_prof_t、約 6.7KB）は実機では PSRAM。PSRAM に触るのはアプリ時間だけにした（MB_PROF_DEFERRED）:
// 数える役のタスクは 1 秒ごとに各タスクの累計の写しを SRAM の受け場（snap）に取るだけで、環へ書くのはアプリ時間の
// mb_prof_app_time。以前は数える役が割り込みを止めたまま PSRAM（キャッシュを通らない窓）へ書いていて、FB を表示している間
// 表示の取得とぶつかり、アイドルのファイラーでも fifo_stall が毎秒 1〜2 回出ていた（画面のグリッチ）。
// アプリが止まると環は止まるが、止まる前までは残る（写しは最新の 1 つだけ受け場に残る）。
// ホストの試し（scripts/host_rtos/）は PSRAM が無いので、環は静的な変数で、数える役がその場で書く（以前と同じ）。
#include "m33beatos.h"
#include "mb_port.h"
#include <string.h>

#if defined(PICO_ON_DEVICE) && PICO_ON_DEVICE
#define MB_PROF_DEFERRED 1
mb_prof_t *mb_prof;                       // PSRAM（mb_prof_start で取る）
#else
#define MB_PROF_DEFERRED 0
static mb_prof_t mb_prof_host;
mb_prof_t *mb_prof = &mb_prof_host;
#endif
static mb_task_t prof_tcb;
// 列ごとの前回の値（差分を取るため）
static uint32_t last_sw[MB_PROF_TASKS], last_cnt[MB_PROF_TASKS];
static uint64_t last_run[MB_PROF_TASKS];
static uint32_t last_ksw;

// 列を決める。baseline_now: いまの値を「前回の値」にする（数え始めのときにいたタスク）。false なら 0 から（あとからできたタスクは、
// できてからの回数がそのまま最初の周期に入る）。【2026-10-23】以前は最初に書くときに見つけたタスクの今の値を前回の値にしていて、
// 最初の 1 周期の回数を捨てていた（模擬の場面で、アプリの回数が 0 と数えられて分かった）
static unsigned col_of_b(const mb_task_t *t, bool baseline_now) {
    for (unsigned i = 0; i < mb_prof->ntasks; i++) if (mb_prof->task[i] == t) return i;
    if (mb_prof->ntasks >= MB_PROF_TASKS) return MB_PROF_TASKS;
    const unsigned i = mb_prof->ntasks;
    mb_prof->task[i] = t;
    mb_prof->prio[i] = t->base_prio;
    const char *n = t->name ? t->name : "?";
    unsigned k = 0;
    for (; k < sizeof mb_prof->name[i] - 1u && n[k]; k++) mb_prof->name[i][k] = n[k];
    mb_prof->name[i][k] = 0;
    if (baseline_now) { last_sw[i] = t->switches; last_cnt[i] = t->prof_count; last_run[i] = t->run_us; }
    else { last_sw[i] = 0; last_cnt[i] = 0; last_run[i] = 0; }
    mb_prof->ntasks = i + 1u;
    return i;
}
static unsigned col_of(const mb_task_t *t) { return col_of_b(t, false); }

static inline uint16_t sat16(uint32_t v) { return v > 0xFFFFu ? 0xFFFFu : (uint16_t)v; }

// 1 単位時間ぶんの写し（数える役が SRAM に取る）。タスクの鎖をたどる間だけ割り込みを止める
typedef struct {
    const mb_task_t *t;
    uint64_t run_us;
    uint32_t switches, prof_count;
    uint8_t  state;
} snap_task_t;
typedef struct {
    snap_task_t task[MB_PROF_TASKS + 4u];   // 列の数より少し多く（列からあふれたタスクは数えない）
    unsigned n;
    uint32_t ksw;
    uint64_t now_us;
} snap_t;
static snap_t snap;                         // SRAM
static volatile bool snap_ready;
static uint64_t last_commit_us;
static volatile uint32_t period_sram;      // 単位時間の写し（数える役は PSRAM を読まない。環の period_us を書き換えたら、アプリ時間に写す）

static void take_snap(void) {
    const uint32_t s = mb_port_irq_save();
    unsigned n = 0;
    for (mb_task_t *t = mb_task_first(); t && n < sizeof snap.task / sizeof snap.task[0]; t = t->all_next, n++) {
        snap.task[n].t = t;
        snap.task[n].run_us = t->run_us;            // 走っているタスク（数える役）は切り替えたときに足される
        snap.task[n].switches = t->switches;
        snap.task[n].prof_count = t->prof_count;
        snap.task[n].state = (uint8_t)(t->state | (t->suspended ? 0x80u : 0u));
    }
    snap.n = n;
    snap.ksw = mb_kernel_switches;
    snap.now_us = mb_port_now_us();
    snap_ready = true;
    mb_port_irq_restore(s);
}

// 写しを環へ書く（実機はアプリ時間、ホストは数える役がその場で）。間が空いたら（アプリが遅れた）実際に経った時間で割る
static void commit_snap(void) {
    if (!snap_ready) return;
    const uint32_t s = mb_port_irq_save();          // 写しを取り替えられないように（短い: 列の数だけ）
    snap_t c = snap;
    snap_ready = false;
    mb_port_irq_restore(s);
    uint64_t period = c.now_us - last_commit_us;
    if (!last_commit_us || !period) period = mb_prof->period_us ? mb_prof->period_us : 1000000u;
    last_commit_us = c.now_us;
    const unsigned slot = mb_prof->seq % MB_PROF_SLOTS;
    mb_prof_ent_t *e = mb_prof->ent[slot];
    memset(e, 0, sizeof mb_prof->ent[0]);
    for (unsigned k = 0; k < c.n; k++) {
        const unsigned col = col_of(c.task[k].t);
        if (col >= MB_PROF_TASKS) continue;
        const uint64_t q = (c.task[k].run_us - last_run[col]) * MB_PROF_RUN_FULL / period;
        e[col].run_q = (uint8_t)(q > MB_PROF_RUN_FULL ? MB_PROF_RUN_FULL : q);
        e[col].switches = sat16(c.task[k].switches - last_sw[col]);
        e[col].count = sat16(c.task[k].prof_count - last_cnt[col]);
        e[col].state = c.task[k].state;
        last_run[col] = c.task[k].run_us; last_sw[col] = c.task[k].switches; last_cnt[col] = c.task[k].prof_count;
    }
    mb_prof->kswitch[slot] = sat16(c.ksw - last_ksw);
    last_ksw = c.ksw;
    mb_prof->t_us[slot] = (uint32_t)c.now_us;
    mb_prof->seq++;
    if (mb_prof->period_us) period_sram = mb_prof->period_us;   // 書き換えれば次から効く
}

void mb_prof_app_time(void) {
#if MB_PROF_DEFERRED
    if (mb_prof) commit_snap();
#endif
}

static void sample(void) {
    take_snap();
#if !MB_PROF_DEFERRED
    commit_snap();
#endif
}

static void prof_task(void *arg) {
    (void)arg;
    uint64_t next = mb_port_now_us() + period_sram;
    for (;;) {
        (void)mb_sleep_until(next);
        const uint32_t p = period_sram ? period_sram : 1000000u;
        sample();
        next += p;
        const uint64_t now = mb_port_now_us();
        if (next <= now) next = now + p;                    // 遅れた（数える役も走れなかった）: 追いかけない
    }
}

int mb_prof_start(uint32_t period_us, unsigned prio, void *stack, uint32_t stack_size) {
    last_commit_us = 0; snap_ready = false;
#if MB_PROF_DEFERRED
    if (!mb_prof) {
        static mb_prof_t prof_store;          // sgnano の pmem_alloc（PSRAM のアリーナ）の代わり
        mb_prof = &prof_store;
        memset(mb_prof, 0, sizeof *mb_prof);
    }
#endif
    if (mb_prof->period_us) return MB_ERR_STATE;              // 2 回目
    mb_prof->period_us = period_us ? period_us : 1000000u;
    period_sram = mb_prof->period_us;
    const uint32_t s = mb_port_irq_save();
    for (mb_task_t *t = mb_task_first(); t; t = t->all_next) (void)col_of_b(t, true);   // いまいるタスクは、ここから数える
    mb_port_irq_restore(s);
    return mb_task_create(&prof_tcb, "prof", prof_task, NULL, stack, stack_size, prio);
}
