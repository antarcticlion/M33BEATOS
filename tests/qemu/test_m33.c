// M33BEATOS の Cortex-M33 の移植の層の試し（2026-10-17、QEMU mps2-an505）。本物の PendSV・SVC・UsageFault・遅延保存・PSPLIM を通す。
// 1. 整数: 3 つのタスクが r4-r11 に模様を入れたまま回り続け、タイムスライス（200µs）で何度も切り替わっても模様が残るか
// 2. 浮動小数点: s0-s31 に模様を入れたまま回るタスク 2 つ + 浮動小数点を使わないタスク + 300µs ごとに起きて別の値で s0-s31 を
//    使う高い優先度のタスク。遅延保存（s0-s15・FPSCR はハード、s16-s31 は PendSV）が正しいか
// 3. 優先度の貸し出し（ホストの模擬器の 5 と同じ形）
// 4. 眠りから起きる遅れ（1ms ごと 200 回）
// 5. スタックのあふれ: 小さいスタックのタスクが深く呼び込み、PSPLIM の UsageFault（STKOF）で捕まる（最後に。ここで終わる）
#include "m33beatos.h"
#include <stdint.h>
#include <string.h>

void qputs(const char *s);
void qexit(int code);
extern volatile int qemu_expect_stkof, qemu_expect_undef, qemu_undef_seen;

static void putu(const char *pre, uint32_t v, const char *post) {
    char b[16]; int n = 0; char d[12]; int k = 0;
    do { d[k++] = (char)('0' + v % 10u); v /= 10u; } while (v);
    while (k) b[n++] = d[--k];
    b[n] = 0;
    qputs(pre); qputs(b); qputs(post);
}
int qemu_fails;
#define fails qemu_fails
static void check(int ok, const char *what) { qputs(ok ? "  OK  " : "  NG  "); qputs(what); qputs("\n"); if (!ok) fails++; }

static uint32_t stk[8][512] __attribute__((aligned(8)));
static mb_task_t T[8];
static mb_flags_t done;
static void wait_dead(int a, int b) {                  // 前の試しのタスクが終わりきるまで（置き場を使い回すので）
    for (int k = 0; k < 1000; k++) { int alive = 0; for (int i = a; i <= b; i++) if (T[i].state != 0 && T[i].state != MB_T_DEAD) alive = 1; if (!alive) return; mb_sleep_us(100); }
    qputs("  NG  tasks did not end\n"); qexit(8);
}

// ---- 1. 整数 ----
static uint32_t int_bad[3], int_rounds[3];
static void int_spin(const uint32_t *in, uint32_t *out, uint32_t loops) {
    register const uint32_t *r0 __asm("r0") = in;
    register uint32_t *r1 __asm("r1") = out;
    register uint32_t r2 __asm("r2") = loops;
    __asm volatile (
        "push {r4-r11}\n"
        "ldmia r0, {r4-r11}\n"
        "1: subs r2, r2, #1\n"
        "bne 1b\n"
        "stmia r1, {r4-r11}\n"
        "pop {r4-r11}\n"
        : "+r"(r2) : "r"(r0), "r"(r1) : "memory", "cc");
}
static void t_int(void *a) {
    const uint32_t id = (uint32_t)(uintptr_t)a;
    uint32_t in[8], out[8];
    for (uint32_t k = 0; k < 30; k++) {
        for (int i = 0; i < 8; i++) in[i] = 0x10000000u * (id + 1u) + 0x01010101u * (uint32_t)i + k;
        int_spin(in, out, 20000);
        if (memcmp(in, out, sizeof in)) int_bad[id]++;
        int_rounds[id]++;
    }
    mb_flags_set(&done, 1u << id);
}

// ---- 2. 浮動小数点 ----
static uint32_t fp_bad[4], fp_rounds[4];
static void fp_spin(const uint32_t *in, uint32_t *out, uint32_t loops) {
    register const uint32_t *r0 __asm("r0") = in;
    register uint32_t *r1 __asm("r1") = out;
    register uint32_t r2 __asm("r2") = loops;
    __asm volatile (
        "vldmia r0, {s0-s31}\n"
        "1: subs r2, r2, #1\n"
        "bne 1b\n"
        "vstmia r1, {s0-s31}\n"
        : "+r"(r2) : "r"(r0), "r"(r1)
        : "memory", "cc", "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "s8", "s9", "s10", "s11", "s12", "s13", "s14", "s15",
          "s16", "s17", "s18", "s19", "s20", "s21", "s22", "s23", "s24", "s25", "s26", "s27", "s28", "s29", "s30", "s31");
}
static void t_fp(void *a) {
    const uint32_t id = (uint32_t)(uintptr_t)a;
    uint32_t in[32], out[32];
    for (uint32_t k = 0; k < 30; k++) {
        for (int i = 0; i < 32; i++) in[i] = 0x3F800000u + (id << 20) + (uint32_t)i * 977u + k;
        fp_spin(in, out, 20000);
        if (memcmp(in, out, sizeof in)) fp_bad[id]++;
        fp_rounds[id]++;
    }
    mb_flags_set(&done, 0x10u << id);
}
static volatile uint32_t fp_hi_runs;
static void t_fp_hi(void *a) {                           // 高い優先度: 起きるたびに s0-s31 を別の値で使う
    (void)a;
    uint32_t in[32], out[32];
    for (;;) {
        if (mb_sleep_us(300) != MB_OK) break;
        for (int i = 0; i < 32; i++) in[i] = 0xC0000000u + (uint32_t)i + fp_hi_runs;
        fp_spin(in, out, 50);
        if (memcmp(in, out, sizeof in)) fp_bad[3]++;
        fp_hi_runs++;
        if (mb_flags_wait(&done, 0x100u, MB_FLAGS_ANY, MB_NO_WAIT, NULL) == MB_OK) break;
    }
}
static volatile float fsum;
static void t_noint(void *a) {                           // 浮動小数点を使わないタスク（同じ優先度で混ざる）
    (void)a;
    for (int k = 0; k < 30; k++) { volatile uint32_t x = 0; for (int i = 0; i < 20000; i++) x += (uint32_t)i; }
    mb_flags_set(&done, 0x40u);
}

// ---- 3. 優先度の貸し出し ----
static mb_mutex_t m3; static char trace[256];
static void tr(const char *s) { strcat(trace, s); strcat(trace, " "); }
static void t3_h(void *a) { (void)a; tr("H:lock"); mb_mutex_lock(&m3, MB_FOREVER); tr("H:got"); mb_mutex_unlock(&m3); }
static void spin_us(uint32_t us) { const uint64_t e = mb_now_us() + us; while (mb_now_us() < e) {} }
static void t3_m(void *a) { (void)a; tr("M:run"); spin_us(3000); tr("M:done"); mb_flags_set(&done, 0x200u); }
static void t3_l(void *a) {
    (void)a;
    mb_mutex_lock(&m3, MB_FOREVER); tr("L:locked");
    mb_task_create(&T[1], "M", t3_m, NULL, stk[1], sizeof stk[1], 5);
    tr("L:back");
    if (T[0].prio == 1) tr("L:lent1");
    mb_mutex_unlock(&m3);
    if (T[0].prio == 10) tr("L:back10");
}
static void t3_trigger(void *a) {                        // M が走っている間に H が現れる
    (void)a;
    mb_sleep_us(1000);
    mb_task_create(&T[2], "H", t3_h, NULL, stk[2], sizeof stk[2], 1);
}

// ---- 4. 起きる遅れ ----
static uint32_t lat_max, lat_sum;
static void t_lat(void *a) {
    (void)a;
    uint64_t due = mb_now_us();
    for (int k = 0; k < 200; k++) {
        due += 1000;
        mb_sleep_until(due);
        const uint64_t now = mb_now_us();
        const uint32_t l = (uint32_t)(now - due);
        if (l > lat_max) lat_max = l;
        lat_sum += l;
    }
    mb_flags_set(&done, 0x400u);
}
static void t_lat_load(void *a) { (void)a; for (;;) { int_spin((const uint32_t[8]){0}, (uint32_t[8]){0}, 1000); if (mb_flags_wait(&done, 0x400u, MB_FLAGS_ANY, MB_NO_WAIT, NULL) == MB_OK) break; } }

// ---- 7. プリエンプションを許可する優先度上限（本物のアラームの割り込みから起こす）----
static char tr7[128];
static void t7_tag(void *a) { strcat(tr7, (const char *)a); strcat(tr7, " "); }
static void t7_waker(void *a) {                          // 1ms 後に M（7）、2ms 後に H（3）を作る（アラームで起きて）
    (void)a;
    mb_sleep_us(1000); mb_task_create(&T[1], "M", t7_tag, "M", stk[1], sizeof stk[1], 7);
    mb_sleep_us(1000); mb_task_create(&T[2], "H", t7_tag, "H", stk[2], sizeof stk[2], 3);
}
static void t7_l(void *a) {
    (void)a;
    mb_task_set_preempt_limit(NULL, 5, NULL);
    strcat(tr7, "L:start ");
    spin_us(4000);
    strcat(tr7, "L:end ");
    mb_flags_set(&done, 0x800u);
}

#ifdef MB_REAL_DCP
// ---- 8. DCP の中身の保存（実機だけ）: 倍精度の計算を、1 つずつ走らせた答えと、20µs のスライスで混ぜた答えで比べる ----
// SDK の倍精度の関数は、呼んだときに DCP が使用中なら自分で保存して戻すが、計算の途中で切り替わるとそれでは足りない
static volatile double dbl_out[3];
static volatile uint32_t dbl_rounds;
static double dbl_work(uint32_t id) {
    volatile double x = 1.0 + 0.25 * id, s = 0.0;
    for (int i = 0; i < 6000; i++) { s = s + x * 1.0000001; x = x * 1.0000003 + 1e-9; s = s / 1.00000007; }
    return s + x;
}
static void t_dbl(void *a) { const uint32_t id = (uint32_t)(uintptr_t)a; dbl_out[id] = dbl_work(id); mb_flags_set(&done, 0x1000u << id); }
static void t_dbl_hi(void *a) {                          // 高い優先度: 50µs ごとに起きて倍精度を少し使う
    (void)a;
    for (;;) {
        mb_sleep_us(50);
        volatile double y = 3.0 + dbl_rounds; y = y * 1.5 + 0.25; (void)y;
        dbl_rounds++;
        if (mb_flags_wait(&done, 0x8000u, MB_FLAGS_ANY, MB_NO_WAIT, NULL) == MB_OK) break;
    }
}
#endif

// ---- 6. DCP の使い始め ----
#define CPACR (*(volatile uint32_t *)0xE000ED88u)
static uint32_t dcp_cpacr_before[2], dcp_cpacr_after[2];
static void t_dcp(void *a) {
    const uint32_t id = (uint32_t)(uintptr_t)a;
    dcp_cpacr_before[id] = (CPACR >> 8) & 3u;            // 使う前: CP4 は止めてある（0）
    __asm volatile ("mov r0, #1\n mov r1, #2\n mcrr p4, #0, r0, r1, c0" ::: "r0", "r1");   // WXMD（DCP に書く）
    dcp_cpacr_after[id] = (CPACR >> 8) & 3u;             // 使ったあと: 許してある（3）
    mb_sleep_us(500);                                    // 切り替わって戻っても許したまま
    dcp_cpacr_after[id] &= (CPACR >> 8) & 3u;
}

// ---- 5. スタックのあふれ ----
// ---- 9. シグナル（2026-10-31）: 計算だけのタスクへ、高い優先度のタスクから 150µs ごとに SIGUSR1。PendSV が積んだ枠でハンドラを呼び、
// SVC 1 で元の続きへ戻る。ハンドラは s0-s31 と r4-r11 を別の値で使う。タスクの模様（整数と浮動小数点）が残るか、回数が合うか。KILL で計算だけのタスクが終わるか
static volatile uint32_t sig_runs, sig_sent, sig_in_task, sig_bad_int, sig_bad_fp, sig_rounds;
static void sig_h(int sig) {
    if (sig != MB_SIGUSR1) return;
    if (mb_self() == &T[0]) sig_in_task++;
    uint32_t in[32], out[32];
    for (int i = 0; i < 32; i++) in[i] = 0xBADC0DE0u + (uint32_t)i + sig_runs;
    fp_spin(in, out, 10);
    int_spin(in, out, 10);
    sig_runs++;
}
static void t_sigv(void *a) {
    (void)a;
    mb_signal(MB_SIGUSR1, sig_h);
    uint32_t in[32], out[32];
    for (uint32_t k = 0; k < 40; k++) {
        for (int i = 0; i < 32; i++) in[i] = 0x3F800000u + (uint32_t)i * 131u + k;
        if (k & 1u) { fp_spin(in, out, 20000); if (memcmp(in, out, sizeof in)) sig_bad_fp++; }
        else { int_spin(in, out, 20000); if (memcmp(in, out, 32)) sig_bad_int++; }
        sig_rounds++;
    }
    mb_flags_set(&done, 0x10000u);
}
static void t_sigs(void *a) {                            // 送り手（高い優先度）
    (void)a;
    for (int i = 0; i < 100 && T[0].state != MB_T_DEAD; i++) { mb_sleep_us(150); if (mb_kill(&T[0], MB_SIGUSR1) == MB_OK) sig_sent++; }
}
static volatile uint32_t sigk_loops;
static void t_sigk(void *a) { (void)a; for (;;) sigk_loops++; }

static int deep(int n) { volatile uint32_t pad[16]; pad[0] = (uint32_t)n; return n ? deep(n - 1) + (int)pad[0] : 0; }
static void t_overflow(void *a) { (void)a; deep(100000); qputs("  NG  no stack overflow fault\n"); qexit(6); }

static void t_main(void *a) {
    (void)a;
    uint32_t got;
    qputs("1. integer registers across time slices (3 tasks, 200 us slice)\n");
    mb_set_slice_us(200);
    const uint32_t sw0 = T[7].switches;
    for (uint32_t i = 0; i < 3; i++) mb_task_create(&T[i], "int", t_int, (void *)(uintptr_t)i, stk[i], sizeof stk[i], 6);
    mb_flags_wait(&done, 0x7u, MB_FLAGS_ALL | MB_FLAGS_CLEAR, MB_FOREVER, &got);
    uint32_t sw = 0; for (int i = 0; i < 3; i++) sw += T[i].switches;
    check(int_bad[0] + int_bad[1] + int_bad[2] == 0 && int_rounds[0] == 30 && int_rounds[1] == 30 && int_rounds[2] == 30, "r4-r11 kept in all rounds");
    putu("    ", sw, " switches into the 3 tasks\n");
    check(sw > 30, "the tasks were preempted many times");
    (void)sw0;

    wait_dead(0, 2);
    qputs("2. floating point (lazy stacking) with a high-priority FP task every 300 us and a non-FP task\n");
    for (uint32_t i = 0; i < 2; i++) mb_task_create(&T[i], "fp", t_fp, (void *)(uintptr_t)i, stk[i], sizeof stk[i], 6);
    mb_task_create(&T[2], "noint", t_noint, NULL, stk[2], sizeof stk[2], 6);
    mb_task_create(&T[3], "fphi", t_fp_hi, NULL, stk[3], sizeof stk[3], 2);
    mb_flags_wait(&done, 0x70u, MB_FLAGS_ALL | MB_FLAGS_CLEAR, MB_FOREVER, &got);
    mb_flags_set(&done, 0x100u);                         // 高いタスクを止める
    mb_sleep_us(2000);
    check(fp_bad[0] + fp_bad[1] == 0 && fp_rounds[0] == 30 && fp_rounds[1] == 30, "s0-s31 kept in the low tasks");
    check(fp_bad[3] == 0, "s0-s31 right in the high task");
    putu("    ", fp_hi_runs, " wake-ups of the high FP task\n");
    check(fp_hi_runs > 10, "the high FP task preempted the others");
    mb_flags_clear(&done, 0x100u);

    wait_dead(0, 3);
    qputs("3. priority lending\n");
    mb_set_slice_us(0);
    mb_mutex_init(&m3, "m3");
    trace[0] = 0;
    mb_task_create(&T[4], "trig", t3_trigger, NULL, stk[4], sizeof stk[4], 3);
    mb_task_create(&T[0], "L", t3_l, NULL, stk[0], sizeof stk[0], 10);
    mb_task_set_prio(NULL, 11);                          // 自分は下がって L と M を先に走らせる
    mb_flags_wait(&done, 0x200u, MB_FLAGS_ANY | MB_FLAGS_CLEAR, MB_FOREVER, &got);
    mb_sleep_us(1000);
    mb_task_set_prio(NULL, 4);
    qputs("    "); qputs(trace); qputs("\n");
    check(!strcmp(trace, "L:locked M:run H:lock L:back L:lent1 H:got M:done L:back10 "), "order and lent priority");

    wait_dead(0, 4);
    qputs("4. wake-up latency (sleep_until every 1 ms, 200 times, with a busy lower task)\n");
    mb_task_create(&T[5], "load", t_lat_load, NULL, stk[5], sizeof stk[5], 9);
    mb_task_create(&T[6], "lat", t_lat, NULL, stk[6], sizeof stk[6], 3);
    mb_flags_wait(&done, 0x400u, MB_FLAGS_ANY, MB_FOREVER, &got);
    mb_sleep_us(500);
    putu("    max ", lat_max, " us, ");
    putu("mean ", lat_sum / 200u, " us (QEMU, not real time)\n");
    check(lat_max < 5000, "every wake-up came");

    wait_dead(0, 6);
    qputs("6. DCP: the first use traps (UsageFault NOCP) and marks only that task; other tasks keep CP4 off\n");
    qemu_expect_undef = 1;
    mb_task_create(&T[0], "dcp0", t_dcp, (void *)0, stk[0], sizeof stk[0], 3);
    mb_task_create(&T[2], "noint", t_noint, NULL, stk[2], sizeof stk[2], 3);
    mb_task_create(&T[1], "dcp1", t_dcp, (void *)1, stk[1], sizeof stk[1], 3);
    mb_flags_wait(&done, 0x40u, MB_FLAGS_ANY | MB_FLAGS_CLEAR, MB_FOREVER, &got);
    wait_dead(0, 2);
    qemu_expect_undef = 0;
    check((T[0].cop & 1u) && (T[1].cop & 1u), "the DCP tasks are marked at the first use");
    check(!(T[2].cop & 1u) && !(T[7].cop & 1u), "the tasks that never used the DCP are not marked");
#ifdef MB_REAL_DCP
    check(dcp_cpacr_before[0] == 0 && dcp_cpacr_before[1] == 0, "CP4 is off before a task uses the DCP");
    check(dcp_cpacr_after[0] == 3 && dcp_cpacr_after[1] == 3, "CP4 is on after the first use, also after switching away and back");
    check(((CPACR >> 8) & 3u) == 0, "CP4 is off in the task that never used it");
    check(qemu_undef_seen == 0, "no extra trap on the real DCP");
#else
    // QEMU の CPACR は CP4 のビットを持たない（読むと 0）ので、CPACR の値は確かめられない（実機の試しで見る）
    (void)dcp_cpacr_before; (void)dcp_cpacr_after;
    check(qemu_undef_seen == 2, "a second NOCP in a marked task goes to the fault handler (no trap loop)");
#endif

    wait_dead(0, 6);
    qputs("7. preemption priority limit (L 10 with limit 5; M 7 waits, H 3 preempts)\n");
    mb_task_set_prio(NULL, 12);                          // 自分は下がって見る（終わりは flags で）
    mb_task_create(&T[4], "waker", t7_waker, NULL, stk[4], sizeof stk[4], 1);
    mb_task_create(&T[0], "L", t7_l, NULL, stk[0], sizeof stk[0], 10);
    mb_flags_wait(&done, 0x800u, MB_FLAGS_ANY | MB_FLAGS_CLEAR, MB_FOREVER, &got);
    mb_task_set_prio(NULL, 4);
    wait_dead(0, 4);
    qputs("    "); qputs(tr7); qputs("\n");
    check(!strcmp(tr7, "L:start H L:end M "), "only H preempted L; M ran after L");

#ifdef MB_REAL_DCP
    wait_dead(0, 6);
    qputs("8. DCP state across preemption (2 tasks, 20 us slice, a high DCP task every 50 us)\n");
    double ref[3];
    for (uint32_t i = 0; i < 3; i++) ref[i] = dbl_work(i);   // 1 つずつ（自分だけで）
    mb_set_slice_us(20);
    for (uint32_t i = 0; i < 3; i++) mb_task_create(&T[i], "dbl", t_dbl, (void *)(uintptr_t)i, stk[i], sizeof stk[i], 6);
    mb_task_create(&T[3], "dblhi", t_dbl_hi, NULL, stk[3], sizeof stk[3], 2);
    mb_task_set_prio(NULL, 8);
    mb_flags_wait(&done, 0x7000u, MB_FLAGS_ALL | MB_FLAGS_CLEAR, MB_FOREVER, &got);
    mb_flags_set(&done, 0x8000u);
    mb_task_set_prio(NULL, 4);
    mb_set_slice_us(0);
    wait_dead(0, 3);
    mb_flags_clear(&done, 0x8000u);
    uint32_t sw8 = 0; for (int i = 0; i < 3; i++) sw8 += T[i].switches;
    putu("    ", sw8, " switches, ");
    putu("", dbl_rounds, " high-task wake-ups\n");
    check(sw8 > 100, "the DCP tasks were preempted many times");
    check((T[0].cop & 1u) && (T[3].cop & 1u), "the double tasks are marked (the SDK uses the DCP)");
    check(!memcmp((const void *)dbl_out, ref, sizeof ref), "the results equal the results computed alone (bit for bit)");
#endif

    wait_dead(0, 6);
    qputs("9. signals into a task that only computes (PendSV builds the frame, SVC 1 returns)\n");
    mb_task_create(&T[0], "sigv", t_sigv, NULL, stk[0], sizeof stk[0], 6);
    mb_task_create(&T[1], "sigs", t_sigs, NULL, stk[1], sizeof stk[1], 2);
    mb_task_set_prio(NULL, 8);
    mb_flags_wait(&done, 0x10000u, MB_FLAGS_ANY | MB_FLAGS_CLEAR, MB_FOREVER, &got);
    mb_task_set_prio(NULL, 4);
    wait_dead(0, 2);
    putu("    ", sig_sent, " sent, "); putu("", sig_runs, " handled, "); putu("", sig_rounds, " rounds\n");
    check(sig_runs > 20 && sig_runs <= sig_sent && sig_in_task == sig_runs, "the handler ran in the task for the signals (merged ones count once)");
    check(sig_bad_int == 0 && sig_bad_fp == 0 && sig_rounds == 40, "r4-r11 and s0-s31 of the task are kept across the handlers");
    mb_task_create(&T[2], "sigk", t_sigk, NULL, stk[2], sizeof stk[2], 6);   // 自分（4）より低い: 眠っている間だけ回る
    mb_sleep_us(2000);
    const uint32_t before = sigk_loops;
    mb_kill(&T[2], MB_SIGKILL);
    mb_sleep_us(1000);
    check(T[2].state == MB_T_DEAD && before > 0, "SIGKILL ends a task that only computes");

    wait_dead(1, 6);
    qputs("5. stack overflow\n");
    qemu_expect_stkof = 1;                               // 作る前に（最適化で、関数の入り口のスタックを下げる命令がもうあふれることがある）
    mb_task_create(&T[1], "ovf", t_overflow, NULL, stk[1], 512, 2);
    mb_sleep_us(100000);
    qputs("  NG  the overflow task did not fault\n");
    qexit(7);
}

int main(void) {
    mb_init();
    mb_flags_init(&done);
    mb_task_create(&T[7], "main", t_main, NULL, stk[7], sizeof stk[7], 4);
    mb_start();
    return 9;
}
