// M33BEATOS SMP の実機の試し（2026-11-28、docs/SMP.md の 11 節 2.）。両コアで 1 つのカーネルを動かし、結果を UART へ出す。
//  1. affinity で固定したタスクが、そのコアだけで走る
//  2. コアをまたいだセマフォのピンポン（往復の時間）
//  3. コアを移りながら単精度・倍精度（DCP）の計算をするタスクの答えが、1 つずつ走らせた答えと一致する（切り替え・移動で中身が壊れない）
//  4. 移動の回数・両コアの切り替えの回数
// 10 秒走らせて "smp test: PASS" / "FAIL" を出す
#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "m33beatos.h"

#define NMIG 4
#define STK 2048
static uint32_t stk[8][STK / 4] __attribute__((aligned(8)));
static mb_task_t t_pin[2], t_mig[NMIG], t_ping, t_pong, t_rep;
static uint32_t core1_stack[1024];

static volatile uint32_t pin_runs[2][2];   // [task][core]
static volatile uint32_t mig_rounds[NMIG], mig_moves[NMIG], mig_bad[NMIG];
static double  ref_d[NMIG];
static float   ref_f[NMIG];
static mb_sem_t s_ping, s_pong;
static volatile uint32_t pp_n;
static volatile uint64_t pp_sum, pp_max;

static void calc(int i, double *d, float *f) {          // 1 回ぶんの計算（移る前後で同じ答えになるはず）
    double x = 1.0 + i;
    float y = 2.0f + (float)i;
    for (int k = 1; k <= 2000; k++) {
        x = x * 1.0000001 + (double)k / 3.0;
        x = x / 1.0000002;
        y = y * 0.999f + (float)k * 0.25f;
    }
    *d = x; *f = y;
}

static void pin_task(void *a) {
    const int i = (int)(intptr_t)a;
    for (;;) { pin_runs[i][mb_core_id()]++; busy_wait_us_32(50); mb_sleep_us(200); }
}

static void mig_task(void *a) {
    const int i = (int)(intptr_t)a;
    unsigned last = mb_core_id();
    for (;;) {
        double d; float f;
        calc(i, &d, &f);
        if (d != ref_d[i] || f != ref_f[i]) mig_bad[i]++;
        const unsigned c = mb_core_id();
        if (c != last) { mig_moves[i]++; last = c; }
        mig_rounds[i]++;
    }
}

static void ping_task(void *a) {
    (void)a;
    for (;;) {
        const uint64_t t0 = mb_now_us();
        mb_sem_give(&s_ping);
        mb_sem_take(&s_pong, MB_FOREVER);
        const uint64_t d = mb_now_us() - t0;
        pp_sum += d; pp_n++;
        if (d > pp_max) pp_max = d;
        mb_sleep_us(100);
    }
}
static void pong_task(void *a) { (void)a; for (;;) { mb_sem_take(&s_ping, MB_FOREVER); mb_sem_give(&s_pong); } }

static void report_task(void *a) {
    (void)a;
    for (int sec = 1; sec <= 10; sec++) {
        mb_sleep_us(1000000);
        uint32_t moves = 0, rounds = 0, bad = 0;
        for (int i = 0; i < NMIG; i++) { moves += mig_moves[i]; rounds += mig_rounds[i]; bad += mig_bad[i]; }
        printf("[%2d s] pin0 c0=%lu c1=%lu  pin1 c0=%lu c1=%lu  mig rounds=%lu moves=%lu bad=%lu  pingpong n=%lu avg=%lu us max=%lu us\n",
               sec, (unsigned long)pin_runs[0][0], (unsigned long)pin_runs[0][1], (unsigned long)pin_runs[1][0], (unsigned long)pin_runs[1][1],
               (unsigned long)rounds, (unsigned long)moves, (unsigned long)bad, (unsigned long)pp_n,
               (unsigned long)(pp_n ? pp_sum / pp_n : 0), (unsigned long)pp_max);
    }
    uint32_t moves = 0, bad = 0;
    for (int i = 0; i < NMIG; i++) { moves += mig_moves[i]; bad += mig_bad[i]; }
    const bool ok = pin_runs[0][1] == 0 && pin_runs[1][0] == 0 && pin_runs[0][0] && pin_runs[1][1] && !bad && moves > 0 && pp_n > 1000;
    printf("smp test: %s\n", ok ? "PASS" : "FAIL");
    for (;;) mb_sleep_us(1000000);
}

static void core1_entry(void) {
    mb_port_rp2350_init();
    mb_start_secondary();
}

int main(void) {
    stdio_init_all();
    sleep_ms(500);
    printf("\n[rtos] M33BEATOS SMP hardware test\n");
    for (int i = 0; i < NMIG; i++) calc(i, &ref_d[i], &ref_f[i]);   // 参照の答え（RTOS の前、1 つずつ）

    mb_init();
    mb_set_slice_us(300);
    mb_sem_init(&s_ping, 0, 1);
    mb_sem_init(&s_pong, 0, 1);
    for (int i = 0; i < 2; i++) {
        mb_task_create(&t_pin[i], i ? "pin1" : "pin0", pin_task, (void *)(intptr_t)i, stk[i], STK, 8);
        mb_task_set_affinity(&t_pin[i], i ? MB_CORE1 : MB_CORE0);
    }
    for (int i = 0; i < NMIG; i++) mb_task_create(&t_mig[i], "mig", mig_task, (void *)(intptr_t)i, stk[2 + i], STK, 20);
    mb_task_create(&t_ping, "ping", ping_task, NULL, stk[6], STK, 4);
    mb_task_set_affinity(&t_ping, MB_CORE0);
    mb_task_create(&t_pong, "pong", pong_task, NULL, stk[7], STK, 4);
    mb_task_set_affinity(&t_pong, MB_CORE1);
    static uint32_t rep_stk[2048 / 4] __attribute__((aligned(8)));
    mb_task_create(&t_rep, "report", report_task, NULL, rep_stk, sizeof rep_stk, 2);

    mb_port_rp2350_init();
    multicore_launch_core1_with_stack(core1_entry, core1_stack, sizeof core1_stack);
    mb_start();
}
