// ホストの模擬器の口（port_host.c）
#pragma once
#include <stdint.h>
void     sim_reset(void);
void     sim_work(uint64_t us);                         // いまのタスクが us だけ計算する（その間に割り込みが起きうる）
void     sim_at(uint64_t at, void (*fn)(void *), void *arg);   // 時刻 at に外からの割り込みを起こす
uint64_t sim_now(void);
extern uint32_t sim_alarms_fired, sim_alarm_sets, sim_switches, sim_isrs;
