// The machine a benchmark runs on (environment.hpp): cpuid's brand string, the output of `ver` (or `uname -sr`) and of
// `powercfg /getactivescheme`, trimmed; the process's memory (GetProcessMemoryInfo, or /proc/self/statm).
#include "environment.hpp"

#include <cstdio>
#include <cstring>

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#else
#include <unistd.h>
#endif

#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif

namespace gfx::benchmark_environment
{

namespace
{

/// Copies @p source (@p length characters) into @p text without leading and trailing white space; the characters written.
auto
copy_trimmed(const char* source,
             unsigned long length,
             char* text,
             unsigned long size) noexcept -> unsigned long
{
    if (size == 0)
    {
        return 0;
    }
    unsigned long first = 0;
    while (first < length && (source[first] == ' ' || source[first] == '\r' || source[first] == '\n' || source[first] == '\t'))
    {
        ++first;
    }
    unsigned long last = length;
    while (last > first && (source[last - 1] == ' ' || source[last - 1] == '\r' || source[last - 1] == '\n' || source[last - 1] == '\t' || source[last - 1] == '\0'))
    {
        --last;
    }
    unsigned long count = last - first < size - 1 ? last - first : size - 1;
    std::memcpy(text, source + first, count);
    text[count] = '\0';
    return count;
}

/// The output of @p command (at most @p size - 1 characters) in @p output; the characters read.
auto
run(const char* command,
    char* output,
    unsigned long size) noexcept -> unsigned long
{
#ifdef _WIN32
    std::FILE* pipe = _popen(command, "r");
#else
    std::FILE* pipe = popen(command, "r");
#endif
    if (pipe == nullptr)
    {
        return 0;
    }
    unsigned long length = 0;
    while (length + 1 < size)
    {
        const std::size_t read = std::fread(output + length, 1, size - 1 - length, pipe);
        if (read == 0)
        {
            break;
        }
        length += static_cast<unsigned long>(read);
    }
    output[length] = '\0';
#ifdef _WIN32
    (void)_pclose(pipe);
#else
    (void)pclose(pipe);
#endif
    return length;
}

auto
unknown(const char* what,
        char* text,
        unsigned long size) noexcept -> unsigned long
{
    return copy_trimmed(what, static_cast<unsigned long>(std::strlen(what)), text, size);
}

} // namespace

auto
processor_name(char* text,
               unsigned long size) noexcept -> unsigned long
{
#if defined(__x86_64__) || defined(__i386__)
    unsigned int registers[12]{};
    if (__get_cpuid(0x80000000U, &registers[0], &registers[1], &registers[2], &registers[3]) != 0 && registers[0] >= 0x80000004U)
    {
        for (unsigned int leaf = 0; leaf < 3; ++leaf)
        {
            unsigned int* part = registers + 4 * leaf;
            (void)__get_cpuid(0x80000002U + leaf, &part[0], &part[1], &part[2], &part[3]);
        }
        char brand[49]{};
        std::memcpy(brand, registers, 48);
        return copy_trimmed(brand, static_cast<unsigned long>(std::strlen(brand)), text, size);
    }
#endif
    return unknown("unknown processor", text, size);
}

auto
operating_system(char* text,
                 unsigned long size) noexcept -> unsigned long
{
    char output[512]{};
#ifdef _WIN32
    const unsigned long length = run("ver", output, sizeof(output));
#else
    const unsigned long length = run("uname -sr", output, sizeof(output));
#endif
    return length != 0 ? copy_trimmed(output, length, text, size) : unknown("unknown operating system", text, size);
}

auto
power_scheme(char* text,
             unsigned long size) noexcept -> unsigned long
{
#ifdef _WIN32
    // "Power Scheme GUID: <guid>  (<name>)", in the system's language: the name between the last parentheses.
    char output[512]{};
    const unsigned long length = run("powercfg /getactivescheme", output, sizeof(output));
    const char* open = std::strrchr(output, '(');
    const char* close = open != nullptr ? std::strchr(open, ')') : nullptr;
    if (length != 0 && open != nullptr && close != nullptr && close > open + 1)
    {
        return copy_trimmed(open + 1, static_cast<unsigned long>(close - open - 1), text, size);
    }
#endif
    return unknown("unknown", text, size);
}

#ifdef _WIN32
namespace
{

/// The logical processors (masks in processor group 0) of each core of the highest efficiency class — the performance cores
/// where a processor mixes kinds — in @p masks; how many.
auto
performance_cores(DWORD_PTR* masks,
                  unsigned int capacity) noexcept -> unsigned int
{
    DWORD bytes = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &bytes);
    if (bytes == 0 || bytes > 65536)
    {
        return 0;
    }
    alignas(8) static thread_local unsigned char buffer[65536];
    if (GetLogicalProcessorInformationEx(RelationProcessorCore, reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer), &bytes) == 0)
    {
        return 0;
    }
    BYTE highest = 0;
    for (DWORD at = 0; at < bytes;)
    {
        const auto* core = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer + at);
        highest = core->Processor.EfficiencyClass > highest ? core->Processor.EfficiencyClass : highest;
        at += core->Size;
    }
    unsigned int count = 0;
    for (DWORD at = 0; at < bytes && count < capacity;)
    {
        const auto* core = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer + at);
        if (core->Processor.EfficiencyClass == highest && core->Processor.GroupCount > 0 && core->Processor.GroupMask[0].Group == 0
            && core->Processor.GroupMask[0].Mask != 0)
        {
            masks[count++] = core->Processor.GroupMask[0].Mask;
        }
        at += core->Size;
    }
    return count;
}

} // namespace
#endif

auto
pin_thread_to_performance_core(unsigned int index) noexcept -> unsigned long long
{
#ifdef _WIN32
    DWORD_PTR masks[64]{};
    const unsigned int cores = performance_cores(masks, 64);
    if (cores == 0)
    {
        return 0;
    }
    const DWORD_PTR mask = masks[index % cores];
    return SetThreadAffinityMask(GetCurrentThread(), mask & (~mask + 1)); // its first logical processor
#else
    static_cast<void>(index);
    return 0;
#endif
}

void
restore_thread_affinity(unsigned long long mask) noexcept
{
#ifdef _WIN32
    if (mask != 0)
    {
        SetThreadAffinityMask(GetCurrentThread(), static_cast<DWORD_PTR>(mask));
    }
#else
    static_cast<void>(mask);
#endif
}

auto
prefer_performance_cores() noexcept -> unsigned int
{
#ifdef _WIN32
    // Every logical processor of the performance cores (a process runs in processor group 0 unless it asks for more).
    DWORD_PTR masks[64]{};
    const unsigned int cores = performance_cores(masks, 64);
    DWORD_PTR mask = 0;
    for (unsigned int core = 0; core < cores; ++core)
    {
        mask |= masks[core];
    }
    if (mask == 0 || SetProcessAffinityMask(GetCurrentProcess(), mask) == 0)
    {
        return 0;
    }
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    unsigned int count = 0;
    for (DWORD_PTR rest = mask; rest != 0; rest &= rest - 1)
    {
        ++count;
    }
    return count;
#else
    return 0;
#endif
}

auto
thread_cycles() noexcept -> unsigned long long
{
#ifdef _WIN32
    ULONG64 cycles = 0;
    return QueryThreadCycleTime(GetCurrentThread(), &cycles) != 0 ? cycles : 0;
#else
    return 0;
#endif
}

auto
process_memory(unsigned long long* private_bytes,
               unsigned long long* working_set) noexcept -> bool
{
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters)) == 0)
    {
        return false;
    }
    *private_bytes = counters.PrivateUsage;
    *working_set = counters.WorkingSetSize;
    return true;
#else
    // statm: pages of the whole program, resident, shared; private = resident - shared.
    std::FILE* file = std::fopen("/proc/self/statm", "r");
    if (file == nullptr)
    {
        return false;
    }
    unsigned long long size = 0;
    unsigned long long resident = 0;
    unsigned long long shared = 0;
    const int read = std::fscanf(file, "%llu %llu %llu", &size, &resident, &shared);
    std::fclose(file);
    if (read != 3)
    {
        return false;
    }
    const auto page = static_cast<unsigned long long>(sysconf(_SC_PAGESIZE));
    *private_bytes = (resident - shared) * page;
    *working_set = resident * page;
    return true;
#endif
}

} // namespace gfx::benchmark_environment
