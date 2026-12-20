# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(watchpoint_test)

target_sources(app PRIVATE src/main.c)

if(CONFIG_RISCV AND CONFIG_SMP AND CONFIG_SCHED_CPU_MASK AND CONFIG_QEMU_TARGET)
  target_compile_definitions(app PRIVATE WATCHPOINT_TEST_SMP_HOOKS)
  target_link_options(app PUBLIC
    -Wl,--wrap=arch_debugpoint_install_local
    -Wl,--wrap=arch_debugpoint_cpu_sync
  )
endif()
