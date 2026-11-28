// ホストの模擬器・2 コア版の口（port_host_smp.c）
#pragma once
#include <stdbool.h>
#include <stdint.h>
void     smp_reset(uint32_t seed);
void     smp_set_core_entry(unsigned core, void (*entry)(void));   // core を起こす（entry の中で mb_start_secondary）
void     sim_work(uint64_t us);                         // いまのコアのいまのタスクが us だけ計算する
void     sim_at_core(unsigned core, uint64_t at, void (*fn)(void *), void *arg);   // core の時刻 at に割り込み
uint64_t smp_now(void);
bool     smp_pending(unsigned core);                    // そのコアは切り替えを頼まれている・割り込みの中・ロックの中（不変の条件を見ない）
bool     smp_booted(unsigned core);
extern uint32_t smp_alarms_fired, smp_switches[], smp_ipis, smp_core_swaps;
extern void (*smp_hook)(void);                          // コアを入れ替える区切りごとに呼ぶ
