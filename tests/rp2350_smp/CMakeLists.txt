# M33BEATOS SMP の実機の試し（2026-11-28）。トップの CMakeLists.txt から入る。m33beatos ライブラリをリンクする。
# 結果は UART（MB_TEST_UART_* は tests/rp2350 と共通の設定）
add_executable(rtos_smp_test main.c)
target_compile_definitions(rtos_smp_test PRIVATE
    PICO_DEFAULT_UART=${MB_TEST_UART} PICO_DEFAULT_UART_TX_PIN=${MB_TEST_UART_TX}
    PICO_DEFAULT_UART_RX_PIN=${MB_TEST_UART_RX} PICO_DEFAULT_UART_BAUD_RATE=${MB_TEST_BAUD})
target_compile_options(rtos_smp_test PRIVATE -Wall -Wextra)
target_link_libraries(rtos_smp_test m33beatos pico_stdlib pico_multicore)
m33beatos_use_pico_locks(rtos_smp_test)
pico_enable_stdio_uart(rtos_smp_test 1)
pico_enable_stdio_usb(rtos_smp_test 0)
pico_set_binary_type(rtos_smp_test copy_to_ram)
pico_add_extra_outputs(rtos_smp_test)
