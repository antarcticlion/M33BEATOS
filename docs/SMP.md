# M33BEATOS SMP 仕様

最終更新: 2026-12-17

## 1. 概要

M33BEATOS は RP2350 の 2 コア (Cortex-M33 ×2) で 1 つのカーネルを共有する SMP 構成に対応しています。同じソースで 1 コア構成も動きます。

- SMP 構成: 2 コアともカーネルに参加し、1 つの実行可能キューを共有する。タスクはどちらのコアでも走り、affinity で走るコアを制限できる。
- 1 コア構成: 参加するコアは 1 つだけ。もう一方のコアはカーネルを初期化・起動しない。1 コアのホスト模擬器（`MB_NCORES=1`）と、両コアのうち片方だけが参加する RP2350 構成の両方がある。
- RP2350 は 2 コア固定で、3 コア以上は扱わない。

`MB_NCORES` はカーネルが状態を持つコアの数です。ヘッダの既定は 1、CMake の `m33beatos` ライブラリは `MB_NCORES=2` を PUBLIC で定義します。2 コアのホスト試験も `MB_NCORES=2` でビルドします。

実際にカーネルに参加するコアは、そのコアで `mb_port_rp2350_init()` を呼んでから `mb_start()` または `mb_start_secondary()` を呼んだコアです。参加するコアの集合は `started_mask` で持っています。片方のコアだけが `mb_start()` を呼べば、そのコアだけでカーネルが動きます。

## 2. スケジューリング

- 実行可能なタスクは 1 つの共通キュー（優先度ごとの輪とビットの表）にあり、両コアが共有する。走っているタスクもキューに残っている。
- タスクは `affinity`（走ってよいコアのビット: bit0 = core0、bit1 = core1。既定は `MB_CORE_ANY`）と `on_core`（いま走っている・切り替え中のコア。無ければ -1）を持つ。
- コア c が選べるタスクは、`affinity` に c を含み、`on_core` が -1 か c のタスク。コア c はその中から優先度がいちばん高いタスクを選ぶ。同じ優先度の中は到着順で、タイムスライスで順に回す。
- タスクが実行できるようになったとき（`make_ready()` → `place()`）は、参加しているコアのうち次の条件で置き場所を決める。
  1. タスクの affinity にコアが含まれ、関所が閉じていれば QMI の印の無いタスクであること
  2. そのコアのいまのタスクの「プリエンプションを許可する優先度上限」より、タスクの優先度が高いこと
  3. 複数のコアが当てはまるときは、いま走っているタスクの優先度がいちばん低いコア（同じなら自分のコア）を選ぶ
- 選んだコアが自分のコアなら PendSV、ほかのコアなら IPI で選び直しを頼む。どのコアも条件に当てはまらないとき、同じ優先度のタスクが走っているコアがあれば、そのコアのスライスを始める。
- 公平性の不変条件: 落ち着いた状態では、走っていない実行可能なタスク T と T が走れる参加コア k について、T の優先度はコア k の走っているタスクの優先度上限より高いか、同じ優先度の並びにいる。
- タスクが切り替わったあと（`after_pick()`）、ほかのコアに選び直しが必要なタスクが残っていれば、そのコアへ IPI を送る。
- タイムスライスはコアごとに持つ（`slice_task` / `slice_until`）。同じ優先度のタスクがそのコアで走れるときだけ回す。上位のタスクに割り込まれて同じタスクへ戻ったときは、残りのスライスを使う。
- プリエンプションを許可する優先度上限で待たされているタスクの鎖（`pre_top`）もコアごとに持つ。

## 3. カーネルの排他

- カーネルの排他は `mb_port_irq_save()` / `mb_port_irq_restore()` で行う。これは BASEPRI を `MB_BASEPRI`（既定 `0x20`）まで上げ、同じコアでの入れ子を数え、`MB_NCORES > 1` では最初の 1 回だけコア間のスピンロックを取る。
- RP2350 のスピンロックは pico-sdk の `PICO_SPINLOCK_ID_OS1` を使う（`spin_lock_unsafe_blocking` / `spin_unlock_unsafe`）。BASEPRI により、カーネルの排他中は同じコアの割り込みが入れ替わらない。
- 割り込みから呼ぶ `*_isr` 系（`mb_sem_give_isr`、`mb_flags_set_isr`、`mb_queue_send_isr`、`mb_gate_close_isr`、`mb_gate_open_isr`、`mb_kill` など）も同じカーネルロックを取る。ロックの中では待たない。
- 割り込みの中や PRIMASK で割り込みを止めている間は眠れない。待つ関数は待たずに `MB_ERR_ISR` を返す（`cant_block()`）。
- カーネルのロックを持つ区間は短く保つ。重い処理はロックの外で行う。

## 4. コアごとの状態と共有する状態

コアごとに持つ状態（`mb_core_t core_st[MB_NCORES]`）:

- いまのタスク: `mb_cur_core[k]`（`mb_cur` マクロは呼んだコアの分を引く）
- タイムスライス: `slice_end`、`slice_task`、`slice_until`
- 最後の切り替え時刻: `last_switch_us`
- プリエンプションを許可する優先度上限で待たされている鎖: `pre_top`
- `yielding`

全体で共有する状態:

- 優先度ごとの実行可能キュー `ready[]` とビットの表 `ready_map`
- 時間切れの列 `timeouts`
- すべてのタスクの鎖 `all_tasks`
- 参加しているコアの集合 `started_mask`
- 関所の状態と、関所が開くのを待つ列

`mb_cur_core` はアセンブリ（PendSV）からも読む。PendSV / SVC / UsageFault は RP2350 の SIO CPUID（`0xD0000000`）でコア番号を読み、`mb_cur_core[コア]` を引く。C 側で `mb_cur` を読むとき、`MB_NCORES > 1` では `mb_current()` が PRIMASK を一瞬止めて読む（コア番号を読んでからタスクを読む間に別のコアへ移されると、別のタスクを読むため）。カーネルの中で `mb_cur_core` に書くときはロックを持っている。

アイドルタスクはコアごとに 1 つあり、そのコアの affinity に固定されている。

## 5. 切り替え (PendSV)

1. PendSV は前のタスクのレジスタを積む。
   - 整数: r4〜r11 と EXC_RETURN
   - 単精度 FP: EXC_RETURN の bit4 が 0（そのタスクが FP を使った）なら s16〜s31。s0〜s15・FPSCR はハードの遅延保存（`vstmdb` を実行するとハードが先に保存する）
   - DCP: タスクの印（`cop` の bit0）があれば X・Y・EF の 6 語を保存する（`MB_HAS_DCP=1`）
2. BASEPRI を上げて `mb_kernel_pick()` を呼ぶ。ここで前のタスクの `on_core` を -1 にし、次のタスクを選ぶ。前のタスクが実行可能なままなら、ほかのコアが選べるようになる。選んだら次のタスクの `on_core = c` を立てる。ほかのコアに選び直しが必要なら IPI を送る。
3. 次のタスクの印に合わせて CPACR の CP4（DCP）を許可・禁止し、`dcp[6]` に保存してあれば DCP の状態を戻す。PSPLIM に次のタスクの `splim` を入れ、r4〜r11・EXC_RETURN、必要なら s16〜s31 を戻して復帰する。

前のタスクの保存が終わってから `on_core` を外すので、保存中のタスクをもう一方のコアが拾うことはない。

## 6. 時間とアラーム

- 時計は TIMER1 の 64 ビット値（µs）。`mb_port_now_us()` は上位・下位を整合して読む。
- アラームはコアごとに 1 本。既定は core0 = TIMER1 アラーム 0、core1 = TIMER1 アラーム 1（`MB_ALARM_NUM_CORE0` / `MB_ALARM_NUM_CORE1` で変更できる）。TIMER1 の比較レジスタは下位 32 ビットなので、遠い期限は 2^30 µs で頭打ちにし、早く起きたらカーネルが張り直す。
- 各コアは「自分のスライスの終わり」と「全体の時間切れの列のいちばん近い期限」の早い方にアラームを張る。
- 時間切れの列は全体で共有し、アラームの処理はカーネルロックの中で列から外すので、両コアのアラームから同じ期限が 2 回処理されることはない。
- 割り込みの優先度は `MB_ALARM_IRQ_PRIO`（既定 `0x40`）。カーネルの排他（`MB_BASEPRI = 0x20`）で止まる優先度にする。

## 7. コア間の割り込み (IPI)

- SIO の doorbell を `multicore_doorbell_claim_unused(0x3, true)` で取る。`mb_port_ipi(core)` は相手コアの doorbell を鳴らす。
- 既定（`MB_IPI_EXTERNAL=0`）では、`mb_port_rp2350_init()` が各コアの例外の表の写しへ `mb_port_ipi_isr` を専用ハンドラとして入れる（`irq_set_exclusive_handler(SIO_IRQ_BELL, ...)`）。優先度は `MB_IPI_IRQ_PRIO`（既定 `0x40`）。
  - 共有ハンドラ（`irq_add_shared_handler`）は使わない。共有ハンドラのスロット列は全コア共通で、2 コア目が登録すると 1 コア目の入口スロットを書き換えてしまうため。
- `MB_IPI_EXTERNAL=1` では SIO_IRQ_BELL のハンドラをアプリが持ち、そのハンドラから `mb_port_ipi_isr()` を呼ぶ。
- 受け取ったコアの `mb_port_ipi_isr()` は自分の doorbell を下ろし、PendSV を立てる。次のタスクの選択は PendSV の中の `mb_kernel_pick()` で行う。
- IPI を送る場面:
  - ほかのコアで、より高い優先度のタスクが走れるようになった
  - 走っているタスクの優先度・affinity が変わった、シグナルが届いた
  - タスクの削除・一時停止、関所の開閉で既存のタスクを降ろす・選び直す

## 8. SMP 向け API

| API / マクロ | 内容 |
|---|---|
| `int mb_task_set_affinity(mb_task_t *t, uint32_t mask)` | 走ってよいコアのビットを設定する。走っているコアが外れたら IPI で追い出す |
| `uint32_t mb_task_get_affinity(const mb_task_t *t)` | affinity を返す（NULL ならいまのタスク） |
| `MB_CORE0` / `MB_CORE1` / `MB_CORE_ANY` | affinity の値（`MB_CORE_ANY = (1u << MB_NCORES) - 1u`） |
| `unsigned mb_core_id(void)` | 呼んだコアの番号 |
| `mb_task_t *mb_current(void)` | `MB_NCORES > 1` のとき、割り込みを一瞬止めて読んだいまのタスク |
| `void mb_start_secondary(void)` | もう一方のコアでカーネルを参加させて始める（そのコアで `mb_port_rp2350_init()` のあとで呼ぶ。戻らない） |
| `void mb_port_rp2350_init(void)` | 参加するコアごとに、`mb_start` / `mb_start_secondary` の前に呼ぶ |

- `mb_task_create()` が作るタスクの affinity の既定は `MB_CORE_ANY`。固定したいタスクは `mb_task_set_affinity()` で設定する。
- `mb_task_delete()` / `mb_task_suspend()` は、対象がほかのコアで走っているとき、IPI で降ろしてから戻る（待つ間は `mb_port_relax()`）。
- ミューテックスの優先度貸し出し・タイムスライス・シグナル・関所は SMP でも動く。ロック・アラーム・タスクの状態は上記のとおりコアごと・全体で共有する。

## 9. QMI の印と関所 (SMP)

QMI は両コアで共有するフラグ（フラッシュ・PSRAM）なので、関所を閉じると参加している両コアに効く。

- 関所が閉じている間、各コアは QMI の印の無いタスク（とアイドル）だけを選ぶ。スライスは回さない。
- `mb_gate_close_isr()` は関所を閉じ、参加している各コアのいまのタスクを調べる。印のあるタスクが走っているコアがあれば選び直しを頼み、false を返す。すべてのコアで印の無いタスクなら true を返す。
- `mb_gate_open_isr()` は関所を開き、関所の待ち列のタスクを起こして、参加している各コアに選び直しを頼む。
- 両コアとも印の無いタスクになったとき、`mb_gate_set_hook()` のフックを 1 回呼ぶ。
- 印の無いタスクが閉じている間に QMI に触ると MemManage になる。`mb_gate_touched()` が印を付けて関所の待ち列で眠らせる（上限 5ms）。開いたあと、触った命令からやり直す。
- `mb_task_set_qmi(t, true)` はいつもの印（bit1）を付ける。スタックが QMI の先（RP2350 では `0x1xxxxxxx`）なら、作成時に自動で付く。

## 10. RP2350 の初期化と起動

### 2 コア (SMP)

```c
/* core0 */
mb_init();
mb_task_create(&t, "usb", usb_task, NULL, stk, sizeof stk, 10);
mb_task_set_affinity(&t, MB_CORE1);
mb_port_rp2350_init();
multicore_launch_core1(core1_entry);   /* core1_entry で mb_port_rp2350_init() のあと mb_start_secondary() */
mb_start();

/* core1 */
void core1_entry(void) {
    mb_port_rp2350_init();
    mb_start_secondary();
}
```

### 1 コア

参加するコアだけで `mb_port_rp2350_init()` を呼び、`mb_start()` を呼ぶ。もう一方のコアを参加させない構成では、そのコアの例外の表・アラーム・割り込みにカーネルは触れない。例えば core1 だけを参加させる場合は、core1 で `mb_port_rp2350_init()` を呼んでから `mb_start()` を呼び、core0 ではカーネルを初期化・起動しない。

`mb_port_rp2350_init()` は次の処理をそのコアに対して行う。

- 現在の例外の表を写し（`core_vectors[2][128]`、512 バイト境界）、PendSV・SVC・UsageFault の入口を差し替えて VTOR を写しへ向ける
- そのコアの TIMER1 アラームを止め、割り込みを有効にして `alarm_irq` を専用ハンドラとして登録する
- doorbell をまだ取っていなければ取る
- `MB_IPI_EXTERNAL=0` なら SIO_IRQ_BELL に `mb_port_ipi_isr` を専用ハンドラとして登録する

## 11. 確認状況

- ホストの模擬器（`MB_NCORES=1` と `MB_NCORES=2`、ASan / UBSan つき）と QEMU mps2-an505 の試験が通る（`python3 scripts/test_rtos.py`）。
- 実機 RP2350B2 (`weact_studio_rp2350b_core`) で、1 コア構成の `rtos_test` と SMP 構成の `rtos_smp_test` を確認済み（2026-12-17）。`rtos_smp_test` は 10 秒後に `smp test: PASS` を出して停止する。
- 1 コア構成の試験（`rtos_test`）は core1 だけを参加させ、core0 は UART の準備だけでカーネルを起動しない。
