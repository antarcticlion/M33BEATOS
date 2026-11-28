# M33BEATOS の実機の試し (2026-10-17、sgnano から移した)。トップの CMakeLists.txt から入る。
# カーネルと移植の層をこのターゲットで直接コンパイルする (-DMB_HAS_DCP=0 で DCP の保存を外した版を作り、試しが失敗するのを確かめるため)。
#   cmake -S . -B build -G Ninja -DPICO_BOARD=<board> -DMB_TEST_UART_TX=<pin> -DMB_TEST_UART_RX=<pin> && ninja -C build
# 結果は UART (既定 921600bps)
set(MB_HAS_DCP 1 CACHE STRING "save the DCP state in PendSV")
set(MB_TEST_UART 0 CACHE STRING "UART for the test output")
set(MB_TEST_UART_TX 0 CACHE STRING "UART TX pin")
set(MB_TEST_UART_RX 1 CACHE STRING "UART RX pin")
set(MB_TEST_BAUD 921600 CACHE STRING "UART baud rate")

add_executable(rtos_test main.c ${M33BEATOS_DIR}/tests/qemu/test_m33.c
    ${M33BEATOS_DIR}/src/mb_kernel.c ${M33BEATOS_DIR}/port/m33/mb_port_m33.c ${M33BEATOS_DIR}/port/m33/mb_port_m33.S
    ${M33BEATOS_DIR}/port/rp2350/mb_port_rp2350.c)
target_include_directories(rtos_test PRIVATE ${M33BEATOS_DIR}/include ${M33BEATOS_DIR}/src)
target_compile_definitions(rtos_test PRIVATE MB_NCORES=2 MB_HAS_DCP=${MB_HAS_DCP} MB_REAL_DCP=1
    PICO_DEFAULT_UART=${MB_TEST_UART} PICO_DEFAULT_UART_TX_PIN=${MB_TEST_UART_TX}
    PICO_DEFAULT_UART_RX_PIN=${MB_TEST_UART_RX} PICO_DEFAULT_UART_BAUD_RATE=${MB_TEST_BAUD})
set_source_files_properties(${M33BEATOS_DIR}/tests/qemu/test_m33.c PROPERTIES COMPILE_DEFINITIONS "main=m33_test_main")
target_compile_options(rtos_test PRIVATE -Wall -Wextra)
target_link_libraries(rtos_test pico_stdlib pico_multicore hardware_irq)
pico_enable_stdio_uart(rtos_test 1)
pico_enable_stdio_usb(rtos_test 0)
pico_set_binary_type(rtos_test copy_to_ram)
pico_add_extra_outputs(rtos_test)
