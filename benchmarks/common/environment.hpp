// The machine a benchmark runs on, read in a plain translation unit (environment.cpp): the processor's brand string
// (cpuid), the operating system (`ver` / `uname`) and the power scheme (`powercfg` on Windows) come through headers that
// cannot share a translation unit with `import std`. This header includes nothing.
#pragma once

namespace gfx::benchmark_environment
{

/// @brief Writes the processor's brand string into @p text (at most @p size - 1 characters and a terminating zero).
/// @return The characters written ("unknown processor" when it cannot be read).
auto processor_name(char* text,
                    unsigned long size) noexcept -> unsigned long;

/// @brief Writes the operating system's name and version into @p text, as processor_name() does.
auto operating_system(char* text,
                      unsigned long size) noexcept -> unsigned long;

/// @brief Writes the active power scheme's name into @p text (Windows; "unknown" elsewhere), as processor_name() does.
auto power_scheme(char* text,
                  unsigned long size) noexcept -> unsigned long;

/// @brief Keeps the process on the processor's fastest cores (its performance cores where it mixes kinds) at high priority, so
/// that a benchmark's threads do not land on slower cores from one run to the next (Windows; elsewhere nothing).
/// @return The logical processors kept (0: nothing changed).
auto prefer_performance_cores() noexcept -> unsigned int;

/// @brief Keeps the calling thread on one logical processor of the @p index-th performance core (modulo their count): threads
/// given different indices run on different cores, not on two logical processors of one (Windows; elsewhere nothing).
/// @return The thread's affinity before (for restore_thread_affinity(); 0: nothing changed).
auto pin_thread_to_performance_core(unsigned int index) noexcept -> unsigned long long;

/// @brief Gives the calling thread back the affinity pin_thread_to_performance_core() returned (0: nothing).
void restore_thread_affinity(unsigned long long mask) noexcept;

/// @brief The processor cycles the calling thread has run so far, in the time-stamp counter's units (Windows:
/// QueryThreadCycleTime; 0 elsewhere): a span of wall time the thread did not run adds none.
auto thread_cycles() noexcept -> unsigned long long;

/// @brief The process's private bytes (committed memory no other process shares) and its working set (resident memory).
/// @return False when they cannot be read.
auto process_memory(unsigned long long* private_bytes,
                    unsigned long long* working_set) noexcept -> bool;

} // namespace gfx::benchmark_environment
