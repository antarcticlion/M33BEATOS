// M33BEATOS のカーネル（2026-10-17、SPEC_m33beatos.md）。機械に依らない部分。移植の層は mb_port.h。
// 決まりごと:
// - カーネルの状態を触るのは mb_port_irq_save() の中だけ。切り替えは mb_need_switch() で頼み、割り込みを戻したとき（PendSV）に起きる
// - 実行できる列は優先度ごとの双方向の輪。いちばん高い優先度は ready_map の最下位のビット（優先度 0 = bit0）
// - 待ちの列は優先度の順。時間切れの列は期限の順。アラームは「いちばん近い期限」にだけ張る（tickless）
#include "m33beatos.h"
#include "mb_port.h"
#include <string.h>

#define MB_NEVER        UINT64_MAX
#define MB_LEND_DEPTH   16u             // 貸し出しをたどる深さの上限（輪になった待ち = デッドロックでも止まるように）
#ifndef MB_IDLE_STACK
#define MB_IDLE_STACK   256u            // アイドルのタスクのスタック（語）。sgnano は 128（SRAM が少ないので）
#endif

mb_task_t *volatile mb_cur_core[MB_NCORES];   // コアごとのいま走っているタスク（mb_cur はマクロで呼んだコアの分）
unsigned mb_core_id(void) { return MB_NCORES > 1 ? mb_port_core() : 0u; }
#if MB_NCORES > 1
__attribute__((weak)) uint32_t mb_port_irq_mask(void) { return 0u; }   // 機械ごとに上書き（M33: PRIMASK。模擬器は協調なので要らない）
__attribute__((weak)) void mb_port_irq_unmask(uint32_t s) { (void)s; }
mb_task_t *mb_current(void) {
    const uint32_t s = mb_port_irq_mask();
    mb_task_t *t = mb_cur_core[mb_port_core()];
    mb_port_irq_unmask(s);
    return t;
}
#define CUR_SET(v) (mb_cur_core[mb_core_id()] = (v))   // カーネルの中（ロックを持って）だけ
#else
#define CUR_SET(v) (mb_cur_core[0] = (v))
#endif
volatile uint32_t mb_kernel_switches;   // 切り替えの回数（通算、プロファイル用。2026-10-23）
static mb_link_t  ready[MB_PRIOS];
static uint32_t   ready_map;
static mb_link_t  timeouts;             // 期限の順
static mb_task_t *all_tasks;
// コアごとの状態（SMP、2026-11-28）。名前は 1 コアのときの変数のまま、マクロで呼んだコアの分を指す
typedef struct {
    uint64_t   c_slice_end;
    mb_task_t *c_slice_task;               // スライスを使っているタスク（2026-12-13）
    uint64_t   c_slice_until;              // その期限（実時間。割り込まれて戻ったら残りを使う）
    uint64_t   c_last_switch_us;
    mb_task_t *c_pre_top;
    bool       c_yielding;
} mb_core_t;
static mb_core_t core_st[MB_NCORES] = { [0 ... MB_NCORES - 1] = { .c_slice_end = MB_NEVER, .c_slice_until = MB_NEVER } };
#define CORE_ST        (core_st[mb_core_id()])
#define slice_end      (CORE_ST.c_slice_end)
#define slice_task     (CORE_ST.c_slice_task)
#define slice_until    (CORE_ST.c_slice_until)
#define last_switch_us (CORE_ST.c_last_switch_us)
#define pre_top        (CORE_ST.c_pre_top)
#define yielding       (CORE_ST.c_yielding)
static uint32_t   slice_default;
static bool       started;
static volatile bool gate_closed;        // 関所が閉じている（QMI の印の無いタスクだけを選ぶ）
static void      (*gate_hook)(void);
static mb_waitq_t gate_q;                 // 関所が開くのを待つタスク
static mb_task_t  idle_tasks[MB_NCORES];  // アイドルのタスクはコアごと（そのコアに固定）
static uint32_t   idle_stack[MB_NCORES][MB_IDLE_STACK] __attribute__((aligned(8)));
#define idle_task (idle_tasks[mb_core_id()])
static uint32_t   started_mask;           // SMP: カーネルに参加して走り出したコア

// ---- 輪 ----
static inline void link_init(mb_link_t *l) { l->prev = l->next = l; }
static inline bool link_empty(const mb_link_t *h) { return h->next == h; }
static inline bool link_linked(const mb_link_t *l) { return l->next != NULL && l->next != l; }
static inline void link_insert_before(mb_link_t *pos, mb_link_t *l) {
    l->next = pos; l->prev = pos->prev; pos->prev->next = l; pos->prev = l;
}
static inline void link_remove(mb_link_t *l) {
    l->prev->next = l->next; l->next->prev = l->prev; l->next = l->prev = l;
}
#define TASK_OF(l, member) ((mb_task_t *)(void *)((char *)(l) - offsetof(mb_task_t, member)))

static void need_switch(void) { if (started) mb_port_pend_switch(); }
static void rearm(void);

// ---- 実行できる列 ----
static void ready_add(mb_task_t *t) {                   // 末尾へ
    link_insert_before(&ready[t->prio], &t->link);
    ready_map |= 1u << t->prio;
}
static void ready_del(mb_task_t *t) {
    link_remove(&t->link);
    if (link_empty(&ready[t->prio])) ready_map &= ~(1u << t->prio);
}
__attribute__((unused)) static unsigned top_prio(void) { return ready_map ? (unsigned)__builtin_ctz(ready_map) : MB_PRIOS; }
// t が走っている間に、プリエンプションを許可する優先度上限（いまの優先度と上限の値の小さい方）。これより値の小さいタスクだけがプリエンプションする
static unsigned run_limit(const mb_task_t *t) { return t->preempt_limit < t->prio ? t->preempt_limit : t->prio; }
static bool limited(const mb_task_t *t) { return t->preempt_limit < t->prio; }
static bool is_idle(const mb_task_t *t) { return t >= &idle_tasks[0] && t < &idle_tasks[MB_NCORES]; }

// ---- SMP（2026-11-28、docs/SMP.md）----
// コア c が t を選べるか: affinity に c があり、ほかのコアで走って（切り替え中も含む）いない
static bool eligible(const mb_task_t *t, unsigned c) { return ((t->affinity >> c) & 1u) && (t->on_core < 0 || t->on_core == (int8_t)c); }
// コア c が選べるいちばん高いタスク（関所が閉じていれば QMI の印の無いもの）。*pp に優先度
static mb_task_t *first_eligible(unsigned c, unsigned *pp, bool no_qmi) {
    for (uint32_t m = ready_map; m; m &= m - 1u) {
        const unsigned q = (unsigned)__builtin_ctz(m);
        for (mb_link_t *l = ready[q].next; l != &ready[q]; l = l->next) {
            mb_task_t *t = TASK_OF(l, link);
            if (eligible(t, c) && (!no_qmi || !t->qmi)) { if (pp) *pp = q; return t; }
        }
    }
    return NULL;
}
// コア c から見た、いちばん高い実行できる優先度（ほかのコアで走っているタスクは数えない）
static unsigned top_for(unsigned c) { unsigned p = MB_PRIOS; (void)first_eligible(c, &p, false); return p; }
// t と同じ優先度に、コア c が選べるほかのタスクがいるか（タイムスライス・譲るの判断）
static bool others_for(const mb_task_t *t, unsigned c) {
    for (mb_link_t *l = ready[t->prio].next; l != &ready[t->prio]; l = l->next) { const mb_task_t *o = TASK_OF(l, link); if (o != t && eligible(o, c)) return true; }
    return false;
}
// コア k に選び直しを頼む（自分のコアなら PendSV、ほかのコアなら IPI）
static void kick(unsigned k) {
    if (!started) return;
    if (k == mb_core_id()) mb_port_pend_switch(); else mb_port_ipi(k);
}
static void place(mb_task_t *t);
// t の状態が変わった: 走っているコアに選び直させるか、走れるコアを探す
static void resched(mb_task_t *t) {
    if (!started_mask) return;
    if (t->on_core >= 0) kick((unsigned)t->on_core);
    else if (t->state == MB_T_READY && !t->suspended) place(t);
}
static void pre_remove(mb_task_t *t) {                  // SMP: 鎖はコアごと。どのコアの鎖にいても外す
    if (!t->preempted) return;
    for (unsigned k = 0; k < MB_NCORES; k++)
        for (mb_task_t **pp = &core_st[k].c_pre_top; *pp; pp = &(*pp)->pre_next) if (*pp == t) { *pp = t->pre_next; goto done; }
done:
    t->pre_next = NULL; t->preempted = 0;
}

// t を実行できる状態に（待ちの列・時間切れの列からは呼び手が外してある）。いま走っているタスクより高ければ切り替えを頼む
static void make_ready(mb_task_t *t) {
    t->state = MB_T_READY;
    if (t->suspended) return;                           // 止められている: 列には入れない（再開で入る。持っているミューテックスは mb_task_suspend が断るので、ここへは来ない）
    ready_add(t);
    if (!started_mask) { need_switch(); return; }
    place(t);
}

// t が走れるようになった（実行できる列にいて、どのコアでも走っていない）。走れるコアのうち、いま走っているタスクの
// プリエンプションを許可する優先度上限より t が高いコアを選び（走っているタスクがいちばん低いコア、同じなら自分のコア）、選び直しを頼む。
// どこも当てはまらず、同じ優先度のタスクが走っているコアがあれば、そのコアのスライスを始める
static void place(mb_task_t *t) {
    const unsigned self = mb_core_id();
    int best = -1;
    unsigned best_key = 0;
    for (unsigned k = 0; k < MB_NCORES; k++) {
        if (!((started_mask >> k) & 1u) || !((t->affinity >> k) & 1u)) continue;
        if (gate_closed && t->qmi) continue;
        const mb_task_t *c = mb_cur_core[k];
        unsigned key;
        if (!c || c->state != MB_T_READY || c->suspended) key = MB_PRIOS + 2u;   // そのコアは選び直す途中
        else if (t->prio < run_limit(c)) key = run_limit(c);
        else continue;
        key = key * 2u + (k == self);
        if (best < 0 || key > best_key) { best = (int)k; best_key = key; }
    }
    if (best >= 0) { kick((unsigned)best); return; }
    for (unsigned k = 0; k < MB_NCORES; k++) {           // 同じ優先度が並んだ: スライスを始める
        if (!((started_mask >> k) & 1u) || !((t->affinity >> k) & 1u)) continue;
        const mb_task_t *c = mb_cur_core[k];
        if (!c || t->prio != c->prio || limited(c) || core_st[k].c_slice_end != MB_NEVER) continue;
        const uint32_t sl = c->slice_us ? c->slice_us : slice_default;
        if (!sl) continue;
        if (k == self) { slice_end = mb_port_now_us() + sl; rearm(); }
        else kick(k);                                   // そのコアの pick がスライスを始める
    }
}

// ---- 時間切れの列 ----
static void rearm(void) {
    uint64_t at = slice_end;
    if (!link_empty(&timeouts)) { const uint64_t w = TASK_OF(timeouts.next, tlink)->wake_at; if (w < at) at = w; }
    if (at == MB_NEVER) mb_port_alarm_cancel(); else mb_port_alarm_set(at);
}
static void timeout_add(mb_task_t *t, uint64_t at) {
    t->wake_at = at;
    mb_link_t *p = timeouts.next;
    while (p != &timeouts && TASK_OF(p, tlink)->wake_at <= at) p = p->next;   // 同じ期限は先に入れたものが先
    link_insert_before(p, &t->tlink);
    if (timeouts.next == &t->tlink) rearm();            // いちばん近い期限が変わった
}
static void timeout_del(mb_task_t *t) {
    if (!link_linked(&t->tlink)) return;
    const bool first = timeouts.next == &t->tlink;
    link_remove(&t->tlink);
    if (first) rearm();
}

// ---- 待ちの列（優先度の順）----
static void waitq_add(mb_waitq_t *q, mb_task_t *t) {
    mb_link_t *p = q->head.next;
    while (p != &q->head && TASK_OF(p, link)->prio <= t->prio) p = p->next;
    link_insert_before(p, &t->link);
    t->waitq = q;
}
static void waitq_del(mb_task_t *t) { link_remove(&t->link); t->waitq = NULL; }
static mb_task_t *waitq_top(mb_waitq_t *q) { return link_empty(&q->head) ? NULL : TASK_OF(q->head.next, link); }

// いま走っているタスクを待たせる（q に並べる。timeout_us < 0 はいつまでも）。戻ったあと、割り込みを戻すと切り替わる
static void block_cur(mb_waitq_t *q, int64_t timeout_us, uint8_t state) {
    mb_task_t *t = mb_cur;
    t->qmi &= (uint8_t)~1u;                             // 自分から待つ: 「QMI に触った」を下ろす（次に関所が閉じたとき、また走らせてみる。2026-10-31）
    ready_del(t);
    t->state = state;
    t->wait_rc = MB_TIMEOUT;
    if (q) waitq_add(q, t);
    if (timeout_us >= 0) timeout_add(t, mb_port_now_us() + (uint64_t)timeout_us);
    need_switch();
}

// 待っているタスクを起こす（待ちの列・時間切れの列から外して、rc を渡す）
static void wake(mb_task_t *t, int32_t rc) {
    if (t->waitq) waitq_del(t);
    timeout_del(t);
    t->wait_rc = rc;
    make_ready(t);
}

// ---- 優先度の貸し出し ----
static void set_prio(mb_task_t *t, unsigned p, unsigned depth);
// 持ち主のいまの優先度 = 決めた優先度と、持っているミューテックスで待っているいちばん高いタスクの優先度の高い方
static void recompute(mb_task_t *t, unsigned depth) {
    unsigned p = t->base_prio;
    for (mb_mutex_t *m = t->owned; m; m = m->next_owned) {
        const mb_task_t *w = waitq_top(&m->q);
        if (w && w->prio < p) p = w->prio;
    }
    set_prio(t, p, depth);
}
static void set_prio(mb_task_t *t, unsigned p, unsigned depth) {
    if (t->prio == p) return;
    const unsigned old = t->prio;
    if (t->state == MB_T_READY && !t->suspended) {      // 実行できる列: 新しい優先度の列の末尾へ
        ready_del(t);
        t->prio = (uint8_t)p;
        ready_add(t);
        if (t->on_core >= 0) { if (p > old && top_for((unsigned)t->on_core) < p) kick((unsigned)t->on_core); }   // 走っているタスクが下がり、もっと高いのがいる
        else place(t);
    } else {
        t->prio = (uint8_t)p;
        if (t->waitq) {                                 // 待ちの列の中の位置を直す
            mb_waitq_t *q = t->waitq;
            waitq_del(t);
            waitq_add(q, t);
        }
    }
    if (t->want && t->want->owner && depth < MB_LEND_DEPTH) recompute(t->want->owner, depth + 1);   // 待っている先の持ち主へ順に
}

// 待つ間の一息（SMP。機械ごとに上書き。ホストの模擬器はここでほかのコアを進める）
__attribute__((weak)) void mb_port_relax(void) { __asm volatile ("" ::: "memory"); }

static void sig_check(mb_task_t *t);
static uint32_t sig_ready(const mb_task_t *t);

// ---- 切り替え（PendSV から、割り込みを止めて）----
static mb_task_t *kernel_pick_locked(void);
mb_task_t *mb_kernel_pick(void) {
    const uint32_t s = mb_port_irq_save();              // カーネルロック（PendSV は BASEPRI を上げて呼ぶ。SMP ではスピンロックもここで取る）
    mb_task_t *t = kernel_pick_locked();
    mb_port_irq_restore(s);
    return t;
}
static void after_pick(mb_task_t *prev, mb_task_t *next, unsigned c) {
    next->on_core = (int8_t)c;
    // 前のタスクが走れるままなら、ほかのコアが拾うべきか見る（保存はもう終わっている: PendSV は積んでから pick を呼ぶ）
    if (prev && prev != next && MB_NCORES > 1 && prev->state == MB_T_READY && !prev->suspended && prev->on_core < 0) place(prev);
    // 取りこぼしの見直し: 置き場所を決めた（place）あとで、起こしたコアが別のタスクを選ぶことがある。ほかのコアに、いまのタスクの
    // プリエンプションを許可する優先度上限より高い走れるタスクが残っていれば、そのコアに選び直しを頼む
    for (unsigned k = 0; k < MB_NCORES; k++) {
        if (k == c || !((started_mask >> k) & 1u)) continue;
        const mb_task_t *o = mb_cur_core[k];
        if (o && o->state == MB_T_READY && !o->suspended && top_for(k) < run_limit(o)) kick(k);
    }
}
static bool gate_all_safe(void) {
    for (unsigned k = 0; k < MB_NCORES; k++) { const mb_task_t *t = mb_cur_core[k]; if (((started_mask >> k) & 1u) && t && t->qmi) return false; }
    return true;
}
static mb_task_t *kernel_pick_locked(void) {
    const uint64_t now = mb_port_now_us();
    const unsigned c = mb_core_id();
    mb_task_t *prev = mb_cur;
    if (prev) { prev->run_us += now - last_switch_us; prev->on_core = -1; }   // ここから、ほかのコアも prev を選べる
    last_switch_us = now;
    if (gate_closed) {                                  // 関所: 印のあるタスクを優先度の順に（プリエンプションの上限の鎖は見ない。開いたら元へ戻る）
        mb_task_t *g = first_eligible(c, NULL, true);
        if (!g) g = &idle_task;                         // アイドルは印が付かない（SRAM だけ。実行できる列にいなくても走らせてよい）
        yielding = false;
        if (g != prev) { g->switches++; mb_kernel_switches++; }
        CUR_SET(g);
        slice_end = MB_NEVER; rearm();                  // 閉じている間はスライスを回さない（短い。開くときに切り替えを頼む）
        after_pick(prev, g, c);
        sig_check(g);
        if (gate_hook && gate_all_safe()) gate_hook();  // SMP: 両コアとも印の無いタスクになったときだけ知らせる
        return g;
    }
    unsigned p = MB_PRIOS;
    mb_task_t *next = first_eligible(c, &p, false);     // 同じ優先度の中は列の先頭（スライスが切れて末尾へ回したら、先頭は別のタスク）
    if (!next) mb_port_panic("m33beatos: no task to run (the idle task is gone)");
    // いま走っていたタスクがまだ実行できて、プリエンプションを許可する優先度上限より高いタスクがいなければ、そのまま続ける
    // （上限を置いていないときは p == prev->prio で先頭が prev なので同じ）
    if (prev && prev->state == MB_T_READY && !prev->suspended && !yielding && limited(prev) && eligible(prev, c)) {
        if (p >= run_limit(prev)) next = prev;
        else if (!prev->preempted) { prev->preempted = 1; prev->pre_next = pre_top; pre_top = prev; }   // 上限より高いタスクにプリエンプションされた
    }
    yielding = false;
    if (next != prev) {
        // 上限を置いたままプリエンプションされたタスクは、その上限より高いタスクが居なくなったら、上限が待たせていたタスクより先に戻る
        while (pre_top && (pre_top->state != MB_T_READY || pre_top->suspended || !limited(pre_top) || !eligible(pre_top, c))) pre_remove(pre_top);   // もう当てはまらない
        if (pre_top && p >= run_limit(pre_top)) next = pre_top;
        pre_remove(next);                               // 鎖から戻った・列の先頭として選ばれた（どちらでも、走れば鎖から外す）
    }
    if (next != prev) { next->switches++; mb_kernel_switches++; }
    CUR_SET(next);
    // スライスの持ち主が自分から止まった（待ち・眠り・終わり）:
    // 次は新しいスライス
    if (prev && slice_task == prev && prev != next &&
        (prev->state != MB_T_READY || prev->suspended))
        slice_task = NULL;
    // タイムスライス: 同じ優先度にほかのタスクがいるときだけ（プリエンプションを許可する優先度上限を置いている間は回さない）
    const uint32_t sl = (next->slice_us ? next->slice_us : slice_default) * !limited(next);
    const bool others = others_for(next, c);
    uint64_t want = (sl && others) ? now + sl : MB_NEVER;
    // 割り込まれて戻った: 残りのスライスを使う（期限が過ぎていればすぐ回る）
    if (want != MB_NEVER && next == slice_task && slice_until != MB_NEVER)
        want = slice_until;
    if (want != MB_NEVER) {
        slice_task = next;
        slice_until = want;
    } else if (slice_task == next) {
        slice_task = NULL;
    }
    if (next != prev || want == MB_NEVER || slice_end == MB_NEVER) { slice_end = want; rearm(); }
    after_pick(prev, next, c);
    sig_check(next);
    return next;
}

// ---- アラーム（割り込み）----
void mb_kernel_alarm(void) {
    const uint32_t s = mb_port_irq_save();
    const uint64_t now = mb_port_now_us();
    while (!link_empty(&timeouts)) {
        mb_task_t *t = TASK_OF(timeouts.next, tlink);
        if (t->wake_at > now) break;
        link_remove(&t->tlink);
        mb_mutex_t *m = t->want;
        if (t->waitq) waitq_del(t);
        t->want = NULL;
        t->wait_rc = MB_TIMEOUT;
        make_ready(t);
        if (m && m->owner) recompute(m->owner, 0);      // 待つのをやめたので、持ち主に貸していた分を戻す
    }
    if (slice_end <= now) {                             // スライスが切れた: いまのタスクを同じ優先度の列の末尾へ
        slice_end = MB_NEVER;
        mb_task_t *c = mb_cur;
        if (c && c->state == MB_T_READY && !c->suspended && others_for(c, mb_core_id())) {
            link_remove(&c->link);
            link_insert_before(&ready[c->prio], &c->link);
            need_switch();
        }
        if (slice_task == c)
            slice_task = NULL;                          // 使い切った: 次に選ばれたら新しいスライス
    }
    rearm();
    mb_port_irq_restore(s);
}

// ---- 起動 ----
static void idle_entry(void *arg) { (void)arg; for (;;) mb_port_idle(); }
__attribute__((weak)) bool mb_port_stack_qmi(const void *stack) { (void)stack; return false; }   // 機械ごとに上書き（RP2350: mb_port_rp2350.c）

// ---- 関所（2026-10-31、m33beatos.h）----
void mb_task_set_qmi(mb_task_t *t, bool always) { if (t) t->qmi = always ? (uint8_t)(t->qmi | 2u) : (uint8_t)(t->qmi & ~2u); }
void mb_gate_clear_qmi_self(void) { if (mb_cur) mb_cur->qmi &= (uint8_t)~1u; }
// MemManage から（いまのタスクが関所の閉じている間に QMI に触った）。割り込み・カーネルの排他の途中でなく、タスクに印のいつもが無ければ、
// 印を付けて関所が開くまで眠らせる（戻ると PendSV が切り替える。触った命令は、開いてから最初に走ったときにやり直す）
bool mb_gate_touched(void) {
    mb_task_t *t = mb_cur;
    if (!started || !t || is_idle(t) || !gate_closed || t->state != MB_T_READY || t->suspended) return false;
    const uint32_t s = mb_port_irq_save();
    block_cur(&gate_q, 5000, MB_T_BLOCKED);             // 念のため 5ms で起きる（開く知らせを落としても止まらない）
    t->qmi |= 1u;
    mb_port_irq_restore(s);
    return true;
}
bool mb_gate_closed(void) { return gate_closed; }
void mb_gate_set_hook(void (*hook)(void)) { gate_hook = hook; }
bool mb_gate_close_isr(void) {
    const uint32_t s = mb_port_irq_save();
    gate_closed = true;
    bool ok = true;                                     // SMP: QMI は両コアで共有。印のあるタスクが走っているコアに選び直しを頼む
    for (unsigned k = 0; k < MB_NCORES; k++) {
        const mb_task_t *t = mb_cur_core[k];
        if (((started_mask >> k) & 1u) && t && t->qmi) { ok = false; kick(k); }
    }
    mb_port_irq_restore(s);
    return ok;
}
void mb_gate_open_isr(void) {
    const uint32_t s = mb_port_irq_save();
    if (gate_closed) {
        gate_closed = false;
        while (!link_empty(&gate_q.head)) wake(waitq_top(&gate_q), MB_OK);
        for (unsigned k = 0; k < MB_NCORES; k++) if ((started_mask >> k) & 1u) kick(k);   // 待たせていたタスクへ戻す（選び直す）
    }
    mb_port_irq_restore(s);
}
int mb_gate_wait(int64_t timeout_us) {
    if (mb_port_in_isr() || mb_port_irqs_masked()) return MB_ERR_ISR;
    const uint32_t s = mb_port_irq_save();
    if (!gate_closed) { mb_port_irq_restore(s); return MB_OK; }
    block_cur(&gate_q, timeout_us, MB_T_BLOCKED);
    mb_port_irq_restore(s);
    return mb_cur->wait_rc;
}

void mb_init(void) {
    for (unsigned i = 0; i < MB_PRIOS; i++) link_init(&ready[i]);
    ready_map = 0;
    link_init(&timeouts);
    all_tasks = NULL; started = false; started_mask = 0; slice_default = 0;
    for (unsigned k = 0; k < MB_NCORES; k++) {
        mb_cur_core[k] = NULL;
        core_st[k] = (mb_core_t){ .c_slice_end = MB_NEVER, .c_slice_until = MB_NEVER };
    }
    for (unsigned k = 0; k < MB_NCORES; k++) {          // アイドルのタスクはコアごと、そのコアに固定
        mb_task_create(&idle_tasks[k], "idle", idle_entry, NULL, idle_stack[k], sizeof idle_stack[k], MB_PRIO_IDLE);
        idle_tasks[k].qmi = 0u;
        idle_tasks[k].affinity = (uint8_t)(1u << k);
    }
    gate_closed = false; gate_hook = NULL; link_init(&gate_q.head);
}

void mb_start(void) {
    const uint32_t s = mb_port_irq_save();
    started = true;
    started_mask |= 1u << mb_core_id();
    CUR_SET(NULL);
    mb_task_t *first = mb_kernel_pick();
    last_switch_us = mb_port_now_us();
    mb_port_irq_restore(s);
    mb_port_start(first);
}

// ---- タスク ----
int mb_task_create(mb_task_t *t, const char *name, void (*entry)(void *), void *arg, void *stack, uint32_t stack_size, unsigned prio) {
    if (!t || !entry || !stack || stack_size < 256u || prio >= MB_PRIOS) return MB_ERR_PARAM;
    if (prio == MB_PRIO_IDLE && !is_idle(t)) return MB_ERR_PARAM;   // いちばん下はアイドル専用
    // TCB は SRAM に（2026-11-13）: TCB は RTOS の列につながり、表示の取得の間は PSRAM に触れないタスク（USB など）も列をたどる。
    // PSRAM の TCB を読むと MPU に止められ、カーネルの中なので HardFault になった（音楽の口の TCB が PSRAM にあった）
    if (mb_port_stack_qmi(t)) return MB_ERR_PARAM;
    {                                                   // 生きているタスクの置き場は使い回さない（列に入ったまま初期化すると壊れる）
        const uint32_t s0 = mb_port_irq_save();
        for (mb_task_t *o = all_tasks; o; o = o->all_next) if (o == t) { mb_port_irq_restore(s0); return MB_ERR_STATE; }
        mb_port_irq_restore(s0);
    }
    memset(t, 0, sizeof *t);
    t->name = name; t->entry = entry; t->arg = arg;
    t->stack = stack; t->stack_size = stack_size & ~7u;
    t->base_prio = t->prio = (uint8_t)prio;
    t->preempt_limit = MB_PREEMPT_LIMIT_NONE;
    t->affinity = (uint8_t)MB_CORE_ANY;
    t->on_core = -1;
    if (mb_port_stack_qmi(stack)) t->qmi = 2u;           // スタックが PSRAM: 切り替えで積むだけで触るので、いつもの印（2026-10-31）
    link_init(&t->link); link_init(&t->tlink);
    mb_port_task_init(t);
    const uint32_t s = mb_port_irq_save();
    t->all_next = all_tasks; all_tasks = t;
    make_ready(t);
    mb_port_irq_restore(s);
    return MB_OK;
}

void vmem_move_clear_task(const mb_task_t *t) __attribute__((weak));
static void detach(mb_task_t *t) {                      // どの列からも外す
    if (vmem_move_clear_task) vmem_move_clear_task(t);  // SRAM コンパクションの登録を外す（2026-11-03）
    pre_remove(t);
    if (t->state == MB_T_READY && !t->suspended) ready_del(t);
    if (t->waitq) waitq_del(t);
    timeout_del(t);
    mb_mutex_t *m = t->want;
    t->want = NULL;
    if (m && m->owner) recompute(m->owner, 0);
    for (mb_task_t **pp = &all_tasks; *pp; pp = &(*pp)->all_next) if (*pp == t) { *pp = t->all_next; break; }
    t->state = MB_T_DEAD;
    for (unsigned k = 0; k < MB_NCORES; k++)
        if (core_st[k].c_slice_task == t)
            core_st[k].c_slice_task = NULL;             // TCB が使い回されても古いスライスを引き継がない
}

void mb_task_exit(void) {
    const uint32_t s = mb_port_irq_save();
    mb_task_t *t = mb_cur;
    if (t->owned) mb_port_panic("m33beatos: a task ended holding a mutex");
    detach(t);
    need_switch();
    mb_port_irq_restore(s);                             // 切り替わって戻らない
    mb_port_panic("m33beatos: a dead task ran");
}

// ほかのコアで走っている t が降りるまで待つ（SMP。降りたあとなら t の置き場・スタックを返してよい）
static void wait_off_other_core(const mb_task_t *t) {
    const int8_t self = (int8_t)mb_core_id();
    while (t->on_core >= 0 && t->on_core != self) mb_port_relax();
}

int mb_task_delete(mb_task_t *t) {
    if (!t || is_idle(t)) return MB_ERR_PARAM;
    if (t == mb_cur) { mb_task_exit(); }
    const uint32_t s = mb_port_irq_save();
    if (t->state == MB_T_DEAD) { mb_port_irq_restore(s); return MB_ERR_STATE; }
    if (t->owned) { mb_port_irq_restore(s); return MB_ERR_STATE; }
    detach(t);
    if (t->on_core >= 0) kick((unsigned)t->on_core);   // ほかのコアで走っている: 追い出す
    mb_port_irq_restore(s);
    wait_off_other_core(t);
    return MB_OK;
}

int mb_task_suspend(mb_task_t *t) {
    if (!t) t = mb_cur;
    if (is_idle(t)) return MB_ERR_PARAM;
    const uint32_t s = mb_port_irq_save();
    if (t->state == MB_T_DEAD || t->suspended) { mb_port_irq_restore(s); return MB_ERR_STATE; }
    if (t->owned || t->want) { mb_port_irq_restore(s); return MB_ERR_STATE; }   // ミューテックスを持っている・待っている間は止められない（デッドロック防止）
    if (t->state == MB_T_READY) ready_del(t);
    t->suspended = 1;
    if (t->on_core >= 0) kick((unsigned)t->on_core);   // 走っている（自分か、ほかのコア）: 降ろす
    mb_port_irq_restore(s);
    if (t != mb_cur) wait_off_other_core(t);
    return MB_OK;
}

int mb_task_resume(mb_task_t *t) {
    if (!t) return MB_ERR_PARAM;
    const uint32_t s = mb_port_irq_save();
    if (!t->suspended) { mb_port_irq_restore(s); return MB_ERR_STATE; }
    t->suspended = 0;
    if (t->state == MB_T_READY) { ready_add(t); place(t); }
    mb_port_irq_restore(s);
    return MB_OK;
}

int mb_task_set_prio(mb_task_t *t, unsigned prio) {
    if (!t) t = mb_cur;
    if (prio >= MB_PRIO_IDLE || is_idle(t)) return MB_ERR_PARAM;
    const uint32_t s = mb_port_irq_save();
    t->base_prio = (uint8_t)prio;
    if (t->preempt_limit != MB_PREEMPT_LIMIT_NONE && t->preempt_limit > prio) t->preempt_limit = (uint8_t)prio;   // 上限は決めた優先度を越えない
    recompute(t, 0);
    mb_port_irq_restore(s);
    return MB_OK;
}

int mb_task_set_preempt_limit(mb_task_t *t, unsigned limit, unsigned *old) {
    if (!t) t = mb_cur;
    if (!t || is_idle(t)) return MB_ERR_PARAM;
    if (limit != MB_PREEMPT_LIMIT_NONE && limit > t->base_prio) return MB_ERR_PARAM;
    const uint32_t s = mb_port_irq_save();
    if (t->state == MB_T_DEAD) { mb_port_irq_restore(s); return MB_ERR_STATE; }
    if (old) *old = t->preempt_limit;
    t->preempt_limit = (uint8_t)limit;
    if (t != mb_cur && t->on_core >= 0) kick((unsigned)t->on_core);   // SMP: ほかのコアで走っている: そのコアで選び直す
    if (t == mb_cur) {
        if (top_for(mb_core_id()) < run_limit(t)) need_switch();   // 緩めた: 待たされていたタスクがプリエンプションする
        if (limited(t) && slice_end != MB_NEVER) { slice_end = MB_NEVER; rearm(); }   // 置いた: スライスを止める
        else if (!limited(t)) need_switch();            // 外した: 同じ優先度がいればスライスを始め直す（pick で）
    }
    mb_port_irq_restore(s);
    return MB_OK;
}

mb_task_t *mb_self(void) { return mb_cur; }

int mb_task_set_affinity(mb_task_t *t, uint32_t mask) {
    if (!t) t = mb_cur;
    mask &= MB_CORE_ANY;
    if (!t || !mask || is_idle(t)) return MB_ERR_PARAM;
    const uint32_t s = mb_port_irq_save();
    if (t->state == MB_T_DEAD) { mb_port_irq_restore(s); return MB_ERR_STATE; }
    t->affinity = (uint8_t)mask;
    if (t->on_core >= 0 && !((mask >> t->on_core) & 1u)) kick((unsigned)t->on_core);   // 走っているコアが外れた: 追い出す
    else resched(t);
    mb_port_irq_restore(s);
    return MB_OK;
}
uint32_t mb_task_get_affinity(const mb_task_t *t) { if (!t) t = mb_cur; return t ? t->affinity : 0u; }

// SMP: もう一方のコアを参加させる（そのコアから、mb_start のあとで）。戻らない
void mb_start_secondary(void) {
    const uint32_t s = mb_port_irq_save();
    started_mask |= 1u << mb_core_id();
    CUR_SET(NULL);
    mb_task_t *first = kernel_pick_locked();
    last_switch_us = mb_port_now_us();
    mb_port_irq_restore(s);
    mb_port_start(first);
}

// いまのタスクのスタックの下限を替える（前の値を返す）。タスクがスタックを自分で別の所へ移すとき（sgnano の Ruby は PSRAM のスタックで走る）に、
// 移す前に下げ、戻ったあとで戻す。切り替えのたびに PendSV が置き場の値を PSPLIM に入れるので、PSPLIM だけ替えると戻ってきたときに誤る
uint32_t mb_task_set_stack_limit(uint32_t limit) {
    const uint32_t s = mb_port_irq_save();
    const uint32_t old = mb_cur->splim;
    mb_cur->splim = limit;
    mb_port_set_stack_limit(limit);
    mb_port_irq_restore(s);
    return old;
}
mb_task_t *mb_task_first(void) { return all_tasks; }
uint64_t  mb_now_us(void) { return mb_port_now_us(); }
void      mb_set_slice_us(uint32_t us) { slice_default = us; }
void      mb_task_set_slice_us(mb_task_t *t, uint32_t us) {
    const uint32_t s = mb_port_irq_save();
    t->slice_us = us;
    // いま同じ優先度に並んでいて、スライスが回っていなければ始める
    if (started_mask && (t == mb_cur || t->state == MB_T_READY)) {
        if (t->on_core >= 0) kick((unsigned)t->on_core);
        else need_switch();
    }
    mb_port_irq_restore(s);
}
uint32_t  mb_lock(void) { return mb_port_irq_save(); }
void      mb_unlock(uint32_t s) { mb_port_irq_restore(s); }

void mb_yield(void) {
    const uint32_t s = mb_port_irq_save();
    mb_task_t *t = mb_cur;
    if (others_for(t, mb_core_id())) {                  // 同じ優先度に（このコアで走れる）ほかがいれば、末尾へ回る
        link_remove(&t->link);
        link_insert_before(&ready[t->prio], &t->link);
        if (slice_task == t)
            slice_task = NULL;                          // 譲った: 次に選ばれたら新しいスライス
        yielding = true;
        need_switch();
    } else if (limited(t) && top_for(mb_core_id()) < t->prio) {   // プリエンプションを許可する優先度上限で待たせていた、より高いタスクへ譲る
        yielding = true;
        need_switch();
    }
    mb_port_irq_restore(s);
}

// 眠れないとき（2026-10-23）: 割り込みの中か、割り込みが止まっている（PRIMASK）。止まっていると切り替えの PendSV が走れず、
// 「眠った」として列に入れたタスクがそのまま走り続け、次に眠るとき同じタスクをもう一度列に入れて列が壊れた（実機: 起きる時刻を
// 過ぎても起こされない）。どちらも眠らずに MB_ERR_ISR を返す
static inline bool cant_block(void) { return mb_port_in_isr() || mb_port_irqs_masked(); }

int mb_sleep_us(int64_t us) {
    if (cant_block()) return MB_ERR_ISR;
    if (us <= 0) { mb_yield(); return MB_OK; }
    const uint32_t s = mb_port_irq_save();
    block_cur(NULL, us, MB_T_SLEEP);
    mb_port_irq_restore(s);
    return mb_cur->wait_rc == MB_ERR_INTR ? MB_ERR_INTR : MB_OK;   // シグナルで起きたら MB_ERR_INTR（2026-10-31）
}
// シグナルが来るまで眠る（POSIX の pause。2026-10-31）。いつも MB_ERR_INTR（来なければ戻らない）
int mb_pause(void) {
    if (cant_block()) return MB_ERR_ISR;
    const uint32_t s = mb_port_irq_save();
    block_cur(NULL, -1, MB_T_SLEEP);
    mb_port_irq_restore(s);
    return MB_ERR_INTR;
}

int mb_sleep_until(uint64_t at_us) {
    const uint64_t now = mb_port_now_us();
    return mb_sleep_us(at_us > now ? (int64_t)(at_us - now) : 0);
}

// ---- ミューテックス ----
void mb_mutex_init(mb_mutex_t *m, const char *name) {
    memset(m, 0, sizeof *m);
    link_init(&m->q.head);
    m->name = name;
}
static void own_add(mb_task_t *t, mb_mutex_t *m) { m->next_owned = t->owned; t->owned = m; }
static void own_del(mb_task_t *t, mb_mutex_t *m) {
    for (mb_mutex_t **pp = &t->owned; *pp; pp = &(*pp)->next_owned) if (*pp == m) { *pp = m->next_owned; break; }
    m->next_owned = NULL;
}

// 待つ相手（ミューテックスの持ち主）が同じ優先度で実行待ちなら、列の先頭へ出し、
// 待つタスクの残りのスライスを渡す（2026-12-13）。手渡しで持ち主になったタスクが
// 同じ優先度のほかのタスクのスライスを一回り待つ間、相手もまた待たされ、
// メモリを取るたびに数十 ms かかった（Ruby のヒープのロックの行列）
static void owner_run_next(mb_task_t *o, const mb_task_t *t) {
    if (!o || o->state != MB_T_READY || o->suspended || o->prio != t->prio ||
        !link_linked(&o->link) || !eligible(o, mb_core_id()))
        return;
    link_remove(&o->link);
    link_insert_before(ready[o->prio].next, &o->link);
    if (slice_task == t)
        slice_task = o;
}

int mb_mutex_lock(mb_mutex_t *m, int64_t timeout_us) {
    if (cant_block()) return MB_ERR_ISR;
    const uint32_t s = mb_port_irq_save();
    mb_task_t *t = mb_cur;
    if (!m->owner) { m->owner = t; m->count = 1; own_add(t, m); mb_port_irq_restore(s); return MB_OK; }
    if (m->owner == t) { m->count++; mb_port_irq_restore(s); return MB_OK; }
    if (timeout_us == 0) { mb_port_irq_restore(s); return MB_TIMEOUT; }
    t->want = m;
    block_cur(&m->q, timeout_us, MB_T_BLOCKED);
    recompute(m->owner, 0);                             // 持ち主へ貸す（その先へも）
    owner_run_next(m->owner, t);
    mb_port_irq_restore(s);                             // ここで切り替わり、手渡されるか時間切れで戻る
    return t->wait_rc;                                  // MB_OK なら持ち主はもう自分（mb_mutex_unlock が手渡した）
}

int mb_mutex_unlock(mb_mutex_t *m) {
    if (mb_port_in_isr()) return MB_ERR_ISR;
    const uint32_t s = mb_port_irq_save();
    mb_task_t *t = mb_cur;
    if (m->owner != t) { mb_port_irq_restore(s); return MB_ERR_STATE; }
    if (--m->count) { mb_port_irq_restore(s); return MB_OK; }
    own_del(t, m);
    mb_task_t *w = waitq_top(&m->q);
    if (w) {                                            // いちばん高いタスクへ手渡す（割り込まれて別のタスクに先に取られないよう）
        w->want = NULL;
        m->owner = w; m->count = 1; own_add(w, m);
        wake(w, MB_OK);
        recompute(w, 0);                                // 残りの待ちのタスクから、新しい持ち主へ貸す
    } else m->owner = NULL;
    recompute(t, 0);                                    // 借りていた分を返す（下がれば切り替わる）
    const bool sig_now = !t->owned && !t->sig_active && sig_ready(t);   // 終わるシグナル・SIGSTOP を、ミューテックスを手放すまで待たせていた（2026-10-31、2026-11-23）
    if (sig_now) t->sig_active = 1u;
    mb_port_irq_restore(s);
    if (sig_now) mb_sig_deliver();
    return MB_OK;
}

// ---- セマフォ ----
void mb_sem_init(mb_sem_t *sm, uint32_t count, uint32_t max) {
    sm->count = count; sm->max = max ? max : UINT32_MAX;
    link_init(&sm->q.head);
}
int mb_sem_take(mb_sem_t *sm, int64_t timeout_us) {
    const uint32_t s = mb_port_irq_save();
    if (sm->count) { sm->count--; mb_port_irq_restore(s); return MB_OK; }
    if (timeout_us == 0) { mb_port_irq_restore(s); return MB_TIMEOUT; }
    if (cant_block()) { mb_port_irq_restore(s); return MB_ERR_ISR; }
    block_cur(&sm->q, timeout_us, MB_T_BLOCKED);
    mb_port_irq_restore(s);
    return mb_cur->wait_rc;
}
int mb_sem_give(mb_sem_t *sm) {
    const uint32_t s = mb_port_irq_save();
    mb_task_t *w = waitq_top(&sm->q);
    int rc = MB_OK;
    if (w) wake(w, MB_OK);                              // 待っているタスクへ直接渡す（数は増やさない）
    else if (sm->count < sm->max) sm->count++;
    else rc = MB_ERR_STATE;
    mb_port_irq_restore(s);
    return rc;
}
int mb_sem_give_isr(mb_sem_t *sm) { return mb_sem_give(sm); }

// ---- フラグ ----
void mb_flags_init(mb_flags_t *f) { f->bits = 0; link_init(&f->q.head); }
static bool flags_ok(uint32_t have, uint32_t want, uint32_t mode) {
    return (mode & MB_FLAGS_ALL) ? (have & want) == want : (have & want) != 0;
}
int mb_flags_wait(mb_flags_t *f, uint32_t bits, uint32_t mode, int64_t timeout_us, uint32_t *got) {
    if (!bits) return MB_ERR_PARAM;
    const uint32_t s = mb_port_irq_save();
    if (flags_ok(f->bits, bits, mode)) {
        if (got) *got = f->bits;
        if (mode & MB_FLAGS_CLEAR) f->bits &= ~bits;
        mb_port_irq_restore(s);
        return MB_OK;
    }
    if (timeout_us == 0) { if (got) *got = f->bits; mb_port_irq_restore(s); return MB_TIMEOUT; }
    if (cant_block()) { mb_port_irq_restore(s); return MB_ERR_ISR; }
    mb_task_t *t = mb_cur;
    t->wait_bits = bits; t->wait_mode = mode;
    block_cur(&f->q, timeout_us, MB_T_BLOCKED);
    mb_port_irq_restore(s);
    if (got) *got = t->wait_bits;                       // 起きたとき: 起きた時点のビット（時間切れ: 待っていたビット）
    return t->wait_rc;
}
void mb_flags_set(mb_flags_t *f, uint32_t bits) {
    const uint32_t s = mb_port_irq_save();
    f->bits |= bits;
    uint32_t clear = 0;
    mb_link_t *p = f->q.head.next;
    while (p != &f->q.head) {
        mb_task_t *t = TASK_OF(p, link);
        p = p->next;                                    // wake が t を外すので先に進める
        if (flags_ok(f->bits, t->wait_bits, t->wait_mode)) {
            if (t->wait_mode & MB_FLAGS_CLEAR) clear |= t->wait_bits;
            t->wait_bits = f->bits;
            wake(t, MB_OK);
        }
    }
    f->bits &= ~clear;
    mb_port_irq_restore(s);
}
void mb_flags_set_isr(mb_flags_t *f, uint32_t bits) { mb_flags_set(f, bits); }
void mb_flags_clear(mb_flags_t *f, uint32_t bits) {
    const uint32_t s = mb_port_irq_save();
    f->bits &= ~bits;
    mb_port_irq_restore(s);
}

// ---- 列 ----
void mb_queue_init(mb_queue_t *q, void *buf, uint32_t item, uint32_t cap) {
    q->buf = buf; q->item = item; q->cap = cap; q->head = q->count = 0;
    link_init(&q->rq.head); link_init(&q->sq.head);
}
static void q_push(mb_queue_t *q, const void *msg) {
    memcpy(q->buf + ((q->head + q->count) % q->cap) * q->item, msg, q->item);
    q->count++;
}
static void q_pop(mb_queue_t *q, void *msg) {
    memcpy(msg, q->buf + q->head * q->item, q->item);
    q->head = (q->head + 1u) % q->cap;
    q->count--;
}
static int q_send(mb_queue_t *q, const void *msg, int64_t timeout_us, bool isr) {
    const uint32_t s = mb_port_irq_save();
    mb_task_t *r = waitq_top(&q->rq);
    if (r) {                                            // 受け取り待ちがいる（列は空）: 直接渡す
        memcpy(r->wait_msg, msg, q->item);
        wake(r, MB_OK);
        mb_port_irq_restore(s);
        return MB_OK;
    }
    if (q->count < q->cap) { q_push(q, msg); mb_port_irq_restore(s); return MB_OK; }
    if (timeout_us == 0 || isr) { mb_port_irq_restore(s); return MB_TIMEOUT; }
    if (cant_block()) { mb_port_irq_restore(s); return MB_ERR_ISR; }
    mb_task_t *t = mb_cur;
    t->wait_msg = (void *)msg;
    block_cur(&q->sq, timeout_us, MB_T_BLOCKED);
    mb_port_irq_restore(s);
    return t->wait_rc;
}
int mb_queue_send(mb_queue_t *q, const void *msg, int64_t timeout_us) { return q_send(q, msg, timeout_us, false); }
int mb_queue_send_isr(mb_queue_t *q, const void *msg) { return q_send(q, msg, 0, true); }
int mb_queue_recv(mb_queue_t *q, void *msg, int64_t timeout_us) {
    const uint32_t s = mb_port_irq_save();
    if (q->count) {
        q_pop(q, msg);
        mb_task_t *w = waitq_top(&q->sq);               // 送り待ちがいれば、空いた所へ入れて起こす
        if (w) { q_push(q, w->wait_msg); wake(w, MB_OK); }
        mb_port_irq_restore(s);
        return MB_OK;
    }
    if (timeout_us == 0) { mb_port_irq_restore(s); return MB_TIMEOUT; }
    if (cant_block()) { mb_port_irq_restore(s); return MB_ERR_ISR; }
    mb_task_t *t = mb_cur;
    t->wait_msg = msg;
    block_cur(&q->rq, timeout_us, MB_T_BLOCKED);
    mb_port_irq_restore(s);
    return t->wait_rc;
}

// ---- 調べ ----
uint32_t mb_stack_unused(const mb_task_t *t) {
    const uint32_t *p = (const uint32_t *)t->stack, n = t->stack_size / 4u;
    uint32_t k = 0;
    while (k < n && p[k] == MB_STACK_FILL) k++;
    return k * 4u;
}

// ============================ シグナル（2026-10-31、m33beatos.h）============================
#define SIG_UNSTOPPABLE (MB_SIGBIT(MB_SIGKILL) | MB_SIGBIT(MB_SIGSTOP))   // 止められない・受けられない・捨てられない
#define SIG_DFL_IGNORE  (MB_SIGBIT(MB_SIGCHLD) | MB_SIGBIT(MB_SIGCONT) | MB_SIGBIT(MB_SIGURG) | MB_SIGBIT(MB_SIGWINCH))
static bool sig_valid(int sig) { return sig > 0 && sig < MB_NSIG; }
// 届いていて処理すべきもの（止めていない。KILL・STOP は止められない）
static uint32_t sig_ready(const mb_task_t *t) { return t->sig_pend & (~t->sig_mask | SIG_UNSTOPPABLE); }
// 切り替えで t を選んだ（割り込みを止めて）: 処理すべきものがあり、まだハンドラの中でなければ、t が走り出す前に mb_sig_deliver を呼ばせる
static void sig_check(mb_task_t *t) {
    if (is_idle(t) || t->sig_active || !sig_ready(t) || t->state != MB_T_READY) return;
    t->sig_active = 1u;
    mb_port_sig_inject(t);
}
// 待っている・眠っているタスクを、その待ちを MB_ERR_INTR で終えて起こす（貸していた優先度も戻す。mb_kernel_alarm の時間切れと同じ形）
static void sig_interrupt(mb_task_t *t) {
    if (t->state != MB_T_BLOCKED && t->state != MB_T_SLEEP) return;
    mb_mutex_t *m = t->want;
    t->want = NULL;
    wake(t, MB_ERR_INTR);
    if (m && m->owner) recompute(m->owner, 0);
}
int mb_kill(mb_task_t *t, int sig) {
    if (!t || !sig_valid(sig) || is_idle(t)) return MB_ERR_PARAM;
    const uint32_t s = mb_port_irq_save();
    if (t->state == MB_T_DEAD) { mb_port_irq_restore(s); return MB_ERR_STATE; }
    const uint32_t bit = MB_SIGBIT(sig);
    if (sig == MB_SIGCONT && t->suspended) {             // CONT: 止まっていれば再開（受け方によらず。POSIX と同じ）
        t->suspended = 0;
        if (t->state == MB_T_READY) { ready_add(t); place(t); }
        need_switch();
    }
    if (sig == MB_SIGCONT) t->sig_pend &= ~MB_SIGBIT(MB_SIGSTOP);   // まだ止まっていない STOP は捨てる（2026-11-23。手放すのを待っている間・走り出す前に CONT が来た）
    if (t->wait_mode == 0xFFFFFFFFu && (t->wait_bits & bit) && t->state == MB_T_BLOCKED) {   // mb_sigwait で待っている: 直接渡す
        t->wait_msg = (void *)(uintptr_t)sig;
        wake(t, MB_OK);
    } else if (!(bit & SIG_UNSTOPPABLE) && ((t->sig_ign & bit) || (!(t->sig_catch & bit) && (bit & SIG_DFL_IGNORE)))) {
        // 捨てる（受けていない既定の捨てるものも、届いたことにしない）
    } else {
        t->sig_pend |= bit;
        if (sig_ready(t) & bit) {
            if (sig == MB_SIGKILL && t->suspended) { t->suspended = 0; if (t->state == MB_T_READY) { ready_add(t); place(t); } }   // 止まっていても終わらせる
            sig_interrupt(t);
            need_switch();                              // 切り替えで sig_check が積む（いまのタスクなら、割り込みを抜けたときに）
            if (t->on_core >= 0 && t != mb_cur) kick((unsigned)t->on_core);   // SMP: ほかのコアで走っている（計算だけのループにも届ける）
        }
    }
    mb_port_irq_restore(s);
    if (t == mb_cur && !mb_port_in_isr() && !mb_port_irqs_masked() && !t->sig_active && sig_ready(t)) {   // 自分に送った: その場で
        t->sig_active = 1u;
        mb_sig_deliver();
    }
    return MB_OK;
}
int mb_signal(int sig, mb_sighandler_t h) {
    if (!sig_valid(sig) || !mb_cur) return MB_ERR_PARAM;
    const uint32_t bit = MB_SIGBIT(sig);
    if (bit & SIG_UNSTOPPABLE) return MB_ERR_PARAM;
    mb_task_t *t = mb_cur;
    const uint32_t s = mb_port_irq_save();
    if (h == MB_SIG_DFL) { t->sig_catch &= ~bit; t->sig_ign &= ~bit; if (bit & SIG_DFL_IGNORE) t->sig_pend &= ~bit; }
    else if (h == MB_SIG_IGN) { t->sig_catch &= ~bit; t->sig_ign |= bit; t->sig_pend &= ~bit; }
    else {
        if (t->sig_handler && t->sig_handler != h && (t->sig_catch & ~bit)) { mb_port_irq_restore(s); return MB_ERR_STATE; }   // 関数はタスクに 1 つ
        t->sig_handler = h; t->sig_catch |= bit; t->sig_ign &= ~bit;
    }
    if (!t->sig_catch) t->sig_handler = NULL;
    mb_port_irq_restore(s);
    return MB_OK;
}
int mb_sigprocmask(int how, uint32_t set, uint32_t *old) {
    mb_task_t *t = mb_cur;
    if (!t) return MB_ERR_PARAM;
    const uint32_t s = mb_port_irq_save();
    if (old) *old = t->sig_mask;
    set &= ~SIG_UNSTOPPABLE & ~1u;
    if (how == MB_SIG_BLOCK) t->sig_mask |= set;
    else if (how == MB_SIG_UNBLOCK) t->sig_mask &= ~set;
    else if (how == MB_SIG_SETMASK) t->sig_mask = set;
    else { mb_port_irq_restore(s); return MB_ERR_PARAM; }
    const bool now = !t->sig_active && sig_ready(t) && !mb_port_in_isr();
    if (now) t->sig_active = 1u;
    mb_port_irq_restore(s);
    if (now) mb_sig_deliver();                          // 止めていたものを外した: その場で
    return MB_OK;
}
uint32_t mb_sigpending(void) { return mb_cur ? mb_cur->sig_pend : 0u; }
int mb_sigwait(uint32_t set, int64_t timeout_us, int *sig) {
    if (mb_port_in_isr() || mb_port_irqs_masked()) return MB_ERR_ISR;
    mb_task_t *t = mb_cur;
    set &= ~1u;
    if (!set) return MB_ERR_PARAM;
    const uint32_t s = mb_port_irq_save();
    const uint32_t have = t->sig_pend & set;
    if (have) {                                         // もう届いている: 取って戻る
        const int n = __builtin_ctz(have);
        t->sig_pend &= ~MB_SIGBIT(n);
        mb_port_irq_restore(s);
        if (sig) *sig = n;
        return MB_OK;
    }
    if (timeout_us == 0) { mb_port_irq_restore(s); return MB_TIMEOUT; }
    t->wait_bits = set; t->wait_mode = 0xFFFFFFFFu; t->wait_msg = NULL;   // 待ちの目印（mb_kill が見る）
    block_cur(NULL, timeout_us, MB_T_BLOCKED);
    mb_port_irq_restore(s);
    const int rc = mb_cur->wait_rc;
    t->wait_mode = 0; t->wait_bits = 0;
    if (rc == MB_OK && sig) *sig = (int)(uintptr_t)t->wait_msg;
    return rc;
}
// 届いているシグナルを処理する（タスクの中で。移植の層が積んだ枠から、または自分に送ったとき・止めていたものを外したとき）。
// 入る前に sig_active を 1 にしてある（重ねて積まない）。抜ける前に下ろす。
// 【2026-12-04、監査 H2-7】移植の層が積んだ枠から走っているときは、戻りの svc 1
// （mb_port_sig_return_c）が下ろす（ここで下ろすと svc 1 までの間に枠が重なった）
static inline void sig_deliver_done(mb_task_t *t) {
    if (!t->sig_injected) t->sig_active = 0u;
}
void mb_sig_deliver(void) {
    mb_task_t *t = mb_cur;
    for (;;) {
        const uint32_t s = mb_port_irq_save();
        const uint32_t d = sig_ready(t);
        if (!d) { sig_deliver_done(t); mb_port_irq_restore(s); return; }
        const int sig = __builtin_ctz(d);
        const uint32_t bit = MB_SIGBIT(sig);
        if (!(bit & SIG_UNSTOPPABLE) && (t->sig_catch & bit) && t->sig_handler) {   // 関数で受ける: その間はこの番号を止める
            t->sig_pend &= ~bit;
            const uint32_t old = t->sig_mask;
            t->sig_mask |= bit;
            mb_sighandler_t h = t->sig_handler;
            mb_port_irq_restore(s);
            h(sig);
            const uint32_t s2 = mb_port_irq_save();
            t->sig_mask = old | (t->sig_mask & ~(old | bit));   // ハンドラの中で足した分は残す
            mb_port_irq_restore(s2);
            continue;
        }
        if (sig == MB_SIGSTOP) {                        // 止まる（CONT・mb_task_resume で戻る）
            if (t->owned) {                             // ミューテックスを持っている間は手放すまで待つ（2026-11-23、mb_mutex_unlock が手放したら呼び直す）
                sig_deliver_done(t);
                mb_port_irq_restore(s);
                return;
            }
            t->sig_pend &= ~bit;
            // 【2026-12-04、監査 H2-9】割り込みを戻してから止めると、その間に来た CONT が
            // 「止まっていない」と捨てられ、そのあと自分で止まって戻らなかった。止めてから戻す
            // （mb_task_suspend の中の irq_save は入れ子でよい。切り替えは戻したあと）
            (void)mb_task_suspend(t);
            mb_port_irq_restore(s);
            continue;
        }
        if ((t->sig_ign & bit) || (bit & SIG_DFL_IGNORE)) { t->sig_pend &= ~bit; mb_port_irq_restore(s); continue; }
        if (t->owned) {                                 // 終わる。ただしミューテックスを持っている間は待つ（mb_mutex_unlock が手放したら呼び直す）
            sig_deliver_done(t);
            mb_port_irq_restore(s);
            return;
        }
        t->sig_pend &= ~bit;
        mb_port_irq_restore(s);
        mb_task_exit();
    }
}
