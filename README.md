# M33BEATOS

RP2350 (Cortex-M33) 専用のリアルタイム OS です。単独のファームとしても、pico-sdk を使うアプリの静的ライブラリとしても使えます。
1 コア構成でも、2 コア (SMP) で 1 つのカーネルを共有する構成でも動きます。

## 特徴

- 32 段の優先度、tickless（周期の割り込みなし、µs の 64 ビット時刻）
- ミューテックスの優先度貸し出し（鎖）と、プリエンプションを許可する優先度上限
- コンテキストの保存は 3 段: 整数 / 単精度 FP（遅延保存）/ DCP（倍精度の計算機構、使ったタスクだけ）
- PSPLIM によるスタックあふれの検出、POSIX 風のシグナル
- QMI の印（PSRAM フラグ）と関所: フラッシュ・PSRAM に触るタスクだけを止める区間
- タスクごとのプロファイル（切り替え回数・走った時間の環）
- 1 コア / SMP (2 コア): 両コアで 1 つのカーネルを共有し、タスクのコア固定 (`mb_task_set_affinity`) と IPI に対応

## 状態

- ホストの模擬器（ASan / UBSan つき、1 コアと 2 コア）と QEMU mps2-an505 の試しは成功しています。
- RP2350B2 (`weact_studio_rp2350b_core`) の実機で、1 コア構成のテスト (`rtos_test`) と SMP 構成のテスト (`rtos_smp_test`) を確認済みです（2026-12-17）。
- それ以外のボードは未確認です。RP2040 には対応していません。
- sgnano の `src/rtos/` から再整備し、SMP 対応を追加しました。

## 構成

| パス | 内容 |
|---|---|
| `include/m33beatos.h` | 公開 API |
| `include/pico_rtos_adapter.h` | pico-sdk のロックの差し替え（任意） |
| `src/mb_kernel.c` | カーネル（ターゲット固有でない部分） |
| `src/mb_prof.c` | プロファイル |
| `src/mb_port.h` | 移植の層の口 |
| `port/m33/` | Cortex-M33 共通（PendSV・SVC・UsageFault、FP / DCP の保存） |
| `port/rp2350/` | RP2350（時計・アラーム、例外の表、pico-sdk のロック） |
| `tests/host/` | ホストの模擬器とカーネルの試し |
| `tests/qemu/` | QEMU mps2-an505 での移植層の試し |
| `tests/rp2350/` | RP2350 実機の試し（1 コア構成） |
| `tests/rp2350_smp/` | RP2350 実機の試し（SMP、両コア） |
| `scripts/test_rtos.py` | ホストと QEMU の試しを回す |
| `docs/SPEC.md` | 仕様 |
| `docs/SMP.md` | SMP の仕様 |
| `docs/status.md` | 確認結果と経緯 |

## ビルドと試し

### ホストの模擬器と QEMU

```sh
python3 scripts/test_rtos.py
```

`arm-none-eabi-gcc` と QEMU は QEMU の段だけで使います。無い場合はその段を飛ばします。
QEMU は `build_tools/qemu` に取り出し、既存のものを使うときは `M33BEATOS_QEMU_DIR` で場所を指定できます。

### RP2350 実機向け（単独ビルド）

pico-sdk が必要です（`PICO_SDK_PATH` を設定）。Ninja を使う場合は次のようにします。

```sh
cmake -S . -B build -G Ninja -DPICO_BOARD=pico2 -DMB_TEST_UART_TX=0 -DMB_TEST_UART_RX=1
cmake --build build
```

`build/tests/rp2350/rtos_test.uf2` と `build/tests/rp2350_smp/rtos_smp_test.uf2` ができます。
ボードや UART は `-DPICO_BOARD=...` と `-DMB_TEST_UART=...`・`-DMB_TEST_UART_TX=...`・`-DMB_TEST_UART_RX=...`・`-DMB_TEST_BAUD=...` で変えられます。
`rtos_smp_test` は 10 秒後に `smp test: PASS` を出して停止します。

## ほかのプロジェクトから使う

`pico_sdk_init()` のあとで追加します。

```cmake
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../M33BEATOS m33beatos)
target_link_libraries(app m33beatos)
m33beatos_use_pico_locks(app)   # pico-sdk のロックの待ちを RTOS の眠りにする（任意）
```

## SMP の使い方（両コア）

```c
mb_init();
mb_task_create(&t, "usb", usb_task, NULL, stk, sizeof stk, 10);
mb_task_set_affinity(&t, MB_CORE1);          // 固定したいタスクだけ
mb_port_rp2350_init();                       // core0
multicore_launch_core1(core1_entry);         // core1_entry: mb_port_rp2350_init(); mb_start_secondary();
mb_start();
```

## ドキュメント

- [`docs/SPEC.md`](docs/SPEC.md) — カーネルの仕様（API、スケジューラ、優先度貸し出し、移植層）
- [`docs/SMP.md`](docs/SMP.md) — SMP の仕様
- [`docs/status.md`](docs/status.md) — 出どころ、構成、テスト結果と実機確認の記録

## ライセンス

MIT License。[`LICENSE`](LICENSE) を参照してください。
