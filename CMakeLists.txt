# M33BEATOS: RP2350 (Cortex-M33) 専用の RTOS。
#
# 単独でビルド (実機の試しのファーム):
#   cmake -S . -B build -G Ninja [-DPICO_BOARD=pico2] && ninja -C build      # -> build/tests/rp2350/rtos_test.uf2
# ほかのプロジェクトから使う (pico_sdk_init() のあとで):
#   add_subdirectory(<path>/M33BEATOS m33beatos)
#   target_link_libraries(app m33beatos)
#   m33beatos_use_pico_locks(app)    # pico-sdk のロックの待ちを RTOS の眠りにする (任意)
# ホスト模擬器と QEMU の試し: scripts/test_rtos.py
cmake_minimum_required(VERSION 3.13)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(M33BEATOS_STANDALONE ON)
    set(PICO_BOARD pico2 CACHE STRING "Board type")
    include(${CMAKE_CURRENT_LIST_DIR}/pico_sdk_import.cmake)
    project(m33beatos C CXX ASM)
    set(CMAKE_C_STANDARD 11)
    pico_sdk_init()
endif()

set(M33BEATOS_DIR ${CMAKE_CURRENT_LIST_DIR} CACHE INTERNAL "M33BEATOS source (visible to the parent project for m33beatos_use_pico_locks)")
set(M33BEATOS_SOURCES
    ${M33BEATOS_DIR}/src/mb_kernel.c
    ${M33BEATOS_DIR}/src/mb_prof.c
    ${M33BEATOS_DIR}/port/m33/mb_port_m33.c
    ${M33BEATOS_DIR}/port/m33/mb_port_m33.S
    ${M33BEATOS_DIR}/port/rp2350/mb_port_rp2350.c
    ${M33BEATOS_DIR}/port/rp2350/mb_pico_adapter.c
)

add_library(m33beatos STATIC ${M33BEATOS_SOURCES})
target_include_directories(m33beatos PUBLIC ${M33BEATOS_DIR}/include PRIVATE ${M33BEATOS_DIR}/src)
# カーネルの状態を持つコアの数（RP2350 は 2）。アプリも同じ値で m33beatos.h を読むので PUBLIC
target_compile_definitions(m33beatos PUBLIC MB_NCORES=2)
target_link_libraries(m33beatos PUBLIC pico_stdlib pico_multicore hardware_irq hardware_sync hardware_timer)

# pico-sdk のロック (mutex・semaphore・printf の排他など) の持ち主と待ち方を、M33BEATOS のタスクに合わせる。
# SDK のソースはアプリのターゲットでコンパイルされるので、アプリのターゲットに付ける
function(m33beatos_use_pico_locks target)
    target_compile_definitions(${target} PRIVATE PICO_CONFIG_RTOS_ADAPTER_HEADER=${M33BEATOS_DIR}/include/pico_rtos_adapter.h)
endfunction()

if(M33BEATOS_STANDALONE)
    add_subdirectory(tests/rp2350)
    add_subdirectory(tests/rp2350_smp)
endif()
