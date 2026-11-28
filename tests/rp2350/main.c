// M33BEATOS の実機の試し（2026-10-17）。sgnano とは別の小さなファーム。core0 は UART を用意して core1 を起こし、あとは眠る。
// core1 で M33BEATOS を起こし、QEMU と同じ試し（scripts/qemu_rtos/test_m33.c）と、実機の DCP の試しを走らせる。結果は UART（921600）へ
#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "hardware/structs/scb.h"
#include "m33beatos.h"
#include <stdio.h>

extern int m33_test_main(void);
extern void mb_port_rp2350_init(void);
extern int qemu_fails;
volatile int qemu_expect_stkof, qemu_expect_undef, qemu_undef_seen;

void qputs(const char *s) { printf("%s", s); }
void __attribute__((noreturn)) qexit(int code) {
    printf("[rtos] test end, code %d\n", code);
    for (;;) __asm volatile ("wfi");
}
void __attribute__((noreturn)) mb_port_fault(uint32_t exc_return, uint32_t msp, uint32_t psp) {
    const uint32_t cfsr = scb_hw->cfsr;
    if (qemu_expect_stkof && (cfsr & (1u << 20))) {
        qputs("  OK  stack overflow caught by PSPLIM (UsageFault STKOF)\n");
        qputs(qemu_fails ? "m33 port: NG\n" : "m33 port: OK\n");
        qexit(qemu_fails ? 1 : 0);
    }
    printf("FAULT cfsr=%08lx exc_return=%08lx msp=%08lx psp=%08lx task=%s\n", (unsigned long)cfsr, (unsigned long)exc_return,
           (unsigned long)msp, (unsigned long)psp, mb_cur ? mb_cur->name : "-");
    qexit(4);
}

static void core1_entry(void) {
    mb_port_rp2350_init();
    m33_test_main();
}

int main(void) {
    stdio_init_all();
    sleep_ms(500);
    printf("\n[rtos] M33BEATOS hardware test (core1), DCP save %s\n", MB_HAS_DCP ? "on" : "OFF (the DCP test must fail)");
    multicore_launch_core1(core1_entry);
    for (;;) __wfi();
}
