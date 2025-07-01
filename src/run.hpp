/*
 * Copyright 2025 Snap Inc.
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <thread>

/**
 * @brief Runs a task every n milliseconds aligning each execution to multiples
 * of n taking the system clock's epoch as a base.
 *
 * E.g., the following timeline has an interval of 16 ms (shown as "|") and an
 * offset of 4 ms (shown as "o"):
 *
 * system's             application     first          second           third
 *  epoch               starts here   execution       execution       execution
 *    v                      v            v               v               v
 *    |---o-----------|---o-----------|---o-----------|---o-----------|---o---
 * ...
 *
 * @param workload the task to run
 * @param interval_ms the scheduling interval n in milliseconds
 * @param offset_ns an additional offset in nanoseconds to apply when scheduling
 * executions
 */
void run(const std::function<bool(std::chrono::duration<double>)> &workload,
         uint32_t interval_ms = 16, int64_t offset_ns = 0);

/**
 * @brief Sets the current thread's priority to the highest priority available.
 *
 * Not supported on all platforms.
 * Might fail on missing permissions.
 */
void set_thread_priority_high();

/**
 * @brief Pins the current thread to a CPU core identified by its index.
 *
 * Not supported on all platforms.
 * Might fail on missing permissions.
 *
 * @param cpu_core_index the CPU core's index
 */
void pin_thread_to_cpu_core(int cpu_core_index);
