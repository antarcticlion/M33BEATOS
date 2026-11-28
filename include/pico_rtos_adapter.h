// pico-sdk のロック（mutex・semaphore・stdio の printf の排他など）を M33BEATOS のタスクに合わせる（2026-10-23）。
// CMakeLists.txt が PICO_CONFIG_RTOS_ADAPTER_HEADER でこのファイルを指す（SDK の pico/lock_core.h が取り込む）。
//
// SDK の既定は「持ち主 = コアの番号」「待つ = __wfe」で、同じ core1 の 2 つのタスクが取り合うと、持ち主を見分けられず、
// 高いタスクが __wfe で空回りする間、持っている低いタスクに順番が回らない。core1 にアプリ・USB・Ruby のタスクが並んで printf を
// 呼ぶようになったので（2026-10-23）、持ち主をタスクの単位にし、core1 のタスクの待ちは RTOS の眠りにする。core0 は今までどおり
#ifndef SGNANO_PICO_RTOS_ADAPTER_H
#define SGNANO_PICO_RTOS_ADAPTER_H

#ifndef __ASSEMBLER__                     // SDK のアセンブラのファイルからも取り込まれる
#include <stdbool.h>
#include <stdint.h>

#define lock_owner_id_t int32_t
#define LOCK_INVALID_OWNER_ID ((lock_owner_id_t)-1)

int32_t sg_lock_owner_id(void);                    // core0 = 0、core1 の割り込み・RTOS の前 = 1、core1 のタスク = そのタスク（番地）
void    sg_lock_wait(void);                        // core1 のタスクなら短く眠る、ほかは __wfe
bool    sg_lock_wait_until(uint64_t until_us);     // 同じ。時間切れなら true（best_effort_wfe_or_timeout と同じ向き）

#define lock_get_caller_owner_id() ((lock_owner_id_t)sg_lock_owner_id())
#define lock_is_owner_id_valid(id) ((id) >= 0)
#define lock_internal_spin_unlock_with_wait(lock, save) (spin_unlock((lock)->spin_lock, save), sg_lock_wait())
#define lock_internal_spin_unlock_with_best_effort_wait_or_timeout(lock, save, until) ({ \
    spin_unlock((lock)->spin_lock, save);                                                \
    sg_lock_wait_until(to_us_since_boot(until));                                         \
})

#endif // __ASSEMBLER__
#endif
