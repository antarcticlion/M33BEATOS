# M33BEATOS 仕様

最終更新: 2026-12-17

## 1. 概要

M33BEATOS は RP2350 (Cortex-M33 ×2) 向けの小さなリアルタイム OS です。C11 の静的ライブラリとして提供し、単独のファームでも、pico-sdk を使うアプリケーションに組み込んでも使えます。1 コア構成と 2 コア SMP 構成に対応します（SMP の詳細は [SMP.md](SMP.md)）。

- 動的メモリ確保を使わない。タスク制御ブロック・ミューテックス・待ちのバッファは呼び出し側が用意する
- 32 段の優先度、tickless の 64 ビット µs 時計、タイムスライス
- ミューテックスの優先度貸し出し（鎖）と、プリエンプションを許可する優先度上限
- セマフォ・フラグ・固定長列、POSIX 風シグナル
- QMI（フラッシュ・PSRAM）の印と関所
- コンテキスト保存 3 段（整数・単精度 FP の遅延保存・DCP）と PSPLIM
- タスクのプロファイル

## 2. ビルド設定と定数

| マクロ | 既定 | 内容 |
|---|---|---|
| `MB_NCORES` | `1`（ヘッダ） | カーネルが状態を持つコア数。CMake の `m33beatos` は `2` を PUBLIC で定義する。1 コアのホスト模擬器は 1、2 コアの模擬器は 2 でビルドする |
| `MB_PRIOS` | `32` | 優先度の段数。0 がいちばん高い。`MB_PRIO_IDLE`（31）はアイドル専用 |
| `MB_PREEMPT_LIMIT_NONE` | `0xFF` | プリエンプションを許可する優先度上限を置かない |
| `MB_FOREVER` / `MB_NO_WAIT` | `-1` / `0` | 待ち時間の指定（無期限 / 待たない） |
| `MB_BASEPRI` | `0x20` | カーネルの排他で止める割り込みの優先度。これより高い割り込みからカーネルの関数を呼ばない |
| `MB_HAS_DCP` | `1` | DCP（コプロセッサ 4）の状態保存を行う。0 で保存を外す |
| `MB_IDLE_STACK` | `256` 語 | コアごとのアイドルタスクのスタック |
| `MB_ALARM_NUM_CORE0` / `_CORE1` | `0` / `1` | RP2350 の TIMER1 アラーム番号（コアごと） |
| `MB_ALARM_IRQ_PRIO` / `MB_IPI_IRQ_PRIO` | `0x40` | RP2350 のアラーム割り込み・コア間割り込みの優先度 |
| `MB_IPI_EXTERNAL` | `0` | 1 なら SIO_IRQ_BELL のハンドラをアプリが持ち、`mb_port_ipi_isr()` を呼ぶ |

戻り値は `MB_OK` (0) のほか、`MB_TIMEOUT` (-1)、`MB_ERR_PARAM` (-2)、`MB_ERR_STATE` (-3)、`MB_ERR_ISR` (-4)、`MB_ERR_DELETED` (-5)、`MB_ERR_NOMEM` (-6)、`MB_ERR_INTR` (-7) を使います。

## 3. 公開 API

公開ヘッダは `include/m33beatos.h` です。pico-sdk のロックを差し替える `include/pico_rtos_adapter.h` は任意で使います。

### 初期化・起動

| API | 内容 |
|---|---|
| `void mb_init(void)` | カーネルを初期化する。コアごとのアイドルタスクを作る。最初に 1 回呼ぶ |
| `void mb_start(void)` | 呼んだコアで最初のタスクへ切り替える。戻らない |
| `void mb_start_secondary(void)` | SMP でもう一方のコアを参加させて始める。戻らない |
| `void mb_port_rp2350_init(void)` | RP2350 の移植層を初期化する。参加するコアごとに `mb_start` / `mb_start_secondary` の前に呼ぶ |
| `unsigned mb_core_id(void)` | 呼んだコアの番号（`0 .. MB_NCORES-1`） |
| `mb_task_t *mb_self(void)` | いま走っているタスク。割り込み・起動前は NULL |
| `mb_task_t *mb_current(void)` | `MB_NCORES > 1` で、呼んだコアのいまのタスクを割り込みを一瞬止めて読む |
| `mb_task_t *mb_task_first(void)` | すべてのタスクの鎖の先頭 |
| `uint32_t mb_stack_unused(const mb_task_t *t)` | 塗りの残っているスタック量（バイト） |

### タスク

| API | 内容 |
|---|---|
| `int mb_task_create(mb_task_t *t, const char *name, void (*entry)(void *), void *arg, void *stack, uint32_t stack_size, unsigned prio)` | タスクを作って実行可能にする。スタックは 256 バイト以上、`prio < MB_PRIOS` |
| `void mb_task_exit(void)` | 自分を終える。タスクの関数から戻っても同じ。ミューテックスを持ったまま終わると panic |
| `int mb_task_delete(mb_task_t *t)` | ほかのタスクを消す。ミューテックスを持っていれば断る。ほかのコアで走っている場合は降りるまで待つ |
| `int mb_task_suspend(mb_task_t *t)` | タスクを止める。ミューテックスを持っている・待っている場合は断る |
| `int mb_task_resume(mb_task_t *t)` | 止めたタスクを再開する |
| `int mb_task_set_prio(mb_task_t *t, unsigned prio)` | 決めた優先度を変える。貸し出し分と上限を計算し直す |
| `int mb_task_set_preempt_limit(mb_task_t *t, unsigned limit, unsigned *old)` | プリエンプションを許可する優先度上限を設定する |
| `int mb_task_set_affinity(mb_task_t *t, uint32_t mask)` | SMP: 走ってよいコアのビットを設定する。`MB_CORE0` / `MB_CORE1` / `MB_CORE_ANY` |
| `uint32_t mb_task_get_affinity(const mb_task_t *t)` | affinity を返す |
| `void mb_task_set_slice_us(mb_task_t *t, uint32_t us)` | タスクごとのタイムスライス（0 で既定に戻す） |
| `void mb_set_slice_us(uint32_t us)` | 既定のタイムスライス（0 = 回さない） |
| `uint32_t mb_task_set_stack_limit(uint32_t limit)` | いまのタスクのスタック下限（PSPLIM）を替える |

### 時間

| API | 内容 |
|---|---|
| `uint64_t mb_now_us(void)` | 64 ビットの現在時刻（µs） |
| `int mb_sleep_us(int64_t us)` | 眠る。0 以下なら `mb_yield()`。シグナルで起きたら `MB_ERR_INTR` |
| `int mb_sleep_until(uint64_t at_us)` | 指定時刻まで眠る |
| `int mb_pause(void)` | シグナルが来るまで眠る |
| `void mb_yield(void)` | 同じ優先度のタスクへ順を回す。上限で待たせているタスクがいれば譲る |

割り込みの中（`mb_port_in_isr()`）や PRIMASK で割り込みを止めている間は眠れず、`MB_ERR_ISR` を返します（`mb_sleep_us` / `mb_pause` / ミューテックス / セマフォ / フラグ / 列 / 関所待ち）。

### ミューテックス・短い排他

| API | 内容 |
|---|---|
| `void mb_mutex_init(mb_mutex_t *m, const char *name)` | 初期化 |
| `int mb_mutex_lock(mb_mutex_t *m, int64_t timeout_us)` | 取得。同じタスクは重ねて取れる。待ちは優先度順 |
| `void mb_mutex_lock_always(mb_mutex_t *m)` | `MB_ERR_INTR` ならやり直す取れ方（ヘッダの inline） |
| `int mb_mutex_unlock(mb_mutex_t *m)` | 返す。持ち主だけが返せる。待ちがいればいちばん高いタスクへ直接手渡す |
| `uint32_t mb_lock(void)` / `void mb_unlock(uint32_t saved)` | カーネルロックを取る・返す短い排他。中で待たない |

### セマフォ・フラグ・列

| API | 内容 |
|---|---|
| `mb_sem_init` / `mb_sem_take` / `mb_sem_give` / `mb_sem_give_isr` | 上限付きセマフォ。待ちがいれば直接渡す |
| `mb_flags_init` / `mb_flags_wait` / `mb_flags_set` / `mb_flags_set_isr` / `mb_flags_clear` | ビットの待ち。`MB_FLAGS_ANY` / `MB_FLAGS_ALL` / `MB_FLAGS_CLEAR` |
| `mb_queue_init` / `mb_queue_send` / `mb_queue_send_isr` / `mb_queue_recv` | 固定長の項目を写して渡す列。両側で待てる。`*_isr` は待たない |

### シグナル

| API | 内容 |
|---|---|
| `int mb_kill(mb_task_t *t, int sig)` | シグナルを送る（タスク・割り込みから） |
| `int mb_signal(int sig, mb_sighandler_t h)` | いまのタスクの受け方（`MB_SIG_DFL` / `MB_SIG_IGN` / 関数） |
| `int mb_sigprocmask(int how, uint32_t set, uint32_t *old)` | 止めるシグナルの変更（`MB_SIG_BLOCK` / `UNBLOCK` / `SETMASK`） |
| `uint32_t mb_sigpending(void)` | 届いて未処理のシグナル |
| `int mb_sigwait(uint32_t set, int64_t timeout_us, int *sig)` | 指定のシグナルを同期で待つ |
| `void mb_sig_deliver(void)` | 届いているシグナルを処理する（移植層・タスクの中から） |

### QMI の印と関所

| API | 内容 |
|---|---|
| `void mb_task_set_qmi(mb_task_t *t, bool always)` | いつも印を付ける（bit1）。スタックが QMI の先なら作成時に自動で付く |
| `void mb_gate_clear_qmi_self(void)` | いまのタスクの一時印（bit0）を下ろす |
| `bool mb_gate_touched(void)` | MemManage から呼ぶ。閉じている間に印の無いタスクが触ったら印を付けて眠る |
| `bool mb_gate_close_isr(void)` | 関所を閉じる。すべての参加コアのいまのタスクに印が無ければ true |
| `void mb_gate_open_isr(void)` | 関所を開く。待っているタスクを起こして選び直す |
| `bool mb_gate_closed(void)` | 関所の状態 |
| `int mb_gate_wait(int64_t timeout_us)` | 関所が開くまで待つ |
| `void mb_gate_set_hook(void (*hook)(void))` | 両コアとも安全になったときに呼ぶフック |

### プロファイル

| API | 内容 |
|---|---|
| `int mb_prof_start(uint32_t period_us, unsigned prio, void *stack, uint32_t stack_size)` | 数える役のタスクを作る。`period_us` ごとに全タスクの回数・走った時間・状態を環へ書く |
| `void mb_prof_count(void)` | 呼んだタスクの回数を 1 つ数える（inline） |
| `void mb_prof_app_time(void)` | 実機で、数える役が取った写しを環へ書く（アプリ時間に呼ぶ） |
| `extern mb_prof_t *mb_prof` | 環とタスクの一覧（`MB_PROF_SLOTS=100`、`MB_PROF_TASKS=10`） |
| `extern volatile uint32_t mb_kernel_switches` | カーネル全体の切り替え回数 |

## 4. スケジューラ

- 実行できるタスクは優先度ごとの輪の列にあり、空でない優先度はビットの表で持つ。選ぶときはいちばん低いビット（最高の優先度）から探す。
- 高い優先度のタスクが実行できるようになれば、すぐにプリエンプションする。割り込みの中で起こしたときは割り込みを抜けたところ（PendSV）で切り替わる。
- 同じ優先度のタスクは到着順に並ぶ。タイムスライスは、そのコアで同じ優先度のほかのタスクが走れるときだけ回す。既定は 0（回さない）。
- タスクごとのスライスは `mb_task_set_slice_us()` で決める。上位のタスクに割り込まれて同じタスクへ戻ったときは、期限を付け直さず残りのスライスを使う（コアごとの `slice_task` / `slice_until`）。
- 同じ優先度のミューテックスの持ち主を待つときは、持ち主を列の先頭へ出して残りのスライスを渡す（`owner_run_next`）。
- **tickless**: 周期の割り込みは無い。アラームは「いまのコアのスライスの終わり」と「全体の時間切れの列のいちばん近い期限」の早い方にだけ張る（1 回きり）。時刻は 64 ビットの µs。
- 切り替えは PendSV（いちばん低い優先度）。カーネルの排他は BASEPRI（`MB_BASEPRI`、既定 `0x20`）。これより高い優先度の割り込み（値が小さい）からカーネルの関数を呼ばない。

### 4.1 プリエンプションを許可する優先度上限

`mb_task_set_preempt_limit(t, limit, &old)`。`t` が走っている間、優先度の値が `limit` より小さい（より高い）タスクにだけプリエンプションを許可します。

- `limit` は `t` の決めた優先度以下。`MB_PREEMPT_LIMIT_NONE` で外す（既定）。
- `limit` から `t` のいまの優先度までのタスクは、`t` が待つ・終わる・`mb_yield()` する・上限を緩めるまで待たされる。
- 上限を置いている間はタイムスライスを回さない。
- 上限より高いタスクにプリエンプションされたタスクは、その上限より高いタスクが居なくなったら、上限が待たせていたタスクより先に戻る（プリエンプションされたタスクの鎖。入れ子でもよい）。
- 優先度の貸し出しでいまの優先度が上がったときは、上限は「上限の値といまの優先度の高い方」で働く。

### 4.2 時間切れと割り込み

- 待ちの列は優先度の順、時間切れの列は期限の順。同じ期限は先に入れたものが先に処理される。
- アラームの割り込みは時間切れのタスクを起こし、スライスが切れていれば同じ優先度の列の末尾へ回して切り替える。
- 割り込みの中や PRIMASK で割り込みを止めている間は眠らない。眠ろうとすると `MB_ERR_ISR` を返す（PendSV が走れず列が壊れるのを防ぐ）。

## 5. ミューテックスと優先度貸し出し

- ミューテックスは持ち主だけが返せる。同じタスクが重ねて取れる（`count` を持つ）。持ったまま終わると panic する。
- 待ちの列は優先度の順。返すときは待ちのいちばん高いタスクへ直接手渡す。
- **優先度の貸し出し**: 持ち主のいまの優先度 = 決めた優先度と、持っている全ミューテックスの待ちのいちばん高い優先度の高い方。待っている先の持ち主へ順にたどる（鎖。深さ 16 まで。輪になった待ちでも止まらない）。時間切れ・タスクを消す・返す・待つのをやめる（シグナル）で計算し直して戻す。
- 持ち主がミューテックスを持っている間は、終わるシグナル（`SIGKILL` など）・`SIGSTOP` の処理を手放すまで待つ。手放したときに `mb_mutex_unlock()` からシグナル処理へ入る。
- 時間切れ付きで待てる（`MB_NO_WAIT` / µs / `MB_FOREVER`）。

## 6. ほかの同期

- セマフォ: 上限付きの数。待ちがいれば `mb_sem_give()` は待ちのいちばん高いタスクへ直接渡す。
- フラグ: ビットの集合。`MB_FLAGS_ANY` / `MB_FLAGS_ALL` / `MB_FLAGS_CLEAR` を指定して待つ。`mb_flags_set()` は条件を満たす待ちを起こす。
- 列: 決まった大きさの項目を `memcpy` で渡す。満杯なら送り側、空なら受け側が待つ。割り込みからは `mb_queue_send_isr()`（待たない。満杯なら `MB_TIMEOUT`）。
- これらの待ちも割り込みの中・PRIMASK 中は `MB_ERR_ISR` を返す。

## 7. シグナル

番号は 1〜31（`MB_SIGHUP` など POSIX に倣う。`MB_NSIG = 32`）。

- `mb_kill(t, sig)` で送る（タスクからも割り込みからも）。待っている・眠っているタスクはその待ちを `MB_ERR_INTR` で終えて起きる。走っているタスクは次にそのタスクへ切り替わるときに処理する（自分に送ったとき・止めていたものを外したときはその場で）。
- 受け方は `mb_signal(sig, h)`。`MB_SIG_DFL`（既定）、`MB_SIG_IGN`（捨てる）、関数。関数はタスクに 1 つで、番号で振り分ける。別の関数へ付け替えることはできない。
- `mb_sigprocmask()` で止められる。`SIGKILL`・`SIGSTOP` は止められず、受け方も変えられない。
- `mb_sigwait(set, timeout_us, &sig)` で同期して受け取れる。`mb_pause()` はシグナルが来るまで眠る。
- 既定の動き: `SIGKILL`・`SIGTERM`・`SIGINT` などはタスクを終わらせる。`SIGSTOP` は止める（`SIGCONT` または `mb_task_resume()` で戻る）。`SIGCHLD`・`SIGURG`・`SIGWINCH`・`SIGCONT`（止まっていないとき）は捨てる。
- ハンドラはタスクのスタックに枠を積んで呼ぶ。ハンドラの間はその番号を止める。移植層が切り替えのときに `mb_port_sig_inject()` で枠を積み、M33 では戻りの SVC 1 で元の続きへ戻る（ハンドラが DCP を使っても元の状態に戻す）。

## 8. QMI の印と関所

QMI（フラッシュ・PSRAM）に触るタスクを、関所が閉じている間だけ止めます。

- タスクの印 `qmi`: bit0 = 触った（自分から待つ・眠ると下ろす）、bit1 = いつも（`mb_task_set_qmi(t, true)`、またはスタックが QMI の先なら `mb_port_stack_qmi()` により作成時に付く）。
- 関所が閉じている間、`mb_kernel_pick()` は印の無いタスク（とアイドル）だけを優先度の順に選ぶ。スライスは回さず、プリエンプションの上限の鎖は見ない。
- `mb_gate_close_isr()`: いま走っているタスクに印が無ければ true。印のあるコアには選び直しを頼む。SMP では両コアとも印の無いタスクになるまで待つ。
- 切り替えで両コアとも印の無いタスクになったとき、`mb_gate_set_hook()` のフックを 1 回呼ぶ。
- `mb_gate_open_isr()`: 関所を開き、待っていたタスクを起きして選び直す。
- 閉じている間に印の無いタスクが QMI に触ると MemManage になる。受け口から `mb_gate_touched()` を呼ぶと、印を付けて関所が開くまで眠らせる（念のため 5ms の上限つき）。触った命令は開いてからやり直す。眠れない場所なら false を返す。
- `mb_gate_wait(timeout_us)` は関所が開くまで眠る。`mb_gate_closed()` で状態を調べられる。

## 9. コンテキスト保存と保護

| 段 | いつ | 何を保存するか |
|---|---|---|
| 1. 整数 | いつも | r4〜r11 と EXC_RETURN（PendSV）。r0〜r3・r12・lr・pc・xPSR はハードが積む |
| 2. 単精度 FP | タスクが浮動小数点を使ったときだけ | s16〜s31（PendSV）。s0〜s15・FPSCR はハードの遅延保存（FPCCR の ASPEN・LSPEN） |
| 3. DCP（CP4） | タスクが DCP を使ったときだけ | X・Y・EF の 6 語（`mb_task_t.dcp[6]`） |

- DCP の印: 印の無いタスクでは CPACR の CP4 を止めておく。初めて使うと UsageFault（NOCP）になり、印を付けて CP4 を許し、同じ命令からやり直す。印のあるタスクでまた NOCP なら本物の誤りとして扱う。
- タスクのスタック下限は PSPLIM に入れる（`mb_task_t.splim`、`mb_task_set_stack_limit()`）。あふれは UsageFault（STKOF）で捕まる。
- タスクのスタックは起動時に `MB_STACK_FILL`（`0xA5A5A5A5`）で塗り、`mb_stack_unused()` で残りを調べられる。

## 10. プロファイル

- `mb_prof_start(period_us, prio, stack, stack_size)` が数える役のタスクを作る。`MB_PROF_SLOTS = 100` 周期、`MB_PROF_TASKS = 10` 列ぶんの環を `mb_prof` に持つ。
- 各周期で、全タスクの「走り出した回数」「`mb_prof_count()` の回数」「走った割合（0.5% 単位、`MB_PROF_RUN_FULL = 200`）」「その時点の状態」と、カーネル全体の切り替え回数を書く。
- 実機（`PICO_ON_DEVICE`）では、数える役は SRAM に写しを取るだけで、環へ書くのは `mb_prof_app_time()` から行う。ホストではその場で書く。
- 数える役は高い優先度で時間で起きるため、ほかのタスクが固まっても止まる直前まで記録が残る。

## 11. SMP

1 コア構成と 2 コア SMP 構成を同じカーネルで扱います。SMP のスケジューリング、カーネルロック、IPI、RP2350 移植層の詳細は [SMP.md](SMP.md) を参照してください。

- タスクは `affinity`（走ってよいコアのビット。既定は `MB_CORE_ANY`）と `on_core`（いま走っている・切り替え中のコア。無ければ -1）を持つ。
- 実行可能なタスクはコアで共有する 1 つの列にあり、各コアは自分の affinity に合い、ほかのコアで走っていないタスクから選ぶ。
- `mb_task_set_affinity()` で固定できる。走っているコアが外れたタスクは追い出される。
- コア間の切り替えの依頼は SIO の doorbell（IPI）で行う。1 コアだけを参加させる構成でも同じ API で動く（詳細は SMP.md）。

## 12. 移植層と RP2350

カーネルは `src/mb_port.h` の移植層だけを使います。

| 移植層の関数 | 内容 |
|---|---|
| `mb_port_irq_save` / `mb_port_irq_restore` | カーネルの排他（BASEPRI。SMP ではコア間スピンロックも取る。入れ子可） |
| `mb_port_pend_switch` | PendSV を立てる |
| `mb_port_ipi` / `mb_port_ipi_isr` | SMP: ほかのコアへ切り替えを頼む / IPI の受け口 |
| `mb_port_relax` | ほかのコアを待つ間の一息（弱いシンボル、既定期間は何もしない） |
| `mb_port_irq_mask` / `mb_port_irq_unmask` / `mb_port_irqs_masked` | 現在のタスクを安全に読む・眠れるかの判定 |
| `mb_port_in_isr` / `mb_port_core` | 割り込みの中か / 呼んだコアの番号 |
| `mb_port_now_us` / `mb_port_alarm_set` / `mb_port_alarm_cancel` | 64 ビットの µs 時刻と 1 回きりのアラーム |
| `mb_port_task_init` / `mb_port_start` / `mb_port_idle` / `mb_port_set_stack_limit` | 最初のスタック・起動・アイドル・PSPLIM |
| `mb_port_sig_inject` | シグナルを処理する枠をタスクのスタックに積む |

### Cortex-M33 共通（`port/m33/`）

- `mb_port_m33.c`: BASEPRI による排他（`MB_BASEPRI`）、PendSV の要求、PRIMASK の読み書き、PSPLIM、アイドルの `wfi`、シグナル枠の注入と SVC 1 での復帰、最初のスタックの作成、ベクタ設定と起動。
- `mb_port_m33.S`: PendSV（整数・単精度 FP・DCP の保存と復元）、SVC（最初の起動とシグナル復帰）、UsageFault（DCP の初回 NOCP の印付けと PSPLIM の STKOF 処理）。
- スタックはタスクごとに呼び出し側が用意する。アイドルのタスクはコアごとに 1 つ。

### RP2350（`port/rp2350/`）

- 時計は TIMER1 の 64 ビット値（µs）。アラームは TIMER1 のアラーム 0 / 1 をコアごとに使う（`MB_ALARM_NUM_CORE0/CORE1` で変更可）。遠い期限は 2^30 µs で頭打ちにし、早く起きたらカーネルが張り直す。
- 参加するコアごとに `mb_port_rp2350_init()` を呼ぶ。例外の表の写し（`core_vectors[2][128]`、512 バイト境界）を作って VTOR を差し替え、PendSV・SVC・UsageFault と、そのコアのアラーム・IPI のハンドラを入れる。
- SMP（`MB_NCORES > 1`）では SIO の doorbell を `multicore_doorbell_claim_unused(0x3, true)` で取り、`MB_IPI_EXTERNAL=0` なら SIO_IRQ_BELL に専用ハンドラ `mb_port_ipi_isr` を各コアの写しの表へ入れる。アプリが SIO_IRQ_BELL を持つ場合は `MB_IPI_EXTERNAL=1` にして、アプリのハンドラから `mb_port_ipi_isr()` を呼ぶ。
- 弱いシンボル `mb_crash_note` は異常終了の記録用にアプリが差し替えられる。`mb_port_fault` は既定で panic し、`mb_port_fault_recover` / `mb_fault_resume_pc` でタスクを続けさせる口も用意する。

### pico-sdk のロック差し替え（`include/pico_rtos_adapter.h`）

`PICO_CONFIG_RTOS_ADAPTER_HEADER` にこのヘッダを指定し、`m33beatos_use_pico_locks(target)` を付けると、pico-sdk のロックの持ち主をタスクの単位にし、タスクの待ちを RTOS の眠り（20µs）にする。割り込みの中・割り込みを止めている間・参加していないコアでは従来どおり `__wfe` で待つ。

## 13. 試験とビルド

- ホストの模擬器と QEMU の試験: `python3 scripts/test_rtos.py`
  - ホスト模擬器（ucontext と仮想の時計、ASan / UBSan つき）: 1 コアの場面・乱数の混ぜ・タスクの取り合い（`tests/host/test_kernel.c`、`test_tasks.c`）、2 コアの SMP 試験（`test_smp.c`、`MB_NCORES=2`）
  - QEMU mps2-an505: 本物の例外・PendSV・SVC・UsageFault・遅延保存・PSPLIM・アラーム（`tests/qemu/test_m33.c`、`port_an505.c`）
- RP2350 の実機試験ファーム: `tests/rp2350/`（1 コア構成、`rtos_test`）と `tests/rp2350_smp/`（SMP、両コア、`rtos_smp_test`）。
- ビルド方法と生成物は [README](../README.md) を参照。
