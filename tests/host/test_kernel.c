// M33BEATOS のカーネルの試し（2026-10-17）。ホストの模擬器（port_host.c）の上で、場面ごとに mb_init -> タスクを作る -> mb_start で走らせ、
// 起きた順番（記録）・時刻・優先度を確かめる。最後に乱数でたくさんの操作を混ぜ、カーネルの中の決まり（不変の条件）を毎回確かめる。
// カーネルのソースを取り込むのは、中の列・ビットの表を不変の条件で確かめるため
#include "mb_kernel.c"
#include "mb_prof.c"          // プロファイル（2026-10-23）
#include "port_host.h"
#include <stdio.h>
#include <stdlib.h>

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("  NG  line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static char trace[4096];
static void tr(const char *s) { strncat(trace, s, sizeof trace - strlen(trace) - 2); strcat(trace, " "); }
static void trf(const char *fmt, unsigned v) { char b[64]; snprintf(b, sizeof b, fmt, v); tr(b); }

#define STK 1024
static uint32_t stacks[16][STK / 4];
static mb_task_t T[16];

static void begin(const char *name) { printf("%s\n", name); trace[0] = 0; sim_reset(); mb_init(); }
static void run(void) { mb_start(); }
static void mk(int i, const char *name, void (*fn)(void *), unsigned prio) {
    CHECK(mb_task_create(&T[i], name, fn, (void *)(intptr_t)i, stacks[i], STK, prio) == MB_OK, "create %s", name);
}
static void expect_trace(const char *want) {
    char w[4096]; snprintf(w, sizeof w, "%s ", want);
    CHECK(!strcmp(trace, w), "trace\n      got  [%s]\n      want [%s]", trace, w);
}

// ---- 不変の条件（カーネルの中を直接見る）----
static void invariants(void) {
    uint32_t map = 0;
    for (unsigned p = 0; p < MB_PRIOS; p++) {
        if (!link_empty(&ready[p])) map |= 1u << p;
        for (mb_link_t *l = ready[p].next; l != &ready[p]; l = l->next) {
            mb_task_t *t = TASK_OF(l, link);
            CHECK(t->prio == p && t->state == MB_T_READY && !t->suspended, "ready list %u holds %s (prio %u state %u)", p, t->name, t->prio, t->state);
        }
    }
    CHECK(map == ready_map, "ready_map %08x != lists %08x", ready_map, map);
    uint64_t last = 0;
    for (mb_link_t *l = timeouts.next; l != &timeouts; l = l->next) {
        mb_task_t *t = TASK_OF(l, tlink);
        CHECK(t->wake_at >= last, "timeouts out of order"); last = t->wake_at;
        CHECK(t->state == MB_T_BLOCKED || t->state == MB_T_SLEEP, "%s in timeouts but state %u", t->name, t->state);
    }
    // タスクから見たとき、走っているタスクより、プリエンプションを許可する優先度上限を越えて高いタスクが待たされていない
    // 関所が閉じている間は、印のあるタスクだけが走る（高いタスクが待たされてよい）
    if (started && mb_cur && !mb_port_in_isr() && gate_closed)
        CHECK(!mb_cur->qmi, "%s runs while the gate is closed (it has the QMI mark %u)", mb_cur->name, mb_cur->qmi);
    if (started && mb_cur && !mb_port_in_isr() && !gate_closed)
        CHECK(top_prio() >= run_limit(mb_cur), "%s runs (prio %u, limit %u) while prio %u is ready", mb_cur->name, mb_cur->prio, mb_cur->preempt_limit, top_prio());
    for (mb_task_t *t = pre_top; t; t = t->pre_next) CHECK(t->preempted && t != mb_cur, "%s in the preempted chain", t->name);
    for (mb_task_t *t = all_tasks; t; t = t->all_next) {
        CHECK(t->preempt_limit == MB_PREEMPT_LIMIT_NONE || t->preempt_limit <= t->base_prio, "%s preempt limit %u above its prio %u", t->name, t->preempt_limit, t->base_prio);
        // いまの優先度 = 決めた優先度と、持っているミューテックスの待ちのいちばん高い優先度の高い方
        unsigned p = t->base_prio;
        for (mb_mutex_t *m = t->owned; m; m = m->next_owned) {
            CHECK(m->owner == t, "%s owns %s but owner differs", t->name, m->name);
            mb_task_t *w = waitq_top(&m->q);
            if (w && w->prio < p) p = w->prio;
        }
        CHECK(t->prio == p, "%s prio %u, want %u (lending)", t->name, t->prio, p);
        CHECK(!(t->suspended && (t->owned || t->want)), "%s is suspended while it holds or waits for a mutex", t->name);
        if (t->want) CHECK(t->waitq == &t->want->q && t->state == MB_T_BLOCKED, "%s wants %s but not queued", t->name, t->want->name);
        if (t->waitq) {                                 // 待ちの列は優先度の順
            unsigned lp = 0;
            for (mb_link_t *l = t->waitq->head.next; l != &t->waitq->head; l = l->next) { mb_task_t *w = TASK_OF(l, link); CHECK(w->prio >= lp, "wait queue out of order"); lp = w->prio; }
        }
    }
}

// ============ 1. 優先度で割り込む・同じ優先度は到着順 ============
static mb_sem_t s1;
static void t1_high(void *a) { (void)a; tr("H:wait"); mb_sem_take(&s1, MB_FOREVER); tr("H:got"); }
static void t1_low(void *a) {
    (void)a; tr("L:start");
    mk(1, "H", t1_high, 2);                             // 高いタスクを作る -> すぐ H が走る
    tr("L:give"); mb_sem_give(&s1); tr("L:after");
}
static void test_preempt(void) {
    begin("1. preemption by priority");
    mb_sem_init(&s1, 0, 0);
    mk(0, "L", t1_low, 10);
    run();
    expect_trace("L:start H:wait L:give H:got L:after");
}

// ============ 2. 眠り（tickless）============
static void t2(void *a) {
    const int i = (int)(intptr_t)a;
    static const uint32_t d[] = { 1000, 300, 700 };
    mb_sleep_us(d[i]);
    trf("w%u", (unsigned)i); trf("@%u", (unsigned)sim_now());
}
static void test_sleep(void) {
    begin("2. sleep, tickless (one alarm per wake time)");
    mk(0, "a", t2, 5); mk(1, "b", t2, 5); mk(2, "c", t2, 5);
    run();
    expect_trace("w1 @300 w2 @700 w0 @1000");
    CHECK(sim_alarms_fired == 3, "alarms fired %u (want 3: no periodic tick)", sim_alarms_fired);
}

// ============ 3. タイムスライス ============
static void t3(void *a) {
    const int i = (int)(intptr_t)a;
    for (int k = 0; k < 4; k++) { sim_work(1000); trf(i ? "B%u" : "A%u", (unsigned)(sim_now() / 1000)); }
}
static void test_slice(void) {
    begin("3. time slice 2 ms between equal priorities");
    mb_set_slice_us(2000);
    mk(0, "A", t3, 5); mk(1, "B", t3, 5);
    run();
    expect_trace("A1 A2 B3 B4 A5 A6 B7 B8");
    begin("3b. no slice: run to the end");
    mb_set_slice_us(0);
    mk(0, "A", t3, 5); mk(1, "B", t3, 5);
    run();
    expect_trace("A1 A2 A3 A4 B5 B6 B7 B8");
}

// ============ 3c. 上位のタスクが頻繁に割り込んでも、同じ優先度で回る（2026-12-13）============
// 割り込まれて戻るたびにスライスの期限を付け直していたので、2 ms ごとに起きるシェルの
// ようなタスクがいると期限が来ず、CPU を使い切るタスクの後ろの同じ優先度のタスクが
// 一度も走れなかった。タスクごとのスライス（mb_task_set_slice_us）も確かめる
static uint64_t t3c_a_end, t3c_b_first;
static void t3c_busy(void *a) {
    const int i = (int)(intptr_t)a;
    for (int k = 0; k < 8; k++) {
        sim_work(500);
        if (i == 1 && !t3c_b_first) t3c_b_first = sim_now();
    }
    if (i == 0) t3c_a_end = sim_now();
}
static void t3c_high(void *a) {
    (void)a;
    for (int k = 0; k < 40; k++) { mb_sleep_us(300); sim_work(50); }
}
static void test_slice_preempted(void) {
    begin("3c. slice survives frequent preemption by a higher task");
    mb_set_slice_us(0);
    mk(0, "A", t3c_busy, 22); mk(1, "B", t3c_busy, 22); mk(2, "H", t3c_high, 20);
    mb_task_set_slice_us(&T[0], 1000); mb_task_set_slice_us(&T[1], 1000);
    t3c_a_end = t3c_b_first = 0;
    run();
    CHECK(t3c_b_first && t3c_b_first < t3c_a_end, "B first ran at %u us, A ended at %u us (B must run before A ends)", (unsigned)t3c_b_first, (unsigned)t3c_a_end);
    printf("  %s  B first at %u us, A ended at %u us\n", (t3c_b_first && t3c_b_first < t3c_a_end) ? "OK" : "NG", (unsigned)t3c_b_first, (unsigned)t3c_a_end);
}

// ============ 3d. 同じ優先度でミューテックスを取り合っても行列にならない（2026-12-13）============
// 手渡しで持ち主になったタスクが、同じ優先度で CPU を使い切るタスクのスライスを
// 待つ間、相手もまた待たされていた。持ち主を先に走らせ、残りのスライスを渡す
static mb_mutex_t m3d;
static uint64_t t3d_done[2], t3d_c_end;
static void t3d_user(void *a) {
    const int i = (int)(intptr_t)a;
    for (int k = 0; k < 200; k++) {
        mb_mutex_lock(&m3d, MB_FOREVER); sim_work(5); mb_mutex_unlock(&m3d);
        sim_work(5);
    }
    t3d_done[i] = sim_now();
}
static void t3d_busy(void *a) { (void)a; for (int k = 0; k < 40; k++) sim_work(500); t3d_c_end = sim_now(); }
static void t3d_high(void *a) { (void)a; for (int k = 0; k < 60; k++) { mb_sleep_us(300); sim_work(20); } }
static void test_mutex_convoy(void) {
    begin("3d. no lock convoy between equal priorities under time slicing");
    mb_set_slice_us(0);
    mb_mutex_init(&m3d, "m3d");
    mk(0, "A", t3d_user, 22); mk(1, "B", t3d_user, 22); mk(2, "C", t3d_busy, 22); mk(3, "H", t3d_high, 20);
    for (int i = 0; i < 3; i++) mb_task_set_slice_us(&T[i], 1000);
    t3d_done[0] = t3d_done[1] = t3d_c_end = 0;
    run();
    const uint64_t ab = t3d_done[0] > t3d_done[1] ? t3d_done[0] : t3d_done[1];
    CHECK(ab && ab < t3d_c_end, "A and B done at %u us, C at %u us (A and B need 4 ms of CPU, C 20 ms)", (unsigned)ab, (unsigned)t3d_c_end);
    printf("  %s  A/B done at %u us, C at %u us\n", (ab && ab < t3d_c_end) ? "OK" : "NG", (unsigned)ab, (unsigned)t3d_c_end);
}

// ============ 4. ミューテックスの基本 ============
static mb_mutex_t m4;
static void t4_other(void *a) { (void)a; CHECK(mb_mutex_unlock(&m4) == MB_ERR_STATE, "unlock by a non-owner must fail"); CHECK(mb_mutex_lock(&m4, MB_NO_WAIT) == MB_TIMEOUT, "trylock while held"); tr("O"); }
static void t4(void *a) {
    (void)a;
    CHECK(mb_mutex_lock(&m4, MB_FOREVER) == MB_OK, "lock");
    CHECK(mb_mutex_lock(&m4, MB_FOREVER) == MB_OK, "recursive lock");
    CHECK(m4.count == 2, "count %u", m4.count);
    mk(1, "O", t4_other, 3);
    CHECK(mb_mutex_unlock(&m4) == MB_OK && m4.owner == mb_cur, "first unlock keeps it");
    CHECK(mb_mutex_unlock(&m4) == MB_OK && m4.owner == NULL, "second unlock frees it");
    CHECK(mb_mutex_unlock(&m4) == MB_ERR_STATE, "unlock a free mutex");
    tr("T");
}
static void test_mutex_basic(void) {
    begin("4. mutex: recursive, errors");
    mb_mutex_init(&m4, "m4");
    mk(0, "T", t4, 5);
    run();
    expect_trace("O T");
}

// ============ 5. 優先度の貸し出し（典型の逆転）============
static mb_mutex_t m5;
static void t5_h(void *a) { (void)a; tr("H:lock"); mb_mutex_lock(&m5, MB_FOREVER); tr("H:got"); mb_mutex_unlock(&m5); }
static void t5_m(void *a) { (void)a; tr("M:run"); sim_work(5000); tr("M:done"); }
static void t5_l(void *a) {
    (void)a;
    mb_mutex_lock(&m5, MB_FOREVER); tr("L:locked");
    mk(1, "M", t5_m, 5);                                // 中くらいが走る（L より高い）
    tr("L:back");
    sim_work(100);
    trf("L:prio%u", T[0].prio);                         // H が待っているので H の優先度（1）を借りている
    mb_mutex_unlock(&m5);
    trf("L:prio%u", T[0].prio);
}
static void t5_trigger(void *a) { (void)a; mk(2, "H", t5_h, 1); }   // M が走っている間に H が現れる（割り込みからタスクを作るふり）
static void test_lending(void) {
    begin("5. priority lending (inversion)");
    mb_mutex_init(&m5, "m5");
    mk(0, "L", t5_l, 10);
    sim_at(1000, t5_trigger, NULL);
    run();
    // M が走る -> H が現れて待つ -> L が H の優先度を借りて M より先に走る -> 手放すと H -> M の続き（L より高い）-> L
    expect_trace("L:locked M:run H:lock L:back L:prio1 H:got M:done L:prio10");
}

// ============ 6. 貸し出しの鎖 ============
static mb_mutex_t m6a, m6b;
static void t6_h(void *a) { (void)a; mb_mutex_lock(&m6b, MB_FOREVER); tr("H:got"); mb_mutex_unlock(&m6b); }
static void t6_mid(void *a) { (void)a; mb_mutex_lock(&m6b, MB_FOREVER); tr("Mid:b"); mb_mutex_lock(&m6a, MB_FOREVER); tr("Mid:a"); mb_mutex_unlock(&m6a); mb_mutex_unlock(&m6b); }
static void t6_l(void *a) {
    (void)a;
    mb_mutex_lock(&m6a, MB_FOREVER);
    mk(1, "Mid", t6_mid, 6);                            // Mid: b を取って a を待つ（L に 6 を貸す）
    mk(2, "H", t6_h, 2);                                // H: b を待つ（Mid に 2、Mid から L へ 2）
    trf("L:prio%u", T[0].prio); trf("Mid:prio%u", T[1].prio);
    mb_mutex_unlock(&m6a);
    trf("L:prio%u", T[0].prio);
}
static void test_chain(void) {
    begin("6. lending through a chain (H -> Mid -> L)");
    mb_mutex_init(&m6a, "a"); mb_mutex_init(&m6b, "b");
    mk(0, "L", t6_l, 12);
    run();
    expect_trace("Mid:b L:prio2 Mid:prio2 Mid:a H:got L:prio12");
}

// ============ 7. ミューテックスの時間切れで貸した分を戻す ============
static mb_mutex_t m7;
static void t7_h(void *a) { (void)a; const int rc = mb_mutex_lock(&m7, 2000); trf("H:rc%u", (unsigned)-rc); trf("@%u", (unsigned)sim_now()); }
static void t7_l(void *a) {
    (void)a;
    mb_mutex_lock(&m7, MB_FOREVER);
    mk(1, "H", t7_h, 3);
    trf("L:prio%u", T[0].prio);
    sim_work(5000);                                     // その間に H が時間切れ
    trf("L:prio%u", T[0].prio);
    mb_mutex_unlock(&m7);
}
static void test_mutex_timeout(void) {
    begin("7. mutex timeout gives the lent priority back");
    mb_mutex_init(&m7, "m7");
    mk(0, "L", t7_l, 9);
    run();
    expect_trace("L:prio3 H:rc1 @2000 L:prio9");
}

// ============ 8. 手渡しは優先度の順（同じなら到着順）============
static mb_mutex_t m8;
static void t8_w(void *a) { const int i = (int)(intptr_t)a; mb_mutex_lock(&m8, MB_FOREVER); trf("w%u", (unsigned)i); mb_mutex_unlock(&m8); }
static void t8_l(void *a) {
    (void)a;
    mb_mutex_lock(&m8, MB_FOREVER);
    mk(1, "w1", t8_w, 7); mk(2, "w2", t8_w, 4); mk(3, "w3", t8_w, 7); mk(4, "w4", t8_w, 4);
    mb_mutex_unlock(&m8);
    tr("L");
}
static void test_handoff(void) {
    begin("8. hand-off order");
    mb_mutex_init(&m8, "m8");
    mk(0, "L", t8_l, 3);                                // 待ちのタスクより高い: 全員が並んでから手放す
    run();
    expect_trace("L w2 w4 w1 w3");
}

// ============ 9. 割り込みからのセマフォ・時間切れ ============
static mb_sem_t s9;
static void isr_give(void *a) { (void)a; mb_sem_give_isr(&s9); }
static void t9(void *a) {
    (void)a;
    trf("rc%u", (unsigned)-mb_sem_take(&s9, 1000)); trf("@%u", (unsigned)sim_now());   // 時間切れ
    trf("rc%u", (unsigned)-mb_sem_take(&s9, MB_FOREVER)); trf("@%u", (unsigned)sim_now());   // 2500 の割り込みで
}
static void test_sem_isr(void) {
    begin("9. semaphore from an interrupt, timeout");
    mb_sem_init(&s9, 0, 1);
    mk(0, "T", t9, 5);
    sim_at(2500, isr_give, NULL);
    run();
    expect_trace("rc1 @1000 rc0 @2500");
}

// ============ 10. フラグ ============
static mb_flags_t f10;
static void t10_any(void *a) { (void)a; uint32_t got; mb_flags_wait(&f10, 0x3, MB_FLAGS_ANY | MB_FLAGS_CLEAR, MB_FOREVER, &got); trf("any%x", got); }
static void t10_all(void *a) { (void)a; uint32_t got; mb_flags_wait(&f10, 0xC, MB_FLAGS_ALL, MB_FOREVER, &got); trf("all%x", got); }
static void t10(void *a) {
    (void)a;
    mk(1, "any", t10_any, 2); mk(2, "all", t10_all, 3);
    mb_flags_set(&f10, 0x4); tr("s4");
    mb_flags_set(&f10, 0x1); tr("s1");                  // any が起きて 0x1 を下ろす
    mb_flags_set(&f10, 0x8); tr("s8");                  // all が起きる（0x4|0x8）
    trf("bits%x", f10.bits);
}
static void test_flags(void) {
    begin("10. flags: any / all / clear");
    mb_flags_init(&f10);
    mk(0, "T", t10, 5);
    run();
    expect_trace("s4 any5 s1 allc s8 bitsc");
}

// ============ 11. 列 ============
static mb_queue_t q11; static uint32_t q11buf[2];
static void isr_send(void *a) { uint32_t v = (uint32_t)(uintptr_t)a; mb_queue_send_isr(&q11, &v); }
static void t11_cons(void *a) { (void)a; for (int k = 0; k < 6; k++) { uint32_t v; mb_queue_recv(&q11, &v, MB_FOREVER); trf("r%u", v); sim_work(100); } }
static void t11_prod(void *a) { (void)a; for (uint32_t v = 1; v <= 5; v++) { mb_queue_send(&q11, &v, MB_FOREVER); trf("s%u", v); } }
static void test_queue(void) {
    begin("11. queue: both sides block, send from an interrupt");
    mb_queue_init(&q11, q11buf, 4, 2);
    mk(0, "cons", t11_cons, 6); mk(1, "prod", t11_prod, 7);
    sim_at(10000, isr_send, (void *)(uintptr_t)99);
    run();
    expect_trace("r1 s1 r2 s2 r3 s3 r4 s4 r5 s5 r99");   // 受け手の方が高い: 送るたびに受け手が走る
}

// ============ 12. 一時停止・再開・消す・優先度を変える ============
static void t12_w(void *a) { (void)a; for (;;) { tr("W"); mb_sleep_us(1000); } }
static void t12(void *a) {
    (void)a;
    mk(1, "W", t12_w, 4);
    mb_sleep_us(1500); tr("A");                         // W が 2 回
    mb_task_suspend(&T[1]); mb_sleep_us(3000); tr("B"); // その間 W は走らない
    mb_task_resume(&T[1]); mb_sleep_us(500); tr("C");
    CHECK(mb_task_set_prio(&T[1], 8) == MB_OK && T[1].prio == 8, "set prio");
    CHECK(mb_task_delete(&T[1]) == MB_OK, "delete");
    mb_sleep_us(3000); tr("D");
}
static mb_mutex_t m12;
static void t12_holder(void *a) { (void)a; mb_mutex_lock(&m12, MB_FOREVER); tr("H"); mb_sleep_us(2000); mb_mutex_unlock(&m12); }
static void t12_waiter(void *a) { (void)a; mb_sleep_us(500); tr("w"); mb_mutex_lock(&m12, MB_FOREVER); tr("W"); mb_mutex_unlock(&m12); }
static void t12_check_mutex(void *a) {
    (void)a;
    mb_mutex_init(&m12, "m12");
    mk(1, "H", t12_holder, 4);
    mk(2, "W", t12_waiter, 3);
    mb_sleep_us(1000);                                  // H が lock して寝ている、W が lock 待ちで blocked
    CHECK(mb_task_suspend(&T[1]) == MB_ERR_STATE, "suspend task holding a mutex must fail");
    CHECK(mb_task_suspend(&T[2]) == MB_ERR_STATE, "suspend task waiting for a mutex must fail");
    mb_sleep_us(3000);                                  // 完了を待つ
}
static void test_suspend(void) {
    begin("12. suspend / resume / set_prio / delete");
    mk(0, "T", t12, 5);
    run();
    expect_trace("W W A B W C D");

    begin("12b. suspend refused for tasks holding or waiting on a mutex");
    mk(0, "M", t12_check_mutex, 5);
    run();
    expect_trace("H w W");
}

// ============ 13. 輪になった待ち（デッドロック）は時間切れで抜ける ============
static mb_mutex_t m13a, m13b;
static void t13(void *a) {
    const int i = (int)(intptr_t)a;
    mb_mutex_t *x = i ? &m13b : &m13a, *y = i ? &m13a : &m13b;
    mb_mutex_lock(x, MB_FOREVER);
    mb_sleep_us(100);
    const int rc = mb_mutex_lock(y, 1000 + 500 * i);
    trf(i ? "B%u" : "A%u", (unsigned)-rc);
    if (rc == MB_OK) mb_mutex_unlock(y);
    mb_mutex_unlock(x);
}
static void test_deadlock(void) {
    begin("13. lock cycle ends by timeout (lending does not loop)");
    mb_mutex_init(&m13a, "a"); mb_mutex_init(&m13b, "b");
    mk(0, "A", t13, 5); mk(1, "B", t13, 6);
    run();
    expect_trace("A1 B0");                              // A が時間切れ -> a が空き、B が取れる
}

// ============ 15. プリエンプションを許可する優先度上限 ============
static void t15_tag(void *a) { tr((const char *)a); }
static void isr_mk_m(void *a) { (void)a; mk(1, "M", t15_tag, 7); T[1].arg = "M"; }
static void isr_mk_h(void *a) { (void)a; mk(2, "H", t15_tag, 3); T[2].arg = "H"; }
static void t15_l(void *a) {
    (void)a;
    unsigned old;
    CHECK(mb_task_set_preempt_limit(NULL, 11, NULL) == MB_ERR_PARAM, "a limit above the own priority is refused");
    CHECK(mb_task_set_preempt_limit(NULL, 5, &old) == MB_OK && old == MB_PREEMPT_LIMIT_NONE, "set the limit");
    tr("L:start");
    sim_work(3000);                                     // 1000 に M（7）: 上限 5 より低いので待つ。2000 に H（3）: プリエンプションする
    tr("L:end");
}
static void test_limit(void) {
    begin("15. preemption priority limit: only tasks above the limit preempt");
    mk(0, "L", t15_l, 10);
    sim_at(1000, isr_mk_m, NULL); sim_at(2000, isr_mk_h, NULL);
    run();
    expect_trace("L:start H L:end M");
}
static void t15b(void *a) {
    const int i = (int)(intptr_t)a;
    if (i == 0) mb_task_set_preempt_limit(NULL, 4, NULL);
    for (int k = 0; k < 4; k++) { sim_work(1000); trf(i ? "B%u" : "A%u", (unsigned)(sim_now() / 1000)); }
}
static void test_limit_slice(void) {
    begin("15b. no time slice while a limit is set");
    mb_set_slice_us(2000);
    mk(0, "A", t15b, 5); mk(1, "B", t15b, 5);
    run();
    expect_trace("A1 A2 A3 A4 B5 B6 B7 B8");
    mb_set_slice_us(0);
}
static void t15c(void *a) {
    (void)a;
    mb_task_set_preempt_limit(NULL, 2, NULL);
    mk(1, "M", t15_tag, 6); T[1].arg = "M";
    tr("L:1");
    mb_yield();                                         // 自分から譲れば、上限で待たせていた M が走る
    tr("L:2");
    mk(2, "H", t15_tag, 4); T[2].arg = "H";
    tr("L:3");
    mb_task_set_preempt_limit(NULL, MB_PREEMPT_LIMIT_NONE, NULL);   // 上限を外すと、待たされていた H がすぐ走る
    tr("L:4");
}
static void test_limit_yield(void) {
    begin("15c. yield and removing the limit let the held tasks run");
    mk(0, "L", t15c, 8);
    run();
    expect_trace("L:1 M L:2 L:3 H L:4");
}
static void t15e_h(void *a) { (void)a; mb_task_set_preempt_limit(NULL, 1, NULL); tr("H:start"); sim_work(2000); tr("H:end"); }
static void isr_mk_h2(void *a) { (void)a; mk(2, "H", t15e_h, 3); }
static void isr_mk_x(void *a) { (void)a; mk(3, "X", t15_tag, 0); T[3].arg = "X"; }
static void isr_mk_m2(void *a) { (void)a; mk(1, "M", t15_tag, 7); T[1].arg = "M"; }
static void isr_mk_n(void *a) { (void)a; mk(4, "N", t15_tag, 2); T[4].arg = "N"; }
static void test_limit_nest(void) {
    // L（10・上限 5）に M（7）が待たされ、H（3・上限 1）が L にプリエンプションし、N（2）が H に待たされ、X（0）が H にプリエンプションする。
    // X が終わると H へ戻り（N より先）、H が終わると N（L の上限より高い）、そのあと L へ戻り（M より先）、最後に M
    begin("15e. nested: each preempted task comes back before the tasks its limit held");
    mk(0, "L", t15_l, 10);
    sim_at(500, isr_mk_m2, NULL); sim_at(1000, isr_mk_h2, NULL); sim_at(1500, isr_mk_n, NULL); sim_at(2000, isr_mk_x, NULL);
    run();
    expect_trace("L:start H:start X H:end N L:end M");
}
static mb_mutex_t m15;
static void t15d_h(void *a) { (void)a; mb_mutex_lock(&m15, MB_FOREVER); tr("H"); mb_mutex_unlock(&m15); }
static void t15d(void *a) {
    (void)a;
    mb_mutex_lock(&m15, MB_FOREVER);
    mb_task_set_preempt_limit(NULL, 9, NULL);
    mk(1, "H", t15d_h, 2);                              // H が待つ: L は 2 を借りる（上限はいまの優先度まで下がって働く）
    trf("L:prio%u", T[0].prio);
    mk(2, "M", t15_tag, 5); T[2].arg = "M";             // 5 は借りた 2 より低い: 走らない
    tr("L:unlock");
    mb_mutex_unlock(&m15);                              // H が走る。戻ったら L は 12、上限 9 なので M（5）がプリエンプションする
    tr("L:end");
}
static void test_limit_lend(void) {
    begin("15d. preemption priority limit with priority lending");
    mb_mutex_init(&m15, "m15");
    mk(0, "L", t15d, 12);
    run();
    expect_trace("L:prio2 L:unlock H M L:end");
}

// ============ 14. 乱数で混ぜる（不変の条件を毎回）============
#define NT 8
static mb_mutex_t rm[3]; static mb_sem_t rs; static uint32_t seed = 1;
static unsigned rnd(unsigned n) { seed = seed * 1103515245u + 12345u; return (seed >> 16) % n; }
static unsigned held_by[NT][3];
static void t14(void *a) {
    const int i = (int)(intptr_t)a;
    for (int k = 0; k < 400; k++) {
        invariants();
        switch (rnd(6)) {
        case 0: case 1: {                               // 番号の小さい順に取る（輪にならない）・時間切れあり
            unsigned lo = 0;
            for (unsigned j = 0; j < 3; j++) if (held_by[i][j]) lo = j;   // 持っているいちばん大きい番号から先だけ
            const unsigned m = lo + rnd(3 - lo);
            const int rc = mb_mutex_lock(&rm[m], rnd(2) ? MB_FOREVER : (int64_t)rnd(3000));
            if (rc == MB_OK) { held_by[i][m]++; CHECK(rm[m].owner == mb_cur, "owner after lock"); sim_work(rnd(300)); }
            break; }
        case 2:                                         // 持っているものを全部返す
            for (int m = 2; m >= 0; m--) while (held_by[i][m]) { CHECK(mb_mutex_unlock(&rm[m]) == MB_OK, "unlock"); held_by[i][m]--; }
            break;
        case 3:
            if (rnd(4) == 0) mb_task_set_prio(NULL, 3u + rnd(6));   // 自分の決めた優先度を変える（貸し出しの計算が合っているか）
            else if (rnd(3) == 0) {                     // プリエンプションを許可する優先度上限を置く・外す
                const unsigned b = mb_cur->base_prio;
                mb_task_set_preempt_limit(NULL, rnd(2) ? MB_PREEMPT_LIMIT_NONE : rnd(b + 1), NULL);
            }
            else if (rnd(3) == 0) { mb_task_t *o = &T[rnd(NT)]; if (o != mb_cur && o->state != MB_T_DEAD && !o->suspended) { mb_task_suspend(o); sim_work(rnd(400)); mb_task_resume(o); } }
            else mb_sleep_us(rnd(2000));
            break;
        case 4: mb_sem_take(&rs, (int64_t)rnd(1500)); break;
        default: mb_sem_give(&rs); sim_work(rnd(200)); break;
        }
    }
    for (int m = 2; m >= 0; m--) while (held_by[i][m]) { mb_mutex_unlock(&rm[m]); held_by[i][m]--; }
    invariants();
}
static void tick_isr(void *a) { (void)a; mb_sem_give_isr(&rs); invariants(); if (sim_now() < 2000000) sim_at(sim_now() + 777, tick_isr, NULL); }
static void test_random1(void);
static void test_random(void) {
    printf("14. random mix (8 tasks, 3 mutexes, semaphore, interrupts, priority changes, suspend), invariants checked all the time, 40 seeds\n");
    uint64_t sw = 0, al = 0;
    for (uint32_t k = 1; k <= 40; k++) { seed = k * 2654435761u; test_random1(); sw += sim_switches; al += sim_alarms_fired; }
    printf("    %llu switches, %llu alarms in all\n", (unsigned long long)sw, (unsigned long long)al);
}
static void test_random1(void) {
    trace[0] = 0; sim_reset(); mb_init();
    for (int m = 0; m < 3; m++) mb_mutex_init(&rm[m], "rm");
    mb_sem_init(&rs, 0, 4);
    mb_set_slice_us(500);
    memset(held_by, 0, sizeof held_by);
    for (int i = 0; i < NT; i++) mk(i, "r", t14, 3u + (unsigned)rnd(5));
    sim_at(50, tick_isr, NULL);
    run();
    for (int i = 0; i < NT; i++) CHECK(T[i].state == MB_T_DEAD, "task %d did not finish (state %u)", i, T[i].state);
    for (int m = 0; m < 3; m++) CHECK(rm[m].owner == NULL, "mutex %d still owned", m);
    mb_set_slice_us(0);
}

// ============ 20. プロファイル（2026-10-23）============
// 単位時間 10ms。W は 2ms 計算して 3ms 眠るのを 1 周とし、mb_prof_count で数える（10ms に 2 周 = 2 回走り出し、4ms = 40% 走る）。
// S は 10ms ごとに起きるだけ。最後に K が数える役を消して模擬を終える
static void t20_w(void *a) { (void)a; for (;;) { mb_prof_count(); sim_work(2000); mb_sleep_us(3000); } }
static void t20_s(void *a) { (void)a; for (;;) mb_sleep_us(10000); }
static void t20_k(void *a) { (void)a; mb_sleep_us(105000); mb_task_delete(&prof_tcb); mb_task_delete(&T[0]); mb_task_delete(&T[1]); }
// ---- 関所（2026-10-31）: 閉じている間は印のあるタスク（とアイドル）だけ。開けたら元の優先度の順へ戻る ----
static unsigned g_acks, g_bad, g_u_in_gate;
static uint64_t g_h_done, g_u_done, g_w_back;
static void g_hook(void) { g_acks++; }
static void g_h(void *a) { (void)a; for (int i = 0; i < 10; i++) { sim_work(500); if (mb_gate_closed()) g_bad++; invariants(); } g_h_done = sim_now(); tr("H:done"); }
static void g_u(void *a) { (void)a; for (int i = 0; i < 20; i++) { sim_work(250); if (mb_gate_closed()) g_u_in_gate++; invariants(); } g_u_done = sim_now(); tr("U:done"); }
static void g_w(void *a) {                              // 印あり: 閉じている間に「開くまで待つ」を呼び、開いた時刻に戻る
    (void)a; mb_sleep_us(1500); CHECK(mb_gate_closed(), "W should see the gate closed at 1500");
    CHECK(mb_gate_wait(-1) == MB_OK, "gate wait"); g_w_back = sim_now(); CHECK(!mb_gate_closed(), "W woke up while the gate is closed");
    CHECK(mb_gate_wait(-1) == MB_OK, "gate wait while open returns at once");
}
static void g_check(void *a) {                          // 割り込みから見ても、閉じている間に印の無いタスクは選ばれていない（切り替えの直後から）
    (void)a;
    if (mb_gate_closed() && mb_cur && mb_cur->qmi && sim_now() > 1000 + 60) g_bad++;
    if (sim_now() < 6000) sim_at(sim_now() + 37, g_check, NULL);
}
static void g_close(void *a) { (void)a; CHECK(!mb_gate_close_isr(), "close while H (QMI mark) runs must ask for a switch"); }
static void g_open(void *a) { (void)a; mb_gate_open_isr(); }
static void test_gate(void) {
    begin("21. gate (only tasks without the QMI mark run while it is closed)");
    g_acks = g_bad = g_u_in_gate = 0; g_h_done = g_u_done = g_w_back = 0;
    mb_gate_set_hook(g_hook);
    mk(0, "H", g_h, 2); mb_task_set_qmi(&T[0], true); mk(1, "U", g_u, 5); mk(2, "W", g_w, 1);   // H はいつもの印（スタックが PSRAM のつもり）。W は H より高い（開いたらすぐ戻る）
    sim_at(1000, g_close, NULL); sim_at(3000, g_open, NULL); sim_at(1000, g_check, NULL);
    run();
    CHECK(g_bad == 0, "a task with the QMI mark ran while the gate was closed (%u)", g_bad);
    CHECK(g_acks >= 1, "the hook was not called after the switch");
    CHECK(g_h_done >= 7000, "H finished at %u (want >= 7000: it waited 2000 us)", (unsigned)g_h_done);
    CHECK(g_u_in_gate >= 7, "U ran %u slices of 250 us while the gate was closed (want >= 7 of 8)", g_u_in_gate);
    CHECK(g_u_done == 10000, "U finished at %u (want 10000: 2000 us in the gate, the rest after H)", (unsigned)g_u_done);
    CHECK(!mb_gate_closed(), "the gate stays closed");
    CHECK(g_w_back >= 3000 && g_w_back < 3100, "W came back at %u (want just after 3000, when the gate opened)", (unsigned)g_w_back);
    mb_gate_set_hook(NULL);
    printf("  %s  H done at %u us, U at %u us (%u slices in the gate), hook %u\n", g_bad ? "NG" : "OK", (unsigned)g_h_done, (unsigned)g_u_done, g_u_in_gate, g_acks);
}

// ---- 22. 触ったら眠る（2026-10-31）: 印の無いタスクが閉じている間に触る（MemManage のつもりで mb_gate_touched）と、印が付いて開くまで眠り、
// その間ほかのタスクが走る。印は自分から眠ると下ろす。印のあるタスクが走っているときに閉じると、切り替えを頼む（close が false）
static uint64_t t22_a_back, t22_b_in_gate; static int t22_close2;
static void t22_a(void *a) {
    (void)a;
    while (sim_now() < 1100) sim_work(50);
    CHECK(mb_gate_closed(), "the gate should be closed at 1100");
    CHECK(mb_gate_touched(), "touched while running must block");
    t22_a_back = sim_now();
    CHECK(mb_cur->qmi & 1u, "A has the QMI mark after touching");
    while (sim_now() < 4500) sim_work(50);              // 4000 の 2 回目の close は A が走っている間（印あり）
    mb_sleep_us(100);                                   // 自分から眠る: 印を下ろす
    CHECK(!(mb_cur->qmi & 1u), "sleeping clears the QMI mark");
}
static void t22_b(void *a) { (void)a; for (int i = 0; i < 80; i++) { sim_work(100); if (mb_gate_closed()) t22_b_in_gate++; } }
static void t22_close(void *a) { (void)a; (void)mb_gate_close_isr(); }
static void t22_close_b(void *a) { (void)a; t22_close2 = mb_gate_close_isr() ? 1 : 2; }
static void t22_open(void *a) { (void)a; mb_gate_open_isr(); }
static void test_touched(void) {
    begin("22. a task that touches QMI while the gate is closed sleeps until it opens");
    t22_a_back = 0; t22_b_in_gate = 0; t22_close2 = 0;
    mk(0, "A", t22_a, 2); mk(1, "B", t22_b, 5);
    sim_at(1000, t22_close, NULL); sim_at(3000, t22_open, NULL); sim_at(4000, t22_close_b, NULL); sim_at(4200, t22_open, NULL);
    run();
    CHECK(t22_a_back >= 3000 && t22_a_back < 3100, "A came back at %u (want just after 3000)", (unsigned)t22_a_back);
    CHECK(t22_b_in_gate >= 15, "B ran %u slices while A waited (want >= 15)", (unsigned)t22_b_in_gate);
    CHECK(t22_close2 == 2, "close while A (with the mark) runs must ask for a switch (%d)", t22_close2);
    printf("  %s  A back at %u us, B ran %u slices in the gate\n", (t22_a_back >= 3000 && t22_close2 == 2) ? "OK" : "NG", (unsigned)t22_a_back, (unsigned)t22_b_in_gate);
}

// ---- 23. シグナル（2026-10-31）----
static volatile int s_got[8], s_who_ok; static uint64_t s_at[8]; static int s_rc[8];
static void s_handler(int sig) { const int k = sig == MB_SIGUSR1 ? 0 : sig == MB_SIGUSR2 ? 1 : sig == MB_SIGALRM ? 2 : 3; s_got[k]++; s_at[k] = sim_now(); if (mb_cur == &T[0]) s_who_ok++; }
static void s_compute(void *a) { (void)a; mb_signal(MB_SIGUSR1, s_handler); for (int i = 0; i < 40; i++) sim_work(100); s_at[7] = sim_now(); }
static void s_send_usr1(void *a) { mb_kill((mb_task_t *)a, MB_SIGUSR1); }
static void s_send_usr2(void *a) { mb_kill((mb_task_t *)a, MB_SIGUSR2); }
static void s_send_term(void *a) { mb_kill((mb_task_t *)a, MB_SIGTERM); }
static void s_send_stop(void *a) { mb_kill((mb_task_t *)a, MB_SIGSTOP); }
static void s_send_cont(void *a) { mb_kill((mb_task_t *)a, MB_SIGCONT); }
static void s_send_kill(void *a) { mb_kill((mb_task_t *)a, MB_SIGKILL); }
static void s_send_chld(void *a) { mb_kill((mb_task_t *)a, MB_SIGCHLD); }
static void s_sleeper(void *a) { (void)a; mb_signal(MB_SIGUSR2, s_handler); s_rc[0] = mb_sleep_us(10000); s_at[6] = sim_now(); }
static void s_victim(void *a) { (void)a; for (int i = 0; i < 100; i++) sim_work(100); s_at[5] = 99999; }
static mb_mutex_t s_m;
static void s_holder(void *a) { (void)a; mb_mutex_lock(&s_m, MB_FOREVER); for (int i = 0; i < 20; i++) sim_work(100); s_at[4] = sim_now(); mb_mutex_unlock(&s_m); s_at[5] = 88888; }
static mb_mutex_t s_m2;
static uint64_t s_two_mid, s_two_end;
static void s_holder2(void *a) {                        // 2 つ持っている間の SIGSTOP は、両方手放すまで待つ（2026-11-23）
    (void)a;
    mb_mutex_lock(&s_m, MB_FOREVER);
    sim_work(600);
    mb_mutex_lock(&s_m2, MB_FOREVER);
    sim_work(500);                                      // 1050 に SIGSTOP
    mb_mutex_unlock(&s_m2); s_two_mid = sim_now();      // 1100: まだ 1 つ持っているので止まらない
    sim_work(400);
    mb_mutex_unlock(&s_m);                              // 1500: ここで止まる
    sim_work(1000); s_two_end = sim_now();              // CONT（3000）まで走らない
}
static int s_wait_rc;
static uint64_t s_wait_intr, s_wait_got;
static void s_wait_lock(void *a) {                      // ミューテックスを待っている間に SIGSTOP。待ちは MB_ERR_INTR で終わる
    (void)a;
    mb_sleep_us(100);                                   // H に先に取らせる
    for (;;) {
        const int rc = mb_mutex_lock(&s_m, MB_FOREVER);
        if (rc == MB_OK) break;
        s_wait_rc = rc; s_wait_intr = sim_now();
    }
    s_wait_got = sim_now();
    mb_mutex_unlock(&s_m);
}
static void s_stop_then_cont(void *a) { mb_kill((mb_task_t *)a, MB_SIGSTOP); mb_kill((mb_task_t *)a, MB_SIGCONT); }
static void s_masker(void *a) {
    (void)a; mb_signal(MB_SIGUSR1, s_handler);
    mb_sigprocmask(MB_SIG_BLOCK, MB_SIGBIT(MB_SIGUSR1), NULL);
    for (int i = 0; i < 20; i++) sim_work(100);         // 1000 に届くが止めている
    CHECK(s_got[0] == 0 && (mb_sigpending() & MB_SIGBIT(MB_SIGUSR1)), "masked USR1 must stay pending");
    mb_sigprocmask(MB_SIG_UNBLOCK, MB_SIGBIT(MB_SIGUSR1), NULL);
    CHECK(s_got[0] == 1, "unmasking delivers at once");
}
static void s_waiter(void *a) {
    (void)a; int sig = 0;
    s_rc[1] = mb_sigwait(MB_SIGBIT(MB_SIGUSR1) | MB_SIGBIT(MB_SIGUSR2), 5000, &sig); s_rc[2] = sig; s_at[3] = sim_now();
    s_rc[3] = mb_sigwait(MB_SIGBIT(MB_SIGUSR1), 1000, &sig);
}
static void s_stopper(void *a) { (void)a; for (int i = 0; i < 20; i++) sim_work(100); s_at[2] = sim_now(); }
static void s_ign(void *a) { (void)a; s_rc[4] = mb_sleep_us(3000); s_at[1] = sim_now(); }
static void s_self(void *a) {
    (void)a; mb_signal(MB_SIGALRM, s_handler);
    CHECK(mb_kill(mb_cur, MB_SIGALRM) == MB_OK && s_got[2] == 1, "a signal sent to oneself runs before mb_kill returns");
    CHECK(mb_signal(MB_SIGKILL, s_handler) == MB_ERR_PARAM && mb_signal(MB_SIGSTOP, MB_SIG_IGN) == MB_ERR_PARAM, "KILL / STOP cannot be caught or ignored");
    s_rc[5] = mb_pause();                               // KILL で終わる
    s_at[0] = 77777;
}
static void sig_reset(void) { for (int i = 0; i < 8; i++) { s_got[i] = 0; s_at[i] = 0; s_rc[i] = 0; } s_who_ok = 0; }
static void test_signals(void) {
    begin("23a. a signal reaches a task that only computes (handler in its own context)");
    sig_reset(); mk(0, "C", s_compute, 3); sim_at(1000, s_send_usr1, &T[0]); run();
    CHECK(s_got[0] == 1 && s_at[0] == 1000 && s_who_ok == 1, "handler: count %d at %u, in the task %d", s_got[0], (unsigned)s_at[0], s_who_ok);
    CHECK(s_at[7] == 4000, "the task went on after the handler (ended at %u)", (unsigned)s_at[7]);
    begin("23b. a signal ends a sleep with MB_ERR_INTR");
    sig_reset(); mk(0, "S", s_sleeper, 3); sim_at(2000, s_send_usr2, &T[0]); run();
    CHECK(s_rc[0] == MB_ERR_INTR && s_at[6] == 2000 && s_got[1] == 1, "sleep rc %d back at %u handler %d", s_rc[0], (unsigned)s_at[6], s_got[1]);
    begin("23c. SIGTERM ends a task by default; a task holding a mutex ends when it lets go");
    sig_reset(); mb_mutex_init(&s_m, "s");
    mk(0, "V", s_victim, 3); mk(1, "M", s_holder, 4); sim_at(1000, s_send_term, &T[0]); sim_at(1000, s_send_term, &T[1]); run();
    CHECK(T[0].state == MB_T_DEAD && s_at[5] != 99999, "V should have ended at the signal");
    CHECK(T[1].state == MB_T_DEAD && s_at[4] > 1000 && s_at[5] != 88888 && s_m.owner == NULL, "M should end right after it unlocks (unlock at %u)", (unsigned)s_at[4]);
    begin("23d. a masked signal waits; unmasking delivers it");
    sig_reset(); mk(0, "K", s_masker, 3); sim_at(1000, s_send_usr1, &T[0]); run();
    begin("23e. mb_sigwait takes a signal synchronously, and times out");
    sig_reset(); mk(0, "W", s_waiter, 3); sim_at(1500, s_send_usr2, &T[0]); run();
    CHECK(s_rc[1] == MB_OK && s_rc[2] == MB_SIGUSR2 && s_at[3] == 1500 && s_got[1] == 0, "sigwait rc %d sig %d at %u (handler %d)", s_rc[1], s_rc[2], (unsigned)s_at[3], s_got[1]);
    CHECK(s_rc[3] == MB_TIMEOUT, "second sigwait should time out (%d)", s_rc[3]);
    begin("23f. SIGSTOP / SIGCONT");
    sig_reset(); mk(0, "P", s_stopper, 3); sim_at(1000, s_send_stop, &T[0]); sim_at(3000, s_send_cont, &T[0]); run();
    CHECK(s_at[2] == 4000, "stopped 1000..3000, so 2000 us of work ends at 4000 (got %u)", (unsigned)s_at[2]);
    begin("23f2. SIGSTOP on task holding a mutex waits until unlock");
    sig_reset(); mb_mutex_init(&s_m, "s");
    mk(0, "M", s_holder, 3); sim_at(1000, s_send_stop, &T[0]); sim_at(3500, s_send_cont, &T[0]); run();
    CHECK(s_at[4] == 2000 && s_at[5] == 88888 && s_m.owner == NULL, "M stopped only after unlock, resumed on CONT (unlock %u, end %u)", (unsigned)s_at[4], (unsigned)s_at[5]);
    begin("23f3. SIGSTOP waits until every mutex is released");
    sig_reset(); mb_mutex_init(&s_m, "s"); mb_mutex_init(&s_m2, "s2"); s_two_mid = s_two_end = 0;
    mk(0, "M", s_holder2, 3); sim_at(1050, s_send_stop, &T[0]); sim_at(3000, s_send_cont, &T[0]); run();
    CHECK(s_two_mid == 1100 && s_two_end == 4000 && s_m.owner == NULL && s_m2.owner == NULL,
          "stopped only after both unlocks (first unlock at %u, end at %u)", (unsigned)s_two_mid, (unsigned)s_two_end);
    begin("23f4. SIGSTOP reaches a task waiting for a mutex; CONT lets it retry");
    sig_reset(); mb_mutex_init(&s_m, "s"); s_wait_rc = 0; s_wait_intr = s_wait_got = 0;
    mk(0, "H", s_holder, 4); mk(1, "W", s_wait_lock, 3); sim_at(1000, s_send_stop, &T[1]); sim_at(1500, s_send_cont, &T[1]); run();
    CHECK(s_wait_rc == MB_ERR_INTR && s_wait_intr == 1500 && s_wait_got == 2000 && s_m.owner == NULL,
          "the wait ended by SIGSTOP (%d, back at %u after CONT), then got the lock at %u", s_wait_rc, (unsigned)s_wait_intr, (unsigned)s_wait_got);
    begin("23f5. CONT before the STOP is applied discards it");
    sig_reset(); mk(0, "P", s_stopper, 3); sim_at(1000, s_stop_then_cont, &T[0]); run();
    CHECK(s_at[2] == 2000, "a STOP+CONT pair must not delay the task (ended at %u)", (unsigned)s_at[2]);
    begin("23g. an ignored signal (SIGCHLD by default) neither runs nor wakes");
    sig_reset(); mk(0, "I", s_ign, 3); sim_at(1000, s_send_chld, &T[0]); run();
    CHECK(s_rc[4] == MB_OK && s_at[1] == 3000 && !(T[0].sig_pend), "sleep rc %d at %u", s_rc[4], (unsigned)s_at[1]);
    begin("23h. sending to oneself; SIGKILL cannot be caught and ends a sleeping task");
    sig_reset(); mk(0, "Z", s_self, 3); sim_at(2000, s_send_kill, &T[0]); run();
    CHECK(T[0].state == MB_T_DEAD && s_at[0] != 77777, "KILL should end Z");
    printf("  signals: %s\n", fails ? "NG" : "OK");
}

static void test_prof(void) {
    begin("20. profiling: per-period runs, own counts and run time");
    memset(mb_prof, 0, sizeof *mb_prof); last_ksw = 0;
    mk(0, "W", t20_w, 6); mk(1, "S", t20_s, 7); mk(2, "K", t20_k, 2);
    static uint32_t pst[STK / 4];
    CHECK(mb_prof_start(10000, 1, pst, STK) == MB_OK, "prof start");
    CHECK(mb_prof_start(10000, 1, pst, STK) == MB_ERR_STATE, "prof start twice must fail");
    run();
    CHECK(mb_prof->seq >= 9u && mb_prof->seq <= 11u, "periods written %u (want about 10)", (unsigned)mb_prof->seq);
    int cw = -1, cs = -1;
    for (unsigned i = 0; i < mb_prof->ntasks; i++) { if (!strcmp(mb_prof->name[i], "W")) cw = (int)i; if (!strcmp(mb_prof->name[i], "S")) cs = (int)i; }
    CHECK(cw >= 0 && cs >= 0, "columns for W and S");
    if (cw < 0 || cs < 0) return;
    CHECK(mb_prof->prio[cw] == 6u, "W prio %u", mb_prof->prio[cw]);
    for (unsigned k = 2; k + 1u < mb_prof->seq && k < MB_PROF_SLOTS; k++) {   // 始まりと終わりの単位時間は端数なので見ない
        const mb_prof_ent_t *w = &mb_prof->ent[k][cw], *z = &mb_prof->ent[k][cs];
        CHECK(w->count == 2u, "period %u: W counted %u (want 2)", k, w->count);
        CHECK(w->switches == 2u, "period %u: W ran %u times (want 2)", k, w->switches);
        CHECK(w->run_q >= 78u && w->run_q <= 82u, "period %u: W run %u/200 (want 80 = 40%%)", k, w->run_q);
        CHECK(z->switches == 1u && z->run_q == 0u, "period %u: S ran %u times, %u/200", k, z->switches, z->run_q);
        CHECK((w->state & 0x7Fu) == MB_T_SLEEP || (w->state & 0x7Fu) == MB_T_READY, "period %u: W state %u", k, w->state);
        CHECK(mb_prof->kswitch[k] >= 4u, "period %u: kernel switches %u", k, mb_prof->kswitch[k]);
    }
}

int main(void) {
    test_preempt(); test_sleep(); test_slice(); test_slice_preempted(); test_mutex_convoy(); test_mutex_basic(); test_lending(); test_chain(); test_mutex_timeout();
    test_handoff(); test_sem_isr(); test_flags(); test_queue(); test_suspend(); test_deadlock();
    test_limit(); test_limit_slice(); test_limit_yield(); test_limit_lend(); test_limit_nest(); test_prof(); test_gate(); test_touched(); test_signals(); test_random();
    printf("rtos kernel: %d checks, %s\n", checks, fails ? "NG" : "OK");
    return fails ? 1 : 0;
}
