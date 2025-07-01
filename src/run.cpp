/*
 * Copyright 2025 Snap Inc.
 *
 * SPDX-License-Identifier: MIT
 */

#include "run.hpp"

#include <iostream>
#include <signal.h>
#include <stdexcept>

#if defined(__linux__) || defined(__APPLE__) || defined(__unix__)
#include <cstring>

#include <pthread.h>
#include <sched.h>
#define HAS_PTHREADS
#endif

using namespace std::chrono_literals;

static volatile sig_atomic_t shutdown_requested{0};

extern "C" void signal_handler(int);

/**
 * A signal handler to tell the application to shutdown on SIGINT/SIGTERM by
 * setting `shutdown_requested`.
 */
extern "C" void signal_handler(int signal) {
  if (signal == SIGINT || signal == SIGTERM) {
    shutdown_requested = 1;
  }
}

/**
 * Installs the signal handler to execute on SIGINT/SIGTERM.
 */
static void install_signal_handler() {
  struct sigaction action{};
  action.sa_flags = 0;
  sigemptyset(&action.sa_mask);

#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdisabled-macro-expansion"
#endif
  action.sa_handler = &signal_handler;
#ifdef __clang__
#pragma clang diagnostic pop
#endif

  if (sigaction(SIGINT, &action, nullptr) != 0) {
    throw std::runtime_error("Could not register SIGINT signal.");
  }
  if (sigaction(SIGTERM, &action, nullptr) != 0) {
    throw std::runtime_error("Could not register SIGTERM signal.");
  }
}

/**
 * Sleeps until the next multiple of `interval_ms` milliseconds since the system
 * clock's epoch. The exact wakeup time can be further offset using an offset in
 * nanoseconds.
 */
static void sleep_until_next(uint32_t interval_ms, int64_t offset_ns) {
  if (interval_ms == 0) {
    throw std::invalid_argument("interval must not be 0");
  }

  const auto interval = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::milliseconds(interval_ms));
  const auto offset = std::chrono::nanoseconds(offset_ns);

  if (offset < -interval) {
    throw std::invalid_argument("offset must not move next wakeup time to the "
                                "past (offset < -interval)");
  }

  const auto now = std::chrono::system_clock::now().time_since_epoch();

  // compute the time to sleep until
  const auto next = ((now + interval - 1ns) / interval) * interval + offset;

  // to avoid wakeup jitter, we only rely on the scheduler to wake us up a
  // millisecond before our actual wakeup time
  const auto wakeup = next - 1ms;
  if (wakeup > now) {
    std::this_thread::sleep_until(
        std::chrono::time_point<std::chrono::system_clock>(wakeup));
  }

  // for the remainder of the time until our actual wakeup time, we do a busy
  // wait
  while (std::chrono::system_clock::now().time_since_epoch() < next) {
  }
}

void run(const std::function<bool(std::chrono::duration<double>)> &workload,
         uint32_t interval_ms, int64_t offset_ns) {
  try {
    install_signal_handler();

    auto lastFrame = std::chrono::steady_clock::now();
    bool exit = false;
    while (!exit && !shutdown_requested) {
      sleep_until_next(interval_ms, offset_ns);
      const auto now = std::chrono::steady_clock::now();
      exit = workload(now - lastFrame);
      lastFrame = now;
    }
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    std::exit(EXIT_FAILURE);
  }
}

void set_thread_priority_high() {
#ifdef HAS_PTHREADS
  pthread_t native_handle = pthread_self();
  const int req_policy = SCHED_FIFO;

  sched_param req_params;
  req_params.sched_priority = sched_get_priority_max(req_policy);

  int err = pthread_setschedparam(native_handle, req_policy, &req_params);
  if (err != 0) {
    throw std::runtime_error("Failed to set thread priority high: " +
                             std::string(std::strerror(err)));
  }
#else
  throw std::runtime_error("Failed to set thread priority high: not "
                           "implemented for this platform\n");
#endif
}

void pin_thread_to_cpu_core(int cpu_core_index) {
#ifdef HAS_PTHREADS
  // create an empty CPU set
  cpu_set_t cpu_set;
  CPU_ZERO(&cpu_set);

  // enable the CPU core identified by its index
  CPU_SET(cpu_core_index, &cpu_set);

  int err = pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpu_set);
  if (err != 0) {
    throw std::runtime_error("Failed to pin thread to core: " +
                             std::string(std::strerror(err)));
  }
#else
  throw std::runtime_error(
      "Failed to pin thread to core: not implemented for this platform\n");
#endif
}
