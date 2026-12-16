// M33BEATOS（2026-10-17）: sgnano の core1 で動く自作のリアルタイム OS。設計は SPEC_m33beatos.md。
// - 優先度は 0（最上位）〜 MB_PRIOS-1（いちばん下はアイドルのタスク専用）。同じ優先度は到着順、決めた時間で順番に回す（タイムスライス）
// - tickless: 周期の割り込みは無い。いちばん近い期限（時間切れ・スライスの終わり）にだけアラームを張る
// - ミューテックスは「優先度の貸し出し」（持ち主に、待っているいちばん高いタスクの優先度を一時的に貸す。持ち主が別のミューテックスを
//   待っていれば、その持ち主へも順に貸す）。入れ子の取得（同じタスクが何度も取る）もできる
// - コンテキストの保存は 3 段: 整数のレジスタ（いつも）、単精度の浮動小数点（タスクが使ったときだけ。ハードの遅延保存）、
//   倍精度の計算機構 DCP（タスクが使ったときだけ。初めて使ったときの UsageFault で印を付ける）
// - 割り込みから使えるのは *_isr の付いた関数と mb_now_us だけ（待たない）
#ifndef SGNANO_RTOS_M33BEATOS_H
#define SGNANO_RTOS_M33BEATOS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// SMP（2026-11-28、docs/SMP.md）: カーネルの状態を持つコアの数（RP2350 は 2。ホストの模擬器・QEMU は 1）。
// ライブラリとアプリで同じ値にする（CMake の m33beatos が PUBLIC で渡す）
#ifndef MB_NCORES
#define MB_NCORES       1u
#endif

#define MB_PRIOS        32u
#define MB_PRIO_IDLE    (MB_PRIOS - 1u)
#define MB_PREEMPT_LIMIT_NONE 0xFFu  // プリエンプションを許可する優先度上限を置かない（いまの優先度より高いタスクならプリエンプションする）
#define MB_FOREVER      (-1)            // 待ちの時間: いつまでも
#define MB_NO_WAIT      0               // 待ちの時間: 待たない

// 戻り値
enum { MB_OK = 0, MB_TIMEOUT = -1, MB_ERR_PARAM = -2, MB_ERR_STATE = -3, MB_ERR_ISR = -4, MB_ERR_DELETED = -5, MB_ERR_NOMEM = -6, MB_ERR_INTR = -7 };   // INTR = シグナルで待ちが終わった（2026-10-31）

typedef struct mb_link { struct mb_link *prev, *next; } mb_link_t;
typedef struct { mb_link_t head; } mb_waitq_t;          // 優先度の順（同じなら到着順）に並ぶ待ちの列

struct mb_mutex;
typedef struct mb_task mb_task_t;

// タスク。**先頭の 4 つの置き場はアセンブリ（mb_port_m33.S）が決まった位置で読み書きする**（並べ替えない）
struct mb_task {
    uint32_t       *sp;                 // +0  切り替えたときのスタックの位置
    uint32_t        splim;              // +4  スタックの下限（PSPLIM）
    uint32_t        cop;                // +8  bit0 = DCP を使った、bit1 = DCP の状態を保存してある
    uint32_t        dcp[6];             // +12 DCP の状態（X・Y・EF、各 64 ビット）
    mb_link_t       link;               // 実行できる列か、待ちの列
    mb_link_t       tlink;              // 時間切れの列（期限の順）
    uint64_t        wake_at;            // 時間切れの時刻（µs）
    uint8_t         base_prio, prio;    // 決めた優先度・いまの優先度（貸し出しで上がる）
    uint8_t         state;              // MB_T_*
    uint8_t         suspended;
    uint8_t         preempt_limit;      // プリエンプションを許可する優先度上限（MB_PREEMPT_LIMIT_NONE か、決めた優先度以下の値）
    uint8_t         preempted;          // 上限を置いたまま、上限より高いタスクにプリエンプションされた（pre_next の鎖にいる）
    mb_waitq_t     *waitq;              // 待っている列（無ければ NULL）
    struct mb_mutex *owned;             // 持っているミューテックスの鎖
    struct mb_mutex *want;              // 待っているミューテックス（貸し出しをたどる）
    int32_t         wait_rc;            // 待ちの結果（MB_OK / MB_TIMEOUT / ...）
    uint32_t        wait_bits, wait_mode;   // フラグの待ち: 欲しいビット・方式、結果のビット
    void           *wait_msg;           // 列の待ち: 受け取り先・送る中身
    const char     *name;
    void           *stack;
    uint32_t        stack_size;
    void          (*entry)(void *);
    void           *arg;
    uint32_t        slice_us;           // 同じ優先度のタスクがいるとき、1 回に走れる時間（0 = 既定）
    uint64_t        run_us;             // 走った時間の合計
    uint32_t        switches;           // 切り替えて走り出した回数
    mb_task_t      *pre_next;           // プリエンプションされたタスクの鎖（新しい順）
    mb_task_t      *all_next;           // すべてのタスクの鎖
    uintptr_t       port[2];            // 移植の層が使う（ホストの模擬器の文脈など）
    uint32_t        prof_count;         // タスクが自分で数える回数（ループの周回など。mb_prof_count、2026-10-23）
    uint8_t         qmi;                // QMI（フラッシュ・PSRAM）の印（2026-10-31）: bit0 = 触った（自分から待つと下ろす）、bit1 = いつも（スタックが PSRAM など）
    uint8_t         sig_active;         // シグナルのハンドラを呼んでいる（重ねて積まない）
    uint8_t         sig_injected;       // 移植の層が枠を積んで mb_sig_deliver を走らせている（戻りの svc 1 で sig_active を下ろす。2026-12-04、監査 H2-7）
    uint32_t        sig_pend, sig_mask; // シグナル（2026-10-31）: 届いて未処理・止めている（bit n = 番号 n）
    uint32_t        sig_catch, sig_ign; // 関数で受ける・捨てる（どちらでもなければ既定の動き）
    void          (*sig_handler)(int sig);   // 受ける関数（タスクに 1 つ。番号で振り分ける）
    uintptr_t       sig_ret;            // 移植の層が使う（ハンドラから戻る先のスタックなど）
    uint8_t         affinity;           // SMP（2026-11-28）: 走ってよいコア（bit n = core n。MB_CORE_*）
    int8_t          on_core;            // SMP: いま走っている・切り替え中のコア（-1 = どこでも走っていない）
};

#define MB_CORE0    0x1u
#define MB_CORE1    0x2u
#define MB_CORE_ANY ((1u << MB_NCORES) - 1u)

enum { MB_T_READY = 1, MB_T_BLOCKED, MB_T_SLEEP, MB_T_DEAD };

// 誤り（UsageFault の STKOF など）が起きたタスクを続けさせる先（2026-11-07）。移植の層が止まる前に聞く。0 = 止まる（既定、弱いシンボル）。
// 返した関数は、そのタスクのスタックの下限の少し上から、引数に CFSR を受けて走る（戻ってはいけない）。SGX がプログラムを終わらせるのに使う
uintptr_t mb_fault_resume_pc(mb_task_t *t, uint32_t cfsr);

typedef struct mb_mutex {
    mb_task_t       *owner;
    uint32_t         count;             // 入れ子の数
    mb_waitq_t       q;
    struct mb_mutex *next_owned;        // 持ち主の持っているミューテックスの鎖
    const char      *name;
} mb_mutex_t;

typedef struct { uint32_t count, max; mb_waitq_t q; } mb_sem_t;

#define MB_FLAGS_ANY    0u              // どれかのビットが立てば
#define MB_FLAGS_ALL    1u              // 全部のビットが立てば
#define MB_FLAGS_CLEAR  2u              // 起きたら、待っていたビットを下ろす
typedef struct { uint32_t bits; mb_waitq_t q; } mb_flags_t;

typedef struct {
    uint8_t   *buf;
    uint32_t   item, cap, head, count;  // 1 つの大きさ・入る数・先頭・入っている数
    mb_waitq_t rq, sq;                  // 受け取り待ち・送り待ち
} mb_queue_t;

// ---- 起動 ----
void      mb_init(void);                // カーネルの初期化（アイドルのタスクを作る）
void      mb_start(void);               // 呼んだコアで最初のタスクへ切り替える。戻らない
void      mb_start_secondary(void);
void      mb_port_rp2350_init(void);    // RP2350: 参加するコアごとに、mb_start / mb_start_secondary の前に呼ぶ（例外の表・アラーム・IPI）
void      mb_port_ipi_isr(void);        // RP2350（MB_IPI_EXTERNAL=1）: SIO_IRQ_BELL を専有するアプリが、そのハンドラから呼ぶ     // SMP: もう一方のコアも参加させる（そのコアから、mb_start のあとで呼ぶ）。戻らない
// ---- タスク ----
int       mb_task_create(mb_task_t *t, const char *name, void (*entry)(void *), void *arg,
                         void *stack, uint32_t stack_size, unsigned prio);
void      mb_task_exit(void);           // 自分を終える（タスクの関数から戻っても同じ）
int       mb_task_delete(mb_task_t *t); // ほかのタスクを消す（ミューテックスを持っていれば断る）
int       mb_task_suspend(mb_task_t *t); // タスクを止める（ミューテックスを持っている・待っていれば断る。2026-11-23）
int       mb_task_resume(mb_task_t *t);
int       mb_task_set_prio(mb_task_t *t, unsigned prio);   // 決めた優先度を変える（貸し出しはそのまま）
// SMP（2026-11-28）: 走ってよいコア（MB_CORE0 / MB_CORE1 / MB_CORE_ANY）。既定は MB_CORE_ANY。いま走っているコアが外れたら追い出す
int       mb_task_set_affinity(mb_task_t *t, uint32_t mask);
uint32_t  mb_task_get_affinity(const mb_task_t *t);
// プリエンプションを許可する優先度上限: t が走っている間、優先度の値が limit より小さい（より高い）タスクにだけプリエンプションを許可する。
// limit から t のいまの優先度までのタスクは、t が待つ・終わる・mb_yield するまで待たされる。上限を置いている間はタイムスライスも回さない。
// limit は t の決めた優先度以下（MB_PREEMPT_LIMIT_NONE で外す）。old に前の値を返す（NULL 可）。貸し出しで優先度が上がれば、上限はいまの優先度まで下がって働く
int       mb_task_set_preempt_limit(mb_task_t *t, unsigned limit, unsigned *old);
mb_task_t *mb_self(void);
// 関所（2026-10-31）: 閉じている間、カーネルは QMI の印（qmi）の無いタスク（とアイドル）だけを選ぶ。sgnano では、core0 が FB を PSRAM から
// 取る間 QMI（フラッシュ・PSRAM）に触るタスクを走らせないのに使う（以前は core1 を割り込みの中で空回りさせていた）。
// 印は自動: 閉じている間に印の無いタスクが触ると MPU が止め、mb_gate_touched が印を付けて開くまで眠らせる。自分から待つ・眠ると下ろす。
// スタックが PSRAM のタスクは mb_task_set_qmi(t, true) でいつもの印（切り替えでスタックを積むだけで触る）。
// close / open は割り込み（カーネルを呼べる優先度）から。close は、いまのタスクに印が無ければ true（もう安全）、あれば切り替えを頼んで false。
// 切り替えで印の無いタスクを選んだときは、前のタスクの保存のあとで hook を呼ぶ（安全になった知らせ）
void      mb_task_set_qmi(mb_task_t *t, bool always);
void      mb_gate_clear_qmi_self(void);  // いまのタスクの一時 QMI 印（bit0）を下ろす（SRAM 完結の計算に入る直前に呼ぶ）
bool      mb_gate_touched(void);         // MemManage から（いまのタスクが触った）: 印を付けて開くまで眠らせたら true（戻ると切り替わる）。眠れない所なら false
bool      mb_gate_close_isr(void);
void      mb_gate_open_isr(void);
bool      mb_gate_closed(void);
// 関所が開くまで眠って待つ（タスクから。閉じていなければすぐ戻る。MB_OK / MB_TIMEOUT。2026-10-31）
int       mb_gate_wait(int64_t timeout_us);
void      mb_gate_set_hook(void (*hook)(void));
// ---- シグナル（2026-10-31、POSIX に倣う）----
// 番号 1〜31。送る: mb_kill（タスクからも割り込みからも）。受け方: mb_signal（MB_SIG_DFL 既定・MB_SIG_IGN 捨てる・関数）。関数はタスクに 1 つで、
// 番号で振り分ける（ほかの関数をつなぐと MB_ERR_STATE）。止める: mb_sigprocmask（KILL・STOP は止められない）。同期で受ける: mb_sigwait。
// 届き方: 待っている・眠っているタスクはその待ちを MB_ERR_INTR で終えて起きる。走っているタスクは、次にそのタスクへ切り替わるとき（自分に送ったならその場で）
// ハンドラを呼ぶ枠をスタックに積み、ハンドラが戻ると元の続きへ（計算だけのループにも届く）。ハンドラの間はその番号を止める。
// ハンドラはどこで割り込まれても安全な仕事だけ（印を立てる・mb_* を呼ぶ）にすること。
// 既定: KILL・TERM・INT・USR1・USR2・ALRM・HUP・QUIT・ABRT・PIPE ほかは終わる、STOP は止まる（ミューテックスを持っている間は手放すまで待つ。2026-11-23）、
// CONT は再開（送ったときに。止まっていなければ何もしない。まだ届いていない STOP は捨てる）、CHLD・URG・WINCH は捨てる
enum { MB_SIGHUP = 1, MB_SIGINT = 2, MB_SIGQUIT = 3, MB_SIGABRT = 6, MB_SIGKILL = 9, MB_SIGUSR1 = 10, MB_SIGUSR2 = 12, MB_SIGPIPE = 13,
       MB_SIGALRM = 14, MB_SIGTERM = 15, MB_SIGCHLD = 17, MB_SIGCONT = 18, MB_SIGSTOP = 19, MB_SIGURG = 23, MB_SIGWINCH = 28, MB_NSIG = 32 };
enum { MB_SIG_BLOCK = 0, MB_SIG_UNBLOCK = 1, MB_SIG_SETMASK = 2 };
typedef void (*mb_sighandler_t)(int sig);
#define MB_SIG_DFL ((mb_sighandler_t)0)
#define MB_SIG_IGN ((mb_sighandler_t)(uintptr_t)1)   // POSIX の SIG_IGN と同じく、関数でない印の値
#define MB_SIGBIT(n) (1u << (n))
int       mb_kill(mb_task_t *t, int sig);                    // MB_OK / MB_ERR_PARAM / MB_ERR_STATE（終わったタスク）
int       mb_signal(int sig, mb_sighandler_t h);             // いまのタスクの受け方
int       mb_sigprocmask(int how, uint32_t set, uint32_t *old);
uint32_t  mb_sigpending(void);
int       mb_sigwait(uint32_t set, int64_t timeout_us, int *sig);   // set のどれかが届くまで待つ（届いていれば取ってすぐ戻る）。MB_OK / MB_TIMEOUT / MB_ERR_INTR
void      mb_sig_deliver(void);                              // 移植の層から（タスクの中で、届いているシグナルを処理する）
uint32_t  mb_task_set_stack_limit(uint32_t limit);   // いまのタスクのスタックの下限を替える（前の値を返す）
void      mb_yield(void);
int       mb_sleep_us(int64_t us);         // シグナルで起きたら MB_ERR_INTR（0 以下は譲るだけ）
int       mb_pause(void);                  // シグナルが来るまで眠る（POSIX の pause。2026-10-31）
int       mb_sleep_until(uint64_t at_us);
uint64_t  mb_now_us(void);
void      mb_set_slice_us(uint32_t us); // 既定のタイムスライス（0 = 回さない）
// タスクごとのタイムスライス（0 = 既定）。同じ優先度に CPU を使い切るタスクが
// いても、ほかのタスクが走れるように（2026-12-13）
void      mb_task_set_slice_us(mb_task_t *t, uint32_t us);
// ---- 短い排他（割り込みも止める。中で待たない）----
uint32_t  mb_lock(void);
void      mb_unlock(uint32_t saved);
// ---- ミューテックス ----
void      mb_mutex_init(mb_mutex_t *m, const char *name);
int       mb_mutex_lock(mb_mutex_t *m, int64_t timeout_us);
// 【2026-12-04、監査 H2-8】いつまでも待って必ず取る（シグナルの MB_ERR_INTR では取れていないので
// やり直す）。戻り値を見ずに mb_mutex_lock(m, MB_FOREVER) を呼んでいた所はこれにする
static inline void mb_mutex_lock_always(mb_mutex_t *m) {
    while (mb_mutex_lock(m, MB_FOREVER) == MB_ERR_INTR) {
    }
}
int       mb_mutex_unlock(mb_mutex_t *m);
// ---- セマフォ ----
void      mb_sem_init(mb_sem_t *s, uint32_t count, uint32_t max);
int       mb_sem_take(mb_sem_t *s, int64_t timeout_us);
int       mb_sem_give(mb_sem_t *s);
int       mb_sem_give_isr(mb_sem_t *s);
// ---- フラグ ----
void      mb_flags_init(mb_flags_t *f);
int       mb_flags_wait(mb_flags_t *f, uint32_t bits, uint32_t mode, int64_t timeout_us, uint32_t *got);
void      mb_flags_set(mb_flags_t *f, uint32_t bits);
void      mb_flags_set_isr(mb_flags_t *f, uint32_t bits);
void      mb_flags_clear(mb_flags_t *f, uint32_t bits);
// ---- 列（決まった大きさの中身を写して渡す）----
void      mb_queue_init(mb_queue_t *q, void *buf, uint32_t item, uint32_t cap);
int       mb_queue_send(mb_queue_t *q, const void *msg, int64_t timeout_us);
int       mb_queue_recv(mb_queue_t *q, void *msg, int64_t timeout_us);
int       mb_queue_send_isr(mb_queue_t *q, const void *msg);
// ---- 調べ ----
mb_task_t *mb_task_first(void);         // すべてのタスク（all_next でたどる）
uint32_t  mb_stack_unused(const mb_task_t *t);   // スタックの使っていない量（塗った模様が残っている分）
// 移植の層から呼ぶ（アプリは呼ばない）
mb_task_t *mb_kernel_pick(void);        // 切り替えの処理（PendSV）: 次に走るタスクを決めて返す（割り込みを止めて呼ぶ）
void      mb_kernel_alarm(void);        // アラームの割り込みから
extern mb_task_t *volatile mb_cur_core[MB_NCORES];   // コアごとのいま走っているタスク（アセンブリは CPUID で引く）
unsigned  mb_core_id(void);             // 呼んだコアの番号（0 .. MB_NCORES-1）
#if MB_NCORES > 1
// 呼んだコアでいま走っているタスク。タスクの中で「コアの番号を読む -> そのコアの欄を読む」の間に別のコアへ移されると
// 別のタスクを読んでしまうので、割り込みを一瞬止めて読む（mb_current）。値として読むだけ（カーネルは中で mb_cur_core に書く）
mb_task_t *mb_current(void);
#define mb_cur (mb_current())
#else
#define mb_cur (mb_cur_core[0])
#endif

// ---- プロファイル（2026-10-23）----
// 数える役のタスク（mb_prof_start）が単位時間（初めは 1 秒）ごとに起き、各タスクのその間の「走り出した回数」「自分で数えた回数」
// 「走った時間」と、その時点の状態を環（MB_PROF_SLOTS 件）に書く。デッドロック・飢えの切り分けと、あとで作るタスクマネージャのため。
// 数える役は高い優先度で時間で起きるので、ほかのタスクが固まっても止まる直前まで残る。SWD からも読めるよう mb_prof は番地の決まった変数
#define MB_PROF_SLOTS   100u                // 単位時間の数（環）
#define MB_PROF_TASKS   10u                 // 数えるタスクの数（作られた順に列を決める。それより多いタスクは数えない）
#define MB_PROF_RUN_FULL 200u               // run_q の満点（単位時間を全部走った = 200、0.5% 単位）
typedef struct {
    uint16_t switches;                      // その単位時間に走り出した回数（65535 で頭打ち）
    uint16_t count;                         // その単位時間に mb_prof_count した回数（同）
    uint8_t  run_q;                         // 走った時間（0..MB_PROF_RUN_FULL）
    uint8_t  state;                         // 書いた時点の状態（MB_T_*）。bit7 = 止められている（suspended）
} mb_prof_ent_t;
typedef struct {
    volatile uint32_t period_us;            // 単位時間（書き換えれば次から効く）
    volatile uint32_t seq;                  // 書いた単位時間の数（通し番号。最新は ent[(seq - 1) % MB_PROF_SLOTS]）
    uint32_t ntasks;                        // 列の数
    const mb_task_t *task[MB_PROF_TASKS];   // 列のタスク
    char     name[MB_PROF_TASKS][8];        // 列のタスクの名前（先頭 7 文字）
    uint8_t  prio[MB_PROF_TASKS];           // 決めた優先度
    uint32_t t_us[MB_PROF_SLOTS];           // 書いた時刻（起動からの µs の下位 32 ビット）
    uint16_t kswitch[MB_PROF_SLOTS];        // その単位時間のカーネル全体の切り替えの回数
    mb_prof_ent_t ent[MB_PROF_SLOTS][MB_PROF_TASKS];
} mb_prof_t;
extern mb_prof_t *mb_prof;   // 実機は PSRAM（2026-10-30。SRAM を空ける）。触るのはアプリ時間だけ（2026-10-31、mb_prof_app_time）。ホストは静的な変数
extern volatile uint32_t mb_kernel_switches;   // カーネル全体の切り替えの回数（通算）
// 数える役のタスクを作る（RTOS が動いてから 1 回）。stack は呼び手が用意する（SRAM。数える役は割り込みを止めて短く書くだけ）
int  mb_prof_start(uint32_t period_us, unsigned prio, void *stack, uint32_t stack_size);
// 実機: 写しを環（PSRAM）へ書く。アプリ時間に呼ぶ（2026-10-31。数える役は SRAM の写しを取るだけ）。ホストでは何もしない
void mb_prof_app_time(void);
// 呼んだタスクの回数を 1 つ数える（タスクのループの周回など）
static inline void mb_prof_count(void) { mb_task_t *t = mb_self(); if (t) t->prof_count++; }

#endif
