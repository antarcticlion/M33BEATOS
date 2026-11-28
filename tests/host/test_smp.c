// M33BEATOS の SMP の試し（2026-11-28、docs/SMP.md の 11 節）。2 コアの模擬器（port_host_smp.c）の上で走らせる。
// コアを入れ替える区切りごとに SMP の不変の条件を確かめる:
//   (1) 走っているタスクは on_core = そのコア、affinity にそのコアがある、同じタスクが 2 つのコアで走らない
//   (2) on_core >= 0 のタスクは、そのコアの mb_cur
//   (3) 落ち着いたコア（切り替えを頼まれていない）について、走れるのに走っていないタスクが、そのコアのいまのタスクの
//       プリエンプションを許可する優先度上限より高くない（関所が閉じていれば印の無いタスクだけを見る）
//   (4) 列・ビットの表・時間切れの列の形（1 コアの試しと同じ）
// gcc -O1 -g -DMB_NCORES=2 -I include -I src -I tests/host tests/host/test_smp.c tests/host/port_host_smp.c
#include "mb_kernel.c"
#include "port_host_smp.h"
#include <stdio.h>
#include <stdlib.h>

static int fails;
static long checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; if (fails < 40) { printf("  NG  line %d (t=%llu core %u): ", __LINE__, (unsigned long long)smp_now(), mb_core_id()); printf(__VA_ARGS__); printf("\n"); } } } while (0)

#define STK 1024
#define NT 12
static uint32_t stacks[NT][STK / 4];
static mb_task_t T[NT];
static uint32_t core_runs[NT][2];       // タスクが各コアで計算した回数

static void dump(void);
static void inv(void) {
    uint32_t map = 0;
    for (unsigned p = 0; p < MB_PRIOS; p++) {
        if (!link_empty(&ready[p])) map |= 1u << p;
        for (mb_link_t *l = ready[p].next; l != &ready[p]; l = l->next) {
            mb_task_t *t = TASK_OF(l, link);
            CHECK(t->prio == p && t->state == MB_T_READY && !t->suspended, "ready list %u holds %s", p, t->name);
        }
    }
    CHECK(map == ready_map, "ready_map %08x != lists %08x", ready_map, map);
    for (unsigned k = 0; k < MB_NCORES; k++) {
        const mb_task_t *c = mb_cur_core[k];
        if (!smp_booted(k) || !c) continue;
        if (!smp_pending(k)) CHECK(c->on_core == (int8_t)k, "core %u runs %s whose on_core is %d", k, c->name, c->on_core);
        if (!smp_pending(k)) CHECK((c->affinity >> k) & 1u, "core %u runs %s outside its affinity %x", k, c->name, c->affinity);
        for (unsigned j = 0; j < k; j++) CHECK(mb_cur_core[j] != c || !smp_booted(j), "%s runs on cores %u and %u", c->name, j, k);
    }
    for (mb_task_t *t = all_tasks; t; t = t->all_next)
        if (t->on_core >= 0) CHECK(mb_cur_core[t->on_core] == t, "%s says it runs on core %d", t->name, t->on_core);
    // (3) は全部のコアが落ち着いたときだけ（ほかのコアの選び直しが残っていると、そのコアの選び方で解ける途中の形がある）
    bool settled = true;
    for (unsigned k = 0; k < MB_NCORES; k++) if (smp_booted(k) && smp_pending(k)) settled = false;
    if (settled) for (unsigned k = 0; k < MB_NCORES; k++) {
        const mb_task_t *c = mb_cur_core[k];
        if (!smp_booted(k) || !c) continue;
        CHECK(c->state == MB_T_READY && !c->suspended, "core %u settled on %s which is not runnable (state %u)", k, c->name, c->state);
        for (unsigned p = 0; p < MB_PRIOS; p++)
            for (mb_link_t *l = ready[p].next; l != &ready[p]; l = l->next) {
                const mb_task_t *t = TASK_OF(l, link);
                if (t->on_core >= 0 || !((t->affinity >> k) & 1u)) continue;
                if (gate_closed && t->qmi) continue;
                if (gate_closed) continue;              // 関所の間は高いタスクが待たされてよい（印の無いものだけ走る）
                CHECK(t->prio >= run_limit(c), "%s (prio %u) waits while core %u runs %s (prio %u limit %u)", t->name, t->prio, k, c->name, c->prio, c->preempt_limit);
                if (t->prio < run_limit(c)) { static int dumped; if (!dumped++) { printf("    (core %u, violating %s %p)\n", k, t->name, (void *)t); dump(); } }
            }
    }
    if (gate_closed) for (unsigned k = 0; k < MB_NCORES; k++) {
        const mb_task_t *c = mb_cur_core[k];
        if (smp_booted(k) && c && !smp_pending(k)) CHECK(!c->qmi, "core %u runs %s with the QMI mark while the gate is closed", k, c->name);
    }
}

static void dump(void) {
    printf("    dump: cur0=%p cur1=%p pend0=%d pend1=%d\n", (void *)mb_cur_core[0], (void *)mb_cur_core[1], smp_pending(0), smp_pending(1));
    for (int i = 0; i < NT; i++) { const mb_task_t *t = &T[i]; if (!t->name) continue;
        printf("      T%d %p prio %u base %u state %u susp %u aff %x on %d want %p\n", i, (void *)t, t->prio, t->base_prio, t->state, t->suspended, t->affinity, t->on_core, (void *)t->want); }
}
static void core1_entry(void) { mb_start_secondary(); }
static void begin(const char *name, uint32_t seed) {
    printf("%s\n", name);
    smp_reset(seed);
    mb_init();
    memset(core_runs, 0, sizeof core_runs);
}
static void run(void) { smp_hook = inv; smp_set_core_entry(1, core1_entry); mb_start(); smp_hook = NULL; }
static void mk(int i, const char *name, void (*fn)(void *), unsigned prio, uint32_t aff) {
    CHECK(mb_task_create(&T[i], name, fn, (void *)(intptr_t)i, stacks[i], STK, prio) == MB_OK, "create %s", name);
    if (aff != MB_CORE_ANY) CHECK(mb_task_set_affinity(&T[i], aff) == MB_OK, "affinity %s", name);
}
static void work(int i, uint64_t us) { core_runs[i][mb_core_id()]++; sim_work(us); }

// ---- 1. 4 つの同じ優先度の計算: 両コアに広がる ----
static void busy(void *a) { const int i = (int)(intptr_t)a; for (int n = 0; n < 400; n++) work(i, 10); }
static void t_spread(void) {
    begin("1. four busy tasks of one priority spread over both cores (slice 100us)", 11);
    mb_set_slice_us(100);
    for (int i = 0; i < 4; i++) mk(i, "busy", busy, 10, MB_CORE_ANY);
    run();
    unsigned on0 = 0, on1 = 0;
    for (int i = 0; i < 4; i++) { on0 += core_runs[i][0]; on1 += core_runs[i][1]; CHECK(core_runs[i][0] + core_runs[i][1] == 400, "task %d ran %u", i, core_runs[i][0] + core_runs[i][1]); }
    printf("    core0 %u steps, core1 %u steps, %u IPIs, finished at %llu us (one core would need 16000)\n", on0, on1, smp_ipis, (unsigned long long)smp_now());
    CHECK(on0 > 400 && on1 > 400, "both cores worked");
}

// ---- 2. affinity で固定したタスクは、そのコアだけで走る ----
static void t_pinned(void) {
    begin("2. pinned tasks stay on their core", 22);
    mb_set_slice_us(50);
    mk(0, "p0", busy, 10, MB_CORE0);
    mk(1, "p1", busy, 10, MB_CORE1);
    mk(2, "any", busy, 10, MB_CORE_ANY);
    run();
    CHECK(core_runs[0][1] == 0 && core_runs[0][0] == 400, "p0 ran on core1 %u times", core_runs[0][1]);
    CHECK(core_runs[1][0] == 0 && core_runs[1][1] == 400, "p1 ran on core0 %u times", core_runs[1][0]);
    CHECK(core_runs[2][0] + core_runs[2][1] == 400, "any finished");
}

// ---- 3. 置き場所: いちばん低いタスクが走っているコアをプリエンプションする ----
static mb_sem_t s3;
static int m3_core = -1;
static uint64_t m3_at, give_at;
static void h3(void *a) { (void)a; for (int n = 0; n < 50; n++) { sim_work(20); if (n == 10) { give_at = smp_now(); mb_sem_give(&s3); } } }
static void l3(void *a) { (void)a; for (int n = 0; n < 100; n++) sim_work(20); }
static void m3(void *a) { (void)a; mb_sem_take(&s3, MB_FOREVER); m3_core = (int)mb_core_id(); m3_at = smp_now(); sim_work(50); }
static void t_place(void) {
    begin("3. a woken task preempts the core running the lowest priority (H 5 on core0, L 20 anywhere, M 10 wakes)", 33);
    mb_sem_init(&s3, 0, 1);
    mk(0, "H", h3, 5, MB_CORE0);
    mk(1, "L", l3, 20, MB_CORE_ANY);
    mk(2, "M", m3, 10, MB_CORE_ANY);
    run();
    CHECK(m3_core == 1, "M started on core %d", m3_core);
    CHECK(m3_at >= give_at && m3_at - give_at <= 10, "M started %llu us after the give", (unsigned long long)(m3_at - give_at));
}

// ---- 4. コアをまたいだ起床の遅れ ----
static mb_sem_t s4;
static uint64_t lat_max, lat_sum; static unsigned lat_n;
static volatile uint64_t g_at;
static void w4(void *a) { (void)a; for (int n = 0; n < 50; n++) { mb_sem_take(&s4, MB_FOREVER); const uint64_t d = smp_now() - g_at; lat_sum += d; lat_n++; if (d > lat_max) lat_max = d; CHECK(mb_core_id() == 1, "waiter on core1"); } }
static void g4(void *a) { (void)a; for (int n = 0; n < 50; n++) { sim_work(100); g_at = smp_now(); mb_sem_give(&s4); } }
static void t_wake(void) {
    begin("4. wake across cores (waiter pinned to core1, giver on core0)", 44);
    mb_sem_init(&s4, 0, 64);
    lat_max = lat_sum = 0; lat_n = 0;
    mk(0, "waiter", w4, 3, MB_CORE1);
    mk(1, "giver", g4, 10, MB_CORE0);
    run();
    printf("    %u wakes, latency max %llu us, avg %.1f us (simulated)\n", lat_n, (unsigned long long)lat_max, lat_n ? (double)lat_sum / lat_n : 0.0);
    CHECK(lat_n == 50 && lat_max <= 10, "all woken quickly");
}

// ---- 5. 優先度の貸し出しがコアをまたぐ ----
static mb_mutex_t m5;
static unsigned l5_seen_prio;
static int m5_ran_while_boosted;
static volatile int h5_waiting;
static void l5(void *a) { (void)a; mb_mutex_lock(&m5, MB_FOREVER); for (int n = 0; n < 40; n++) { sim_work(10); if (h5_waiting && mb_self()->prio < l5_seen_prio) l5_seen_prio = mb_self()->prio; } mb_mutex_unlock(&m5); }
static void m5f(void *a) { (void)a; mb_sleep_us(20); for (int n = 0; n < 60; n++) { if (m5.owner == &T[0] && T[0].prio < 10) m5_ran_while_boosted++; sim_work(10); } }
static void h5(void *a) { (void)a; mb_sleep_us(60); h5_waiting = 1; mb_mutex_lock(&m5, MB_FOREVER); h5_waiting = 0; mb_mutex_unlock(&m5); }
static void t_inherit(void) {
    begin("5. priority inheritance across cores (L 20 on core0 holds, H 2 on core1 waits, M 10 on core0)", 55);
    mb_mutex_init(&m5, "m5");
    l5_seen_prio = 99; m5_ran_while_boosted = 0; h5_waiting = 0;
    mk(0, "L", l5, 20, MB_CORE0);
    mk(1, "H", h5, 2, MB_CORE1);
    mk(2, "M", m5f, 10, MB_CORE0);
    run();
    CHECK(l5_seen_prio == 2, "L was lent priority %u", l5_seen_prio);
    CHECK(m5_ran_while_boosted == 0, "M ran %d times on core0 while L was boosted", m5_ran_while_boosted);
}

// ---- 6. 関所: 両コアとも印の無いタスクだけ ----
static unsigned hook_calls;
static void gate_hook6(void) { hook_calls++; }
static void q6(void *a) { const int i = (int)(intptr_t)a; for (int n = 0; n < 200; n++) work(i, 10); }
static void close6(void *a) { (void)a; mb_gate_close_isr(); }
static void open6(void *a) { (void)a; mb_gate_open_isr(); }
static void t_gate(void) {
    begin("6. the gate keeps QMI-marked tasks off both cores", 66);
    hook_calls = 0;
    mb_gate_set_hook(gate_hook6);
    mk(0, "qmi0", q6, 10, MB_CORE_ANY); mb_task_set_qmi(&T[0], true);
    mk(1, "qmi1", q6, 10, MB_CORE_ANY); mb_task_set_qmi(&T[1], true);
    mk(2, "sram", q6, 12, MB_CORE_ANY);
    sim_at_core(0, 300, close6, NULL);
    sim_at_core(0, 800, open6, NULL);
    run();
    printf("    hook called %u times\n", hook_calls);
    CHECK(hook_calls >= 1, "hook called");
    CHECK(core_runs[0][0] + core_runs[0][1] == 200 && core_runs[2][0] + core_runs[2][1] == 200, "all finished");
}

// ---- 7. ほかのコアで走っているタスクを消す ----
static volatile int x7_steps, x7_after_delete;
static volatile int deleted7;
static void x7(void *a) { (void)a; for (;;) { if (deleted7) x7_after_delete++; x7_steps++; sim_work(5); } }
static void d7(void *a) { (void)a; sim_work(200); CHECK(T[0].on_core == 1, "X runs on core1"); CHECK(mb_task_delete(&T[0]) == MB_OK, "delete"); deleted7 = 1; CHECK(T[0].on_core < 0 && T[0].state == MB_T_DEAD, "X is off core1 when delete returns"); sim_work(200); }
static void t_delete(void) {
    begin("7. deleting a task running on the other core waits until it is off that core", 77);
    x7_steps = x7_after_delete = deleted7 = 0;
    mk(0, "X", x7, 10, MB_CORE1);
    mk(1, "D", d7, 10, MB_CORE0);
    run();
    CHECK(x7_after_delete == 0, "X ran %d steps after delete returned", x7_after_delete);
}

// ---- 8. 乱数で混ぜる ----
static mb_mutex_t rm[3];
static mb_sem_t rs;
static uint32_t rr = 1;
static unsigned rnd(unsigned n) { rr ^= rr << 13; rr ^= rr >> 17; rr ^= rr << 5; return rr % n; }
static void rtask(void *a) {
    const int i = (int)(intptr_t)a;
    for (int n = 0; n < 120; n++) {
        const unsigned op = rnd(12);
        if (op < 3) { const unsigned m = rnd(3); if (mb_mutex_lock(&rm[m], (int64_t)rnd(300)) == MB_OK) { work(i, rnd(40)); mb_mutex_unlock(&rm[m]); } }
        else if (op < 5) { mb_sem_take(&rs, (int64_t)rnd(200)); }
        else if (op == 5) { mb_sem_give(&rs); }
        else if (op == 6) { mb_sleep_us(rnd(100)); }
        else if (op == 7) { mb_task_set_prio(NULL, 5u + rnd(20)); }
        else if (op == 8) { static const uint32_t a3[3] = { MB_CORE0, MB_CORE1, MB_CORE_ANY }; mb_task_set_affinity(&T[rnd(8)], a3[rnd(3)]); }
        else if (op == 9) { mb_task_t *o = &T[rnd(8)]; if (o != mb_self() && o->state != MB_T_DEAD && !o->owned && !o->want && !o->suspended) { if (mb_task_suspend(o) == MB_OK) { work(i, rnd(50)); mb_task_resume(o); } } }
        else if (op == 10) { mb_yield(); }
        else work(i, rnd(60));
    }
}
static void risr(void *a) { (void)a; mb_sem_give_isr(&rs); }
static void t_random(void) {
    printf("8. random mix on 2 cores (8 tasks, affinity changes, 3 mutexes, semaphore, suspend, priority changes, ISRs on both cores), 30 seeds\n");
    uint32_t sw0 = 0, sw1 = 0, ipis = 0;
    for (uint32_t seed = 1; seed <= 30; seed++) {
        smp_reset(seed * 7919u);
        mb_init();
        rr = seed;
        mb_set_slice_us(seed % 3 ? 200 : 0);
        for (int m = 0; m < 3; m++) mb_mutex_init(&rm[m], "rm");
        mb_sem_init(&rs, 0, 4);
        for (int i = 0; i < 8; i++) { static const uint32_t a3[3] = { MB_CORE0, MB_CORE1, MB_CORE_ANY }; mk(i, "r", rtask, 5u + rnd(20), a3[rnd(3)]); }
        for (int e = 0; e < 20; e++) sim_at_core(rnd(2), 50u + rnd(20000), risr, NULL);
        run();
        for (int i = 0; i < 8; i++) CHECK(T[i].state == MB_T_DEAD, "seed %u task %d state %u", seed, i, T[i].state);
        sw0 += smp_switches[0]; sw1 += smp_switches[1]; ipis += smp_ipis;
    }
    printf("    switches core0 %u core1 %u, IPIs %u\n", sw0, sw1, ipis);
}

int main(void) {
    t_spread();
    t_pinned();
    t_place();
    t_wake();
    t_inherit();
    t_gate();
    t_delete();
    t_random();
    printf("rtos smp: %ld checks, %s\n", checks, fails ? "NG" : "OK");
    return fails ? 1 : 0;
}
