// sgnano の core1 のタスクの取り合いの模擬（2026-10-23）。本物のカーネル（mb_kernel.c・mb_prof->c）を、ホストの模擬器（port_host.c）の
// 仮想の時計の上で走らせ、実機のタスクの段取り（src/main.c・src/input/usbhost.c・src/net/ecm.c・src/ruby/rbfs.c）を写したタスクを並べる。
//
//   app  (8)  ループの間 usb_lock を持ち、描画の終わりを待つ間だけ手放して眠る。アプリ時間に LAN を起こして終わりを待つ（50ms まで）
//   usb  (7)  USB の割り込みと 1ms ごとに起き、usb_lock の中で tuh_task（知らせの列）。列挙の待ちは usb_lock を持ったまま眠る（450ms）
//   lan  (5)  アプリに起こされたときだけ、usb_lock を取って処理する
//   ruby (9)  計算と、入れ子の usb_lock の中のファイル操作。待つ間は重なった段数ごと手放して眠る（usb_unlock_all / usb_relock）
//   uart (6)・render (0)・prof (1)  割り込みで起きる軽い仕事・数える役
//
// 確かめること: アプリのループの間隔の最大（ウォッチドッグ 2 秒より十分短い）・各タスクが進む・Ruby は usb_lock を持ったまま眠らない・
// LAN はアプリ時間の中だけ・数える役の数が実際の回数と合う。
// わざと壊した版（実機で起きた誤り）も回し、試しがそれを見つけられることを確かめる:
//   (a) Ruby が待つとき 1 段だけ返して眠る（2 段に重なって持ったまま眠り、アプリと USB が止まった）
//   (b) tuh_task を 5ms で抜けさせない（列挙中の機器が答えないまま、知らせを積み直し続けて抜けず、アプリが走れなかった）
#include "mb_kernel.c"
#include "mb_prof.c"
#include "port_host.h"
#include <stdio.h>
#include <stdlib.h>

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("  NG  line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint32_t seed = 1;
static unsigned rnd(unsigned n) { seed = seed * 1103515245u + 12345u; return (seed >> 16) % n; }

// ---- 場面の決まり ----
#define FRAME_US     16683u                // 31kHz の 1 フレーム
#define WIN_START_US 15020u                // アプリ時間の窓の始め（ライン 453）
#define WIN_END_US   16200u                // 強制開始の期限（ライン 488）
static uint64_t T_END;                      // ここまで回す
static bool bad_ruby_unlock_once;          // (a)
static bool bad_no_tuh_break;              // (b)
static bool livelock_on;                    // tuh_task の回り方を起こすか（列挙中の機器が答えない）
static bool enum_sleep_on;                  // 列挙の 450ms の眠りを起こすか

// ---- usb_lock（src/input/usbhost.c と同じ）----
static mb_mutex_t usb_mtx;
static void usb_lock(void) {
#ifdef TASKS_TRACE
    const uint64_t t0 = sim_now();
    if (t0 < 300000u && mb_self() && strcmp(mb_self()->name, "usb")) printf("    %8.3f ms %-4s wants usb_lock (owner %s)\n", t0 / 1000.0, mb_self()->name, usb_mtx.owner ? usb_mtx.owner->name : "-");
#endif
    (void)mb_mutex_lock(&usb_mtx, MB_FOREVER);
#ifdef TASKS_TRACE
    if (t0 < 300000u && strcmp(mb_self()->name, "usb")) printf("    %8.3f ms %-4s got usb_lock\n", sim_now() / 1000.0, mb_self()->name);
#endif
}
static void usb_unlock(void) { (void)mb_mutex_unlock(&usb_mtx); }
static unsigned usb_unlock_all(void) {
    if (usb_mtx.owner != mb_self()) return 0;
    const unsigned n = usb_mtx.count;
    for (unsigned i = 0; i < n; i++) (void)mb_mutex_unlock(&usb_mtx);
    return n;
}
static void usb_relock(unsigned n) { for (unsigned i = 0; i < n; i++) usb_lock(); }

// ---- タスク ----
#define STK 1024
static uint32_t stk[8][STK / 4], prof_stk[STK / 4];
static mb_task_t t_app, t_usb, t_lan, t_ruby, t_uart, t_render, t_kill;
static mb_sem_t usb_kick, lan_go, lan_done, uart_sem, render_sem;

// 数える数
static uint64_t app_last_loop, app_max_gap, app_frame = UINT64_MAX;
static uint32_t app_loops, usb_runs, lan_runs, ruby_ops, uart_runs, render_runs, tuh_breaks, ctrl_aborts;
static bool in_app_window;                  // アプリが LAN を起こして待っている間
static uint32_t lan_outside_window, ruby_slept_holding;

static volatile bool io_done_flag, io_ready;  // Ruby の I/O（下の ruby_task）
// TinyUSB の知らせの列（模擬）。列挙中の機器が答えないと、つながりの知らせが積み直され続ける
static unsigned usb_events;                 // 列にある知らせの数
static bool enumerating;                    // 列挙中で、答えない機器を待っている
static uint64_t ctrl_since;                 // 答えない制御転送を出した時刻

static void tuh_task(uint64_t t0) {
    while (usb_events) {
        if (!bad_no_tuh_break && sim_now() - t0 > 5000u) { tuh_breaks++; return; }    // usbfix.c の tu_fifo_read の包み（5ms）
        if (sim_now() > T_END) return;                  // 模擬を終わらせるため（壊した版 (b) は、ここまで抜けない）
        usb_events--;
        sim_work(20);
        if (enumerating) usb_events++;      // つながりの知らせを積み直す（usbh.c の Defer Attach）
        if (enum_sleep_on && rnd(400) == 0) (void)mb_sleep_us(450000);   // 列挙の待ち（usb_lock を持ったまま眠る）
    }
}
static void usb_task(void *a) {
    (void)a;
    while (sim_now() < T_END) {
        (void)mb_sem_take(&usb_kick, 1000);
        usb_lock();
        usb_runs++; mb_prof_count();
        const uint64_t t0 = sim_now();
        const uint32_t br = tuh_breaks;
        tuh_task(t0);
        if (io_ready && !io_done_flag) io_done_flag = true;   // 完了の受け口（tuh_task の中で、Ruby の I/O が終わる）
        // 答えない制御転送を 2 秒で打ち切る見張り（usbwatch.c の ctrl_abort。tuh_task から戻ったあと）
        if (enumerating && sim_now() - ctrl_since > 2000000u) { enumerating = false; usb_events = 0; ctrl_aborts++; }
        sim_work(30);
        usb_unlock();
        if (tuh_breaks != br && !bad_no_tuh_break) (void)mb_sleep_us(2000);   // usbhost.c と同じ: 抜けさせたら少し眠る
    }
}

static void lan_task(void *a) {
    (void)a;
    while (sim_now() < T_END) {
        if (mb_sem_take(&lan_go, 20000) != MB_OK) continue;
        usb_lock();
        if (!in_app_window) lan_outside_window++;
        lan_runs++; mb_prof_count();
        sim_work(100 + rnd(400));
        usb_unlock();
        (void)mb_sem_give(&lan_done);
    }
}

static void app_task(void *a) {
    (void)a;
    usb_lock();
    while (sim_now() < T_END) {
        const uint64_t now = sim_now();
        if (app_loops && now - app_last_loop > app_max_gap) app_max_gap = now - app_last_loop;
        app_last_loop = now;
        app_loops++; mb_prof_count();
#ifdef TASKS_TRACE
        if (now - app_last_loop > 100000u || app_loops < 5) printf("  app loop at %.1f ms (gap %.1f ms)\n", now / 1000.0, (now - app_last_loop) / 1000.0);
#endif
        // video_wait_render_done: 手放して、次のフレームのアプリ時間の窓に入るまで眠る（idle hook は 100µs の眠り。1 フレームに 1 周）
        usb_unlock();
        for (;;) {
            const uint64_t t = sim_now(), f = t / FRAME_US, ph = t % FRAME_US;
            if (f != app_frame && ph >= WIN_START_US && ph < WIN_END_US) { app_frame = f; break; }
            (void)mb_sleep_us(100);
        }
        usb_lock();
        // アプリ時間: ファイラーの描き直しと、LAN（ecm_app_time_task: 手放して起こし、終わりを待つ）
        sim_work(50 + rnd(250));
        {
            const unsigned n = usb_unlock_all();
            in_app_window = true;
            (void)mb_sem_give(&lan_go);
            (void)mb_sem_take(&lan_done, 50000);
            in_app_window = false;
            usb_relock(n);
        }
        // 開始のあと: キー・遠隔コマンドなど
        sim_work(20 + rnd(80));
    }
    usb_unlock();
}

// Ruby: 計算と、入れ子の usb_lock の中のファイル操作。I/O は割り込みで終わる
static void io_isr(void *a) { (void)a; io_ready = true; mb_sem_give_isr(&usb_kick); }   // 機器が返した（USB の割り込み）。終わりは USB のタスクが受ける
static void rbfs_yield(void) {
    unsigned n;
    if (bad_ruby_unlock_once) { usb_unlock(); n = 1; }   // (a) 1 段だけ返す（壊した版）
    else n = usb_unlock_all();
    if (usb_mtx.owner == mb_self()) ruby_slept_holding++;
    (void)mb_sleep_us(1000);                            // app_yield_any（Ruby のタスクなら 1ms 眠る）
    usb_relock(n);
}
static void ruby_task(void *a) {
    (void)a;
    while (sim_now() < T_END) {
        sim_work(200 + rnd(3000));                      // VM の計算（割り込まれうる）
        mb_prof_count();
        usb_lock();                                     // rbfs の公開の口
        const bool nested = rnd(2) == 0;
        if (nested) usb_lock();                         // 口が中で別の口を呼ぶ（2 段に重なる）
        io_done_flag = false; io_ready = false;
        sim_at(sim_now() + 2000 + rnd(30000), io_isr, NULL);
        const uint64_t t0 = sim_now();
        while (!io_done_flag && sim_now() - t0 < 3000000u) rbfs_yield();
        if (nested) usb_unlock();
        usb_unlock();
        if (io_done_flag) ruby_ops++;
    }
}

static void uart_task(void *a) {
    (void)a;
    while (sim_now() < T_END) { if (mb_sem_take(&uart_sem, 100000) == MB_OK) { uart_runs++; mb_prof_count(); sim_work(15); } }
}
static void render_task(void *a) {
    (void)a;
    while (sim_now() < T_END) { if (mb_sem_take(&render_sem, 100000) == MB_OK) { render_runs++; mb_prof_count(); sim_work(60 + rnd(60)); } }
}
static void kill_task(void *a) {
    (void)a;
    while (sim_now() < T_END + 200000u) (void)mb_sleep_us(100000);
    mb_task_delete(&prof_tcb);
}

// 割り込み
static void usb_isr(void *a) { (void)a; mb_sem_give_isr(&usb_kick); if (sim_now() < T_END) sim_at(sim_now() + 200 + rnd(1800), usb_isr, NULL); }
static void uart_isr(void *a) { (void)a; mb_sem_give_isr(&uart_sem); if (sim_now() < T_END) sim_at(sim_now() + 1000 + rnd(9000), uart_isr, NULL); }
static void render_isr(void *a) { (void)a; mb_sem_give_isr(&render_sem); if (sim_now() < T_END) sim_at(sim_now() + 500 + rnd(4000), render_isr, NULL); }
static void attach_isr(void *a) {                       // 機器がつながる: 知らせを積む。livelock_on なら列挙中の機器が答えない
    (void)a;
    usb_events += 2 + rnd(4);
    if (livelock_on && !enumerating) { enumerating = true; ctrl_since = sim_now(); }
    mb_sem_give_isr(&usb_kick);
    if (sim_now() < T_END) sim_at(sim_now() + 300000 + rnd(1500000), attach_isr, NULL);
}

typedef struct { uint64_t max_gap; uint32_t loops, usb, lan, ruby, uart, render, breaks, aborts, lan_out, held, prof_app; } result_t;

static result_t run_scene(uint32_t s, uint64_t secs_us) {
    seed = s;
    sim_reset(); mb_init();
    memset(mb_prof, 0, sizeof *mb_prof); last_ksw = 0;
    mb_mutex_init(&usb_mtx, "usb");
    mb_sem_init(&usb_kick, 0, 1); mb_sem_init(&lan_go, 0, 1); mb_sem_init(&lan_done, 0, 1);
    mb_sem_init(&uart_sem, 0, 1); mb_sem_init(&render_sem, 0, 1);
    app_last_loop = app_max_gap = 0; app_frame = UINT64_MAX;
    app_loops = usb_runs = lan_runs = ruby_ops = uart_runs = render_runs = tuh_breaks = ctrl_aborts = 0;
    lan_outside_window = ruby_slept_holding = 0; in_app_window = false;
    usb_events = 0; enumerating = false;
    T_END = secs_us;
    mb_task_create(&t_render, "render", render_task, NULL, stk[0], STK, 0);
    mb_task_create(&t_lan, "lan", lan_task, NULL, stk[1], STK, 5);
    mb_task_create(&t_uart, "uart", uart_task, NULL, stk[2], STK, 6);
    mb_task_create(&t_usb, "usb", usb_task, NULL, stk[3], STK, 7);
    mb_task_create(&t_app, "app", app_task, NULL, stk[4], STK, 8);
    mb_task_create(&t_ruby, "ruby", ruby_task, NULL, stk[5], STK, 9);
    mb_task_create(&t_kill, "kill", kill_task, NULL, stk[6], STK, 2);
    mb_prof_start(1000000u, 1, prof_stk, STK);
    sim_at(100, usb_isr, NULL); sim_at(300, uart_isr, NULL); sim_at(700, render_isr, NULL); sim_at(5000, attach_isr, NULL);
    mb_start();
    if (app_loops && T_END > app_last_loop && T_END - app_last_loop > app_max_gap) app_max_gap = T_END - app_last_loop;   // 最後のループから終わりまで
    result_t r = { app_max_gap, app_loops, usb_runs, lan_runs, ruby_ops, uart_runs, render_runs, tuh_breaks, ctrl_aborts,
                   lan_outside_window, ruby_slept_holding, 0 };
    // 数える役: アプリの列の「自分で数えた回数」の合計
    for (unsigned c = 0; c < mb_prof->ntasks; c++)
        if (!strcmp(mb_prof->name[c], "app")) {
            const unsigned n = mb_prof->seq < MB_PROF_SLOTS ? mb_prof->seq : MB_PROF_SLOTS;
            for (unsigned k = 0; k < n; k++) r.prof_app += mb_prof->ent[k][c].count;
        }
    return r;
}

static void show(const char *what, const result_t *r) {
    printf("    %-34s app gap max %6.1f ms, loops %5u (prof %5u), usb %6u, lan %4u, ruby ops %4u, uart %4u, render %5u, tuh breaks %4u, ctrl aborts %u\n",
           what, (double)r->max_gap / 1000.0, (unsigned)r->loops, (unsigned)r->prof_app, (unsigned)r->usb, (unsigned)r->lan, (unsigned)r->ruby,
           (unsigned)r->uart, (unsigned)r->render, (unsigned)r->breaks, (unsigned)r->aborts);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("sgnano core1 tasks (app 8 / usb 7 / lan 5 / ruby 9 / uart 6 / render 0 / prof 1) with usb_lock\n");
    // 1. ふだん: 機器の出入りあり、列挙の眠りあり、ライブロックなし。20 通り x 8 秒
    printf("1. normal: devices attach now and then, enumeration sleeps of 450 ms, 20 seeds x 8 s\n");
    livelock_on = false; enum_sleep_on = true; bad_ruby_unlock_once = false; bad_no_tuh_break = false;
    uint64_t worst = 0;
    for (uint32_t k = 1; k <= 20; k++) {
        const result_t r = run_scene(k * 2654435761u, 8000000u);
        if (k <= 2) show("seed", &r);
        if (r.max_gap > worst) worst = r.max_gap;
        CHECK(r.max_gap < 1000000u, "seed %u: the app loop stopped for %.1f ms", k, (double)r.max_gap / 1000.0);
        CHECK(r.loops > 300, "seed %u: the app loop ran only %u times in 8 s", k, (unsigned)r.loops);
        CHECK(r.usb > 2000, "seed %u: the usb task ran only %u times", k, (unsigned)r.usb);
        CHECK(r.lan > 300, "seed %u: lan ran only %u times", k, (unsigned)r.lan);
        CHECK(r.ruby > 50, "seed %u: ruby finished only %u file operations", k, (unsigned)r.ruby);
        CHECK(r.uart > 100 && r.render > 500, "seed %u: uart %u / render %u starved", k, (unsigned)r.uart, (unsigned)r.render);
        CHECK(r.lan_out == 0, "seed %u: lan ran outside the app time %u times", k, (unsigned)r.lan_out);
        CHECK(r.held == 0, "seed %u: ruby slept holding usb_lock %u times", k, (unsigned)r.held);
        CHECK(r.prof_app + 70u >= r.loops && r.prof_app <= r.loops, "seed %u: prof counted the app %u times, the app looped %u", k, (unsigned)r.prof_app, (unsigned)r.loops);
    }
    printf("    worst app gap %.1f ms (the watchdog is 2000 ms)\n", (double)worst / 1000.0);

    // 2. 列挙中の機器が答えない（ライブロック）。tuh_task を 5ms で抜けさせ、抜けたら 2ms 眠るので、アプリは走り、2 秒で打ち切られる。
    //    【2026-10-23】50ms で抜けさせて眠らない版では、USB のタスクが低いタスクに順番を回さず、アプリが 2 秒止まった
    printf("2. a device being enumerated does not answer (the attach events go round), tuh_task is cut at 5 ms, 10 seeds x 8 s\n");
    livelock_on = true; enum_sleep_on = false;
    for (uint32_t k = 1; k <= 10; k++) {
        const result_t r = run_scene(k * 40503u + 7u, 8000000u);
        if (k == 1) show("seed", &r);
        CHECK(r.max_gap < 200000u, "seed %u: the app loop stopped for %.1f ms", k, (double)r.max_gap / 1000.0);
        CHECK(r.breaks > 0 && r.aborts > 0, "seed %u: tuh_task breaks %u, ctrl aborts %u", k, (unsigned)r.breaks, (unsigned)r.aborts);
        CHECK(r.ruby > 20, "seed %u: ruby finished only %u file operations", k, (unsigned)r.ruby);
    }

    // 3. 壊した版 (b): 抜けさせない -> アプリが走れない（試しがそれを見つけること）
    printf("3. broken on purpose (b): tuh_task is not cut -- the test must see the app starve\n");
    bad_no_tuh_break = true;
    {
        const result_t r = run_scene(12345u, 4000000u);
        show("no cut", &r);
        CHECK(r.max_gap > 1500000u, "the app loop gap was only %.1f ms (the starving was not seen)", (double)r.max_gap / 1000.0);
    }
    bad_no_tuh_break = false; livelock_on = false;

    // 4. 壊した版 (a): Ruby が 1 段だけ返して眠る -> 持ったまま眠り、アプリと USB が止まる
    printf("4. broken on purpose (a): ruby gives back one level only -- the test must see it sleep holding usb_lock\n");
    bad_ruby_unlock_once = true;
    {
        const result_t r = run_scene(777u, 4000000u);
        show("unlock once", &r);
        CHECK(r.held > 0, "ruby never slept holding usb_lock (the bug was not seen)");
        CHECK(r.max_gap > 500000u, "the app loop gap was only %.1f ms", (double)r.max_gap / 1000.0);
    }
    bad_ruby_unlock_once = false;

    printf("core1 tasks: %d checks, %s\n", checks, fails ? "NG" : "OK");
    return fails ? 1 : 0;
}
