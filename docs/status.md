# M33BEATOS 確認結果と経緯

このファイルは旧 README の詳細メモ（出どころ・構成・ビルド・確認結果）を保存したものです。
概要は [README](../README.md) を参照してください。

RP2350 (Cortex-M33) 専用のリアルタイム OS。

- 32 段の優先度、tickless (周期の割り込みなし、µs の 64 ビット時刻)
- ミューテックスの優先度の貸し出し (鎖)、プリエンプションを許可する優先度上限
- コンテキストの保存は 3 段: 整数 / 単精度 FP (遅延保存) / DCP (倍精度の計算機構、使ったタスクだけ)
- PSPLIM によるスタックあふれの検出、POSIX 風のシグナル
- QMI の印 (PSRAM フラグ) と関所: フラッシュ・PSRAM に触るタスクだけを止める区間を作れる
- プロファイル (タスクごとの切り替え回数・走った時間の環)

## 出どころと状態
- 2026-11-28: sgnano の `src/rtos/` (コミット 2daee1a、sgnano の core1 で実働しているもの) から再整備した。

- 2026-12-16: sgnano の現在の `src/rtos/` からバックポート出来る修正を反映した:
  2026-12-04 の監査修正（H2-7 シグナル復帰の `sig_injected`、H2-8 `mb_mutex_lock_always`、H2-9 STOP の順序）と、
  2026-12-13 のタイムスライス修正（割り込まれて戻ったら残りのスライスを使う、`mb_task_set_slice_us`、同じ優先度のミューテックス持ち主を先に走らせる）。
  SMP 版では `slice_task` / `slice_until` をコアごとに持つ。ホスト・QEMU の試しと単独ビルドで確認（実機は未確認）。
- SMP (両コアで 1 つのカーネル) に対応した。設計は [docs/SMP.md](SMP.md)。
  AMP/SMP 対応版は、後で sgnano へバックポートする。
- 使っているプロジェクト: sgnano (core1、バックポート前の版)。

## 構成
| パス | 内容 |
|---|---|
| `include/m33beatos.h` | 公開 API |
| `include/pico_rtos_adapter.h` | pico-sdk のロックの差し替え (任意) |
| `src/mb_kernel.c` | カーネル (機械に依らない) |
| `src/mb_prof.c` | プロファイル |
| `src/mb_port.h` | 移植の層の口 |
| `port/m33/` | Cortex-M33 共通 (PendSV・SVC・UsageFault、FP / DCP の保存) |
| `port/rp2350/` | RP2350 (TIMER1 の時計とアラーム、例外の表の写し、pico-sdk のロック) |
| `tests/host/` | ホストの模擬器 (ucontext と仮想の時計) とカーネルの試し |
| `tests/qemu/` | QEMU mps2-an505 での移植の層の試し |
| `tests/rp2350/` | 実機の試しのファーム (core1 だけ) |
| `tests/rp2350_smp/` | 実機の試しのファーム (SMP、両コア) |
| `scripts/test_rtos.py` | ホストと QEMU の試しを回す |
| `docs/SPEC.md` | sgnano での仕様書 (写し) |
| `docs/SMP.md` | SMP 化の設計 |

## ビルドと試し
```sh
# ホストの模擬器 + QEMU (QEMU は build_tools/qemu に apt-get download で取り出す。M33BEATOS_QEMU_DIR で既存の物を指せる)
python3 scripts/test_rtos.py

# 実機の試しのファーム
cmake -S . -B build -G Ninja -DPICO_BOARD=pico2 -DMB_TEST_UART_TX=0 -DMB_TEST_UART_RX=1 && ninja -C build
#   -> build/tests/rp2350/rtos_test.uf2 (結果は UART 921600bps)
```

ほかのプロジェクトから使う (`pico_sdk_init()` のあと):
```cmake
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../M33BEATOS m33beatos)
target_link_libraries(app m33beatos)
m33beatos_use_pico_locks(app)   # 任意
```

## 2026-11-28 の確認結果 (SMP の S1〜S3 のあと)
- ホストの模擬器 (1 コア): 7,099,540 checks OK (ASan / UBSan つき)、タスクの取り合いの試しも OK
- ホストの模擬器 (2 コア、SMP): 1,513,782 checks OK (ASan / UBSan つき)
- QEMU mps2-an505: `m33 port: OK`
- 単独ビルド (pico2): `libm33beatos.a`・`rtos_test.uf2` (core1 だけ、sgnano の形)・`rtos_smp_test.uf2` (両コア)、警告 0
- 実機: 未確認

## 2026-12-16 の確認結果 (sgnano の監査修正・スライス修正のバックポート後)
- ホストの模擬器 (1 コア): 7,131,403 checks OK (ASan / UBSan つき)、タスクの取り合いの試し 213 checks OK
- ホストの模擬器 (2 コア、SMP): 1,525,376 checks OK (ASan / UBSan つき)
- QEMU mps2-an505: `m33 port: OK`
- 単独ビルド (pico2): `rtos_test.elf`・`rtos_smp_test.elf`、警告 0 (`cmake --build build`)
- 実機: 未確認

## 2026-12-17 実機確認結果 (RP2350B2、`weact_studio_rp2350b_core`、UART0 GP44/45 921600)
- ビルド: `-DPICO_BOARD=weact_studio_rp2350b_core -DMB_TEST_UART=0 -DMB_TEST_UART_TX=44 -DMB_TEST_UART_RX=45 -DMB_TEST_BAUD=921600`
- `tests/rp2350/rtos_test`: `m33 port: OK`、`[rtos] test end, code 0`（整数・FP 遅延保存・優先度貸し出し・スライス 200us/20us・DCP・シグナル・PSPLIM すべて実機で OK）
- `tests/rp2350_smp/rtos_smp_test`: 初回は SIO_IRQ_BELL の割り込みで UsageFault INVSTATE（PC=0, task=pin0）。共有ハンドラ `irq_add_shared_handler` のスロットを両コアが共有していたのが原因（2 コア目の登録で 1 コア目の入口スロットが非先頭形に書き換わる）。`mb_port_rp2350_init` を各コアの表への `irq_set_exclusive_handler` に変更して PASS。
  - 10 秒: pin0 = core0 のみ 36,300 回、pin1 = core1 のみ 36,317 回、mig moves 1,721・bad 0、pingpong 72,564 回（avg 24us、max 1422us）、`smp test: PASS`
- SMP のテストファームは 10 秒後に `smp test: PASS` を出して停止（`wfi`）する

## SMP の使い方 (両コア)
```c
mb_init();
mb_task_create(&t, "usb", usb_task, NULL, stk, sizeof stk, 10);
mb_task_set_affinity(&t, MB_CORE1);          // 固定したいタスクだけ
mb_port_rp2350_init();                       // core0
multicore_launch_core1(core1_entry);         // core1_entry: mb_port_rp2350_init(); mb_start_secondary();
mb_start();
```
