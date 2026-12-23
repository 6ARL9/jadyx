// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "common/logging.h"
#include "common/windows/sampling_profiler.h"
#include "common/windows/sampling_capture_backoff.h"

namespace Common::SamplingProfiler {
namespace {

constexpr size_t MAX_FRAMES = 96;
/// Outside stalls, the threads' system states are counted once in this many ticks.
constexpr u32 STATE_STRIDE = 25;
/// Elapsed context capture, including time waiting for suspension to take effect.
constexpr u64 SLOW_CAPTURE_NS = CaptureBackoff::SLOW_NS;

std::atomic<u64> g_last_frame_ns{};
/// The game's swap interval (vblanks per frame it asks for), for Options::follow_frame_rate.
std::atomic<u32> g_swap_interval{1};
std::atomic<u32> g_frame_load{0};
std::atomic<u64> g_frames{0};
constexpr u64 PERIOD_60_FPS_NS = 16'666'667;
/// Options::bursts.
constexpr u64 BURST_NS = 1'000'000'000;
constexpr u64 BURST_REST_NS = 45'000'000'000;
constexpr auto BURST_POLL = std::chrono::milliseconds(50);
constexpr auto NUDGE_POLL = std::chrono::milliseconds(2);
constexpr size_t BURST_FRAMES = 16;
constexpr size_t BURST_LINE = 1800;
/// Options::burst_guest: the blocks a burst names, those whose guest code it writes and those whose
/// host code it writes, and how many bytes of each.
constexpr size_t BURST_BLOCKS = 80;
constexpr size_t BURST_GUEST_BLOCKS = 40;
constexpr size_t BURST_GUEST_BYTES = 320;
constexpr size_t BURST_HOST_BLOCKS = 10;
constexpr size_t BURST_HOST_BYTES = 1024;
/// Blocks looked through each time the list is locked: compiling waits for it.
constexpr size_t BURST_BLOCKS_AT_ONCE = 8192;
constexpr u32 MAX_SWAP_INTERVAL = 4;

u64 NowNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

/// Most stacks are far smaller; a deeper one is unwound as far as the copy goes.
constexpr size_t MAX_STACK_COPY = 256 * 1024;
/// Committed space after the copy, so an unwind that reads past a truncated one reads stale
/// bytes instead of faulting.
constexpr size_t COPY_SLACK = 64 * 1024;
/// Distinct stacks kept per window; past it, samples only count towards their thread.
constexpr size_t MAX_STACKS = 100'000;
/// A thread that did not run since the last tick is sampled once in this many ticks, and the
/// sample weighs as many: where threads wait matters, but they wait in few places, and most
/// threads of the process wait most of the time.
constexpr u32 WAITING_STRIDE = 32;
/// Cycles a thread must have used since the previous tick to count as running: being suspended
/// costs the thread a few thousand cycles of its own (the suspend APC runs on it).
constexpr ULONG64 RUNNING_CYCLES = 50'000;

struct ThreadEntry {
    std::string name;
    HANDLE handle{};
    DWORD id{};
    ULONG_PTR stack_low{};
    ULONG_PTR stack_high{};

    // Owned by the sampler thread.
    ULONG64 last_cycles{};
    u64 window_cpu_start{}; ///< Kernel plus user time at the window's start, in 100 ns.
    u64 running_samples{};
    u64 waiting_samples{};
    u32 waiting_ticks{};
    CaptureBackoff capture_backoff;
    u64 capture_skips{};
    u64 slow_captures{};
    std::atomic<bool> dead{};
};

std::mutex registry_mutex;
std::vector<std::unique_ptr<ThreadEntry>> registry;
u64 registry_generation{};

/// The first session of the process starts the file; later ones (the next game from the library)
/// append to it. Windows are numbered across sessions.
bool output_started{};
u64 window_counter{};

/// Blocks with their bytes in the file: enough to read what the hottest code does.
constexpr size_t GUEST_CODE_BLOCKS = 64;
constexpr size_t GUEST_CODE_BYTES = 512;
/// Host code bytes written for each of those blocks (stall-only profiles).
constexpr size_t HOST_CODE_BYTES = 4096;

struct JitBlock {
    u64 host;
    u64 host_size;
    u64 guest_pc;
    u64 guest_end;
};
/// In compile order: a later block at the same host address replaced the earlier one.
std::mutex jit_blocks_mutex;
std::vector<JitBlock> jit_blocks;
std::vector<std::pair<u64, u64>> jit_thunks; // start, end; one per JIT

/// The first JIT's thunks, to name the instruction of a sample: every JIT lays them out alike.
std::vector<u8> jit_thunk_code;

/// offset: how far into its JIT's thunks pc is.
bool InJitThunks(u64 pc, u64* offset = nullptr) {
    std::scoped_lock lock{jit_blocks_mutex};
    for (const std::pair<u64, u64>& range : jit_thunks) {
        if (pc >= range.first && pc < range.second) {
            if (offset) {
                *offset = pc - range.first;
            }
            return true;
        }
    }
    return false;
}

std::mutex guest_reader_mutex;
GuestCodeReader guest_reader;
u64 guest_code_base{};

u64 CpuTime100ns(HANDLE thread) {
    FILETIME creation{}, exit{}, kernel{}, user{};
    if (!GetThreadTimes(thread, &creation, &exit, &kernel, &user)) {
        return 0;
    }
    const auto value = [](const FILETIME& time) {
        return (static_cast<u64>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    };
    return value(kernel) + value(user);
}

std::string SanitizeName(std::string_view name) {
    std::string result{name.empty() ? std::string_view{"unnamed"} : name};
    for (char& c : result) {
        if (c == ' ' || c == ';' || c == '\t' || c == '\n' || c == '\r') {
            c = '_';
        }
    }
    return result;
}

bool Exited(HANDLE thread) {
    DWORD exit_code{};
    return GetExitCodeThread(thread, &exit_code) && exit_code != STILL_ACTIVE;
}

/// RtlVirtualUnwind on the stack copy. A frame whose unwind data reads outside the copy faults
/// here instead of taking the process down; the unwind then stops at that frame.
bool VirtualUnwindGuarded(DWORD64 image_base, DWORD64 pc, PRUNTIME_FUNCTION function,
                          CONTEXT* context) {
    __try {
        PVOID handler_data{};
        DWORD64 establisher_frame{};
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, pc, function, context, &handler_data,
                         &establisher_frame, nullptr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

/// Copies memory that may have gone away (JIT code of a cleared cache); false if it faults.
bool CopyGuarded(void* destination, const void* source, size_t size) {
    __try {
        std::memcpy(destination, source, size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

/// Suspends the thread only to read its registers and copy its stack into `copy`
/// (MAX_STACK_COPY + COPY_SLACK bytes, or null for registers only): no allocation, lock or
/// logging may happen in between, since the thread may hold the heap lock or any other. A thread
/// that cannot be suspended is marked dead.
bool CaptureThread(ThreadEntry& entry, u8* copy, CONTEXT& context, size_t& copied,
                   ULONG_PTR& origin) {
    copied = 0;
    if (SuspendThread(entry.handle) == static_cast<DWORD>(-1)) {
        entry.dead = true;
        return false;
    }
    // GetThreadContext also waits for the suspension to take effect.
    context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    const bool ok = GetThreadContext(entry.handle, &context) != 0;
    if (ok && copy) {
        const ULONG_PTR sp = static_cast<ULONG_PTR>(context.Rsp);
        ULONG_PTR top{};
        // A thread caught probing its stack has its pointer at or below the guard page, and
        // reading that page raises STATUS_GUARD_PAGE_VIOLATION here. Only copy from a plainly
        // committed region. A fiber's stack (the emulated cores) ends with its region too.
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<void*>(sp), &info, sizeof(info)) &&
            info.State == MEM_COMMIT && (info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0) {
            top = reinterpret_cast<ULONG_PTR>(info.BaseAddress) + info.RegionSize;
            if (sp >= entry.stack_low && sp < entry.stack_high) {
                top = std::min(top, entry.stack_high);
            }
        }
        if (top > sp) {
            copied = std::min<size_t>(top - sp, MAX_STACK_COPY);
            std::memcpy(copy, reinterpret_cast<const void*>(sp), copied);
            origin = sp;
        }
    }
    ResumeThread(entry.handle);
    return ok;
}

/// Runs after the thread was resumed, on the copy only.
size_t UnwindCopy(CONTEXT context, const u8* copy, size_t copied, ULONG_PTR origin,
                  DWORD64* frames) {
    if (copied == 0) {
        frames[0] = context.Rip;
        return 1;
    }
    const ULONG_PTR copy_base = reinterpret_cast<ULONG_PTR>(copy);
    const ULONG_PTR copy_end = copy_base + copied;
    // Registers that point into the stack are moved to the copy before every step: the stack
    // pointer, and a frame pointer restored from the stack by the previous step. Only those
    // steer the unwind, so the copy itself is never rewritten.
    const auto relocate_registers = [&] {
        for (DWORD64* reg : {&context.Rsp, &context.Rbp, &context.Rbx, &context.Rsi, &context.Rdi,
                             &context.R12, &context.R13, &context.R14, &context.R15}) {
            if (*reg >= origin && *reg < origin + copied) {
                *reg = *reg - origin + copy_base;
            }
        }
    };
    size_t depth = 0;
    while (depth < MAX_FRAMES) {
        relocate_registers();
        const DWORD64 pc = context.Rip;
        if (pc == 0) {
            break;
        }
        frames[depth++] = pc;
        const DWORD64 sp = context.Rsp;
        if (sp < copy_base || sp + sizeof(DWORD64) > copy_end) {
            break;
        }
        DWORD64 image_base{};
        PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(pc, &image_base, nullptr);
        if (function == nullptr) {
            // A leaf function without unwind data: the return address is on top.
            std::memcpy(&context.Rip, reinterpret_cast<const void*>(sp), sizeof(DWORD64));
            context.Rsp = sp + sizeof(DWORD64);
        } else if (!VirtualUnwindGuarded(image_base, pc, function, &context)) {
            break;
        }
        if (context.Rsp <= sp) {
            break;
        }
    }
    return depth;
}

/// The system's view of a thread (NtQuerySystemInformation, SystemProcessInformation): its
/// scheduling state and, while it waits, why (KTHREAD_STATE and KWAIT_REASON values).
struct SystemThreadInfo {
    LARGE_INTEGER kernel_time;
    LARGE_INTEGER user_time;
    LARGE_INTEGER create_time;
    ULONG wait_time;
    PVOID start_address;
    HANDLE unique_process;
    HANDLE unique_thread;
    LONG priority;
    LONG base_priority;
    ULONG context_switches;
    ULONG thread_state;
    ULONG wait_reason;
};
static_assert(sizeof(SystemThreadInfo) == 0x50);
/// The fixed part of SYSTEM_PROCESS_INFORMATION; its threads follow it.
struct SystemProcessInfo {
    ULONG next_entry_offset;
    ULONG number_of_threads;
    u8 unused1[0x50 - 8];
    HANDLE unique_process_id;
    u8 unused2[0x100 - 0x58];
};
static_assert(sizeof(SystemProcessInfo) == 0x100);
using NtQuerySystemInformationFn = LONG(WINAPI*)(ULONG, PVOID, ULONG, PULONG);
constexpr ULONG SYSTEM_PROCESS_INFORMATION_CLASS = 5;
constexpr LONG STATUS_INFO_LENGTH_MISMATCH_VALUE = static_cast<LONG>(0xC0000004);
constexpr size_t MAX_STATE_BUFFER = 32 * 1024 * 1024;

class Sampler {
public:
    explicit Sampler(const Options& options_) : options{options_} {
        options.hz = std::clamp<u32>(options.hz, 10, 1000);
        options.window_seconds = std::max<u32>(options.window_seconds, 1);
        options.stall_ms = std::clamp<u32>(options.stall_ms, 10, 1000);
        options.stall_stride = std::clamp<u32>(options.stall_stride, 1, 64);
        stall_ns = u64{options.stall_ms} * 1'000'000;
        if (const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
            query_system_information = reinterpret_cast<NtQuerySystemInformationFn>(
                reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQuerySystemInformation")));
        }
        state_buffer.resize(1024 * 1024);
        // Reserved once: the copy is written while the target is suspended.
        stack_copy = static_cast<u8*>(VirtualAlloc(nullptr, MAX_STACK_COPY + COPY_SLACK,
                                                   MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        const bool writes_file = !options.nudge_only && options.bursts == 0;
        std::FILE* file = writes_file ? OpenOutput(output_started ? L"a" : L"w") : nullptr;
        if (!file && writes_file) {
            // Something holds the file (0.4.4.16 lost a session's profile so): another name.
            const int error = last_open_error;
            const std::filesystem::path alternate =
                options.output.parent_path() /
                ("jadyx_profile_" + std::to_string(GetCurrentProcessId()) + ".txt");
            LOG_WARNING(Common, "profiler: cannot write {} (error {}); writing {} instead",
                        options.output.filename().string(), error,
                        alternate.filename().string());
            options.output = alternate;
            output_started = false;
            file = OpenOutput(L"w");
            if (!file) {
                LOG_WARNING(Common, "profiler: cannot write {} either (error {})",
                            alternate.filename().string(), last_open_error);
            }
        }
        if (file) {
            output_started = true;
            std::fputs("# jadyx sampling profile v1\n", file);
            std::fputs(fmt::format("stall_ms {} stall_stride {} stall_only {} threads {}\n",
                                   options.stall_ms, options.stall_stride,
                                   options.stall_only ? 1 : 0,
                                   options.threads.empty() ? "all" : options.threads)
                           .c_str(),
                       file);
            WriteModuleIdentity(file);
            std::fclose(file);
        }
        stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        // Sleeps and condition variables wake on the system timer, every 15.6 ms unless its
        // resolution was raised; a high-resolution waitable timer keeps the rate either way.
        timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                       TIMER_ALL_ACCESS);
        if (timer == nullptr) {
            timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
        }
        thread = std::thread([this] { Run(); });
    }

    ~Sampler() {
        SetEvent(stop_event);
        thread.join();
        if (timer) {
            CloseHandle(timer);
        }
        CloseHandle(stop_event);
        if (stack_copy) {
            VirtualFree(stack_copy, 0, MEM_RELEASE);
        }
    }

private:
    struct StackRecord {
        u32 thread;
        bool waiting;
        u32 depth;
        size_t first_frame;
        u64 count;
        bool stalled;
    };

    void Run() {
        if (auto* set_description = reinterpret_cast<decltype(&SetThreadDescription)>(
                reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"KernelBase.dll"),
                                                       "SetThreadDescription")))) {
            set_description(GetCurrentThread(), L"SamplingProfiler");
        }
        // It runs for microseconds per tick: above the emulator's threads, so the rate holds.
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        const auto interval = std::chrono::nanoseconds(1'000'000'000LL / options.hz);
        auto next = std::chrono::steady_clock::now();
        StartWindow();
        for (;;) {
            next += interval;
            const auto now = std::chrono::steady_clock::now();
            if (now - next > 10 * interval) {
                next = now; // Fell behind (the process was suspended): do not catch up.
            }
            if (!WaitUntil(next)) {
                break;
            }
            if (options.bursts != 0) {
                if (InBurst()) {
                    Tick();
                } else if (options.nudge_between) {
                    Nudge();
                    next = std::chrono::steady_clock::now() + NUDGE_POLL - interval;
                } else {
                    next = std::chrono::steady_clock::now() + BURST_POLL - interval;
                }
                continue;
            }
            Tick();
            if (std::chrono::steady_clock::now() - window_start >=
                std::chrono::seconds(options.window_seconds)) {
                // Formatting and writing a window takes a while: below the game's threads, so
                // it does not take a processor from them.
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                WriteWindow();
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
                StartWindow();
            }
        }
        if (options.bursts == 0) {
            WriteWindow();
        }
    }

    /// Whether a burst is on. Ends the one whose second is over, writing what it saw, and begins
    /// the next one once it is due and a frame costs enough.
    bool InBurst() {
        const u64 now = NowNs();
        if (now < burst_end) {
            return true;
        }
        if (burst_end != 0) {
            burst_end = 0;
            ++bursts_done;
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            WriteBurst();
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
            next_burst = NowNs() + BURST_REST_NS;
            return false;
        }
        burst_load = g_frame_load.load(std::memory_order_relaxed);
        if (bursts_done >= options.bursts || now < next_burst || burst_load < options.burst_load) {
            return false;
        }
        StartWindow();
        for (ThreadEntry* const entry : threads) {
            if (!entry->dead) {
                QueryThreadCycleTime(entry->handle, &entry->last_cycles);
            }
        }
        burst_end = now + BURST_NS;
        burst_frames = g_frames.load(std::memory_order_relaxed);
        return true;
    }

    /// The burst's stacks to the log: "count leaf,caller,...", several to a line.
    void WriteBurst() {
        const auto executable = reinterpret_cast<DWORD64>(GetModuleHandleW(nullptr));
        std::vector<std::string> names;
        {
            std::scoped_lock lock{registry_mutex};
            for (const ThreadEntry* const entry : threads) {
                names.push_back(entry->name);
            }
        }
        LOG_INFO(Common,
                 "hot spots: burst {} of {} at {} draws a frame, {} frames, swap interval {}, {} "
                 "ticks, {} suspensions ({:.1f} us on average, {:.1f} us at most), executable size "
                 "{:#x}",
                 bursts_done, options.bursts, burst_load,
                 g_frames.load(std::memory_order_relaxed) - burst_frames,
                 g_swap_interval.load(std::memory_order_relaxed), window_ticks, suspensions,
                 suspensions ? static_cast<double>(suspended_ns) / 1e3 /
                                   static_cast<double>(suspensions)
                             : 0.0,
                 static_cast<double>(max_suspended_ns) / 1e3, ImageSize());
        std::map<std::string, u64> merged;
        for (const StackRecord& record : stacks) {
            std::string text = names[record.thread] + (record.waiting ? "/W " : "/R ");
            const size_t depth = std::min<size_t>(record.depth, BURST_FRAMES);
            for (size_t i = 0; i < depth; ++i) {
                const DWORD64 pc = frame_pool[record.first_frame + i];
                DWORD64 base{};
                const std::string& module = ModuleName(pc, base);
                if (i != 0) {
                    text += ',';
                }
                text += base == executable ? fmt::format("{:x}", pc - base) : module;
            }
            merged[std::move(text)] += record.count;
        }
        std::string line;
        for (const auto& [stack, count] : merged) {
            line += fmt::format("{}{} {}", line.empty() ? "" : " | ", count, stack);
            if (line.size() >= BURST_LINE) {
                LOG_INFO(Common, "hot: {}", line);
                line.clear();
            }
        }
        if (!line.empty()) {
            LOG_INFO(Common, "hot: {}", line);
        }
        if (options.burst_guest) {
            WriteBurstGuest(names);
        }
    }

    static std::string Hex(std::span<const u8> bytes) {
        std::string hex;
        hex.reserve(bytes.size() * 2);
        for (const u8 byte : bytes) {
            hex.push_back("0123456789abcdef"[byte >> 4]);
            hex.push_back("0123456789abcdef"[byte & 15]);
        }
        return hex;
    }

    /// What the threads of the burst that run guest code spent it on: translated code, its shared
    /// memory routines, other code of the JIT, Jadyx or Windows; and the blocks behind most of it,
    /// with their guest code, their host code and where in it the samples fell.
    void WriteBurstGuest(const std::vector<std::string>& names) {
        struct Kinds {
            u64 all, blocks, thunks, jit, program, system;
        };
        std::map<u32, Kinds> kinds;
        /// Host addresses in JIT code: samples there, in a routine it called, in Jadyx or Windows
        /// under it.
        struct Seen {
            u64 self, thunk, below;
            JitBlock block;
        };
        std::map<u64, Seen> seen;
        std::vector<std::pair<u32, u64>> leaves; // thread, address, one per record with one in JIT
        std::vector<u64> leaf_counts;
        const auto executable = reinterpret_cast<DWORD64>(GetModuleHandleW(nullptr));
        for (const StackRecord& record : stacks) {
            if (record.waiting || record.depth == 0) {
                continue;
            }
            Kinds& kind = kinds[record.thread];
            kind.all += record.count;
            const DWORD64 pc = frame_pool[record.first_frame];
            DWORD64 base{};
            ModuleName(pc, base);
            if (base == 0) {
                if (InJitThunks(pc)) {
                    kind.thunks += record.count;
                } else {
                    seen[pc].self += record.count;
                    leaves.emplace_back(record.thread, pc);
                    leaf_counts.push_back(record.count);
                }
                continue;
            }
            (base == executable ? kind.program : kind.system) += record.count;
            for (size_t i = 1; i < record.depth; ++i) {
                const DWORD64 caller = frame_pool[record.first_frame + i];
                ModuleName(caller, base);
                if (base == 0) {
                    seen[caller].below += record.count;
                    break;
                }
            }
        }
        for (const auto& [key, samples] : thunk_samples) {
            // The return address is one of the two: the other one is no address in a block.
            seen[std::get<1>(key)].thunk += samples;
            seen[std::get<2>(key)].thunk += samples;
        }
        // The last block compiled at each of those addresses.
        for (size_t first = 0;; first += BURST_BLOCKS_AT_ONCE) {
            std::scoped_lock lock{jit_blocks_mutex};
            if (first >= jit_blocks.size()) {
                break;
            }
            const size_t last = std::min(first + BURST_BLOCKS_AT_ONCE, jit_blocks.size());
            for (size_t i = first; i < last; ++i) {
                const JitBlock& block = jit_blocks[i];
                for (auto it = seen.lower_bound(block.host);
                     it != seen.end() && it->first < block.host + block.host_size; ++it) {
                    it->second.block = block;
                }
            }
        }
        for (size_t i = 0; i < leaves.size(); ++i) {
            Kinds& kind = kinds[leaves[i].first];
            (seen[leaves[i].second].block.host_size != 0 ? kind.blocks : kind.jit) += leaf_counts[i];
        }
        for (const auto& [thread_index, kind] : kinds) {
            const auto percent = [&kind](u64 part) {
                return 100.0 * static_cast<double>(part) / static_cast<double>(kind.all);
            };
            LOG_INFO(Common,
                     "hot guest: {}: {} samples running, {:.1f} % translated code, {:.1f} % its "
                     "memory routines, {:.1f} % other JIT code, {:.1f} % Jadyx, {:.1f} % Windows",
                     names[thread_index], kind.all, percent(kind.blocks), percent(kind.thunks),
                     percent(kind.jit), percent(kind.program), percent(kind.system));
        }

        struct Total {
            u64 self, thunk, below;
            JitBlock block;
            std::map<u64, u64> places; // offset in the host code: samples
        };
        std::map<u64, Total> totals; // by guest address
        for (const auto& [address, entry] : seen) {
            if (entry.block.host_size == 0) {
                continue;
            }
            Total& total = totals[entry.block.guest_pc];
            total.self += entry.self;
            total.thunk += entry.thunk;
            total.below += entry.below;
            total.block = entry.block;
            if (entry.self != 0) {
                total.places[address - entry.block.host] += entry.self;
            }
        }
        std::vector<std::pair<u64, u64>> hottest; // samples, guest address
        for (const auto& [guest_pc, total] : totals) {
            hottest.emplace_back(total.self + total.thunk + total.below, guest_pc);
        }
        std::ranges::sort(hottest, std::greater{});
        hottest.resize(std::min(hottest.size(), BURST_BLOCKS));

        std::scoped_lock lock{guest_reader_mutex};
        std::string line = fmt::format("base {:x}, {} blocks seen", guest_code_base, totals.size());
        for (const auto& [samples, guest_pc] : hottest) {
            const Total& total = totals[guest_pc];
            line += fmt::format(" | {:x}+{:x} {} {} {}", guest_pc - guest_code_base,
                                total.block.guest_end - guest_pc, total.self, total.thunk,
                                total.below);
            if (line.size() >= BURST_LINE) {
                LOG_INFO(Common, "hot blocks: {}", line);
                line.clear();
            }
        }
        if (!line.empty()) {
            LOG_INFO(Common, "hot blocks: {}", line);
        }
        std::vector<u8> bytes;
        for (size_t i = 0; i < hottest.size() && i < BURST_GUEST_BLOCKS && guest_reader; ++i) {
            const u64 guest_pc = hottest[i].second;
            const u64 end = totals[guest_pc].block.guest_end;
            bytes.resize(end > guest_pc ? std::min<u64>(end - guest_pc, BURST_GUEST_BYTES) : 0);
            if (!bytes.empty() && guest_reader(guest_pc, bytes.data(), bytes.size())) {
                LOG_INFO(Common, "hot guest code: {:x} {}", guest_pc - guest_code_base, Hex(bytes));
            }
        }
        for (size_t i = 0; i < hottest.size() && i < BURST_HOST_BLOCKS; ++i) {
            const Total& total = totals[hottest[i].second];
            bytes.resize(std::min<u64>(total.block.host_size, BURST_HOST_BYTES));
            if (!CopyGuarded(bytes.data(), reinterpret_cast<const void*>(total.block.host),
                             bytes.size())) {
                continue;
            }
            std::string places;
            for (const auto& [offset, samples] : total.places) {
                places += fmt::format("{}{:x}:{}", places.empty() ? "" : ",", offset, samples);
            }
            LOG_INFO(Common, "hot host code: {:x} {} bytes, samples {} {}",
                     hottest[i].second - guest_code_base, total.block.host_size,
                     places.empty() ? "none" : places, Hex(bytes));
        }
        // Where in the shared routines, and the code there: they are the same in every session.
        std::vector<std::pair<u64, u64>> routines; // samples, offset
        for (const auto& [offset, samples] : thunk_rips) {
            routines.emplace_back(samples, offset);
        }
        std::ranges::sort(routines, std::greater{});
        routines.resize(std::min<size_t>(routines.size(), 24));
        line.clear();
        {
            std::scoped_lock blocks_lock{jit_blocks_mutex};
            for (const auto& [samples, offset] : routines) {
                const size_t begin = offset < 64 ? 0 : static_cast<size_t>(offset) - 64;
                const size_t end = std::min<size_t>(offset + 32, jit_thunk_code.size());
                line += fmt::format("{}{} at {:x}: {}", line.empty() ? "" : " | ", samples, offset,
                                    begin < end ? Hex(std::span{jit_thunk_code}.subspan(
                                                      begin, end - begin))
                                                : "");
            }
        }
        if (!line.empty()) {
            LOG_INFO(Common, "hot routines (code from 64 bytes before): {}", line);
        }
    }

    static u32 ImageSize() {
        const auto* base = reinterpret_cast<const u8*>(GetModuleHandleW(nullptr));
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        return reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew)
            ->OptionalHeader.SizeOfImage;
    }

    /// False once Stop was called.
    bool WaitUntil(std::chrono::steady_clock::time_point deadline) {
        const auto remaining = deadline - std::chrono::steady_clock::now();
        if (remaining <= remaining.zero()) {
            return WaitForSingleObject(stop_event, 0) != WAIT_OBJECT_0;
        }
        LARGE_INTEGER due{}; // Relative, in 100 ns units.
        due.QuadPart = -std::max<LONGLONG>(
            1, std::chrono::duration_cast<std::chrono::nanoseconds>(remaining).count() / 100);
        if (timer == nullptr || !SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
            return WaitForSingleObject(stop_event, 1) != WAIT_OBJECT_0;
        }
        const HANDLE handles[] = {stop_event, timer};
        return WaitForMultipleObjects(2, handles, FALSE, INFINITE) != WAIT_OBJECT_0;
    }

    std::FILE* OpenOutput(const wchar_t* mode) {
        std::FILE* file{};
        last_open_error = _wfopen_s(&file, options.output.c_str(), mode);
        return last_open_error == 0 ? file : nullptr;
    }

    void RefreshThreads() {
        std::scoped_lock lock{registry_mutex};
        if (registry_generation == seen_generation) {
            return;
        }
        seen_generation = registry_generation;
        for (size_t index = seen_registry_size; index < registry.size(); ++index) {
            ThreadEntry& entry = *registry[index];
            entry.capture_backoff = {};
            entry.window_cpu_start = CpuTime100ns(entry.handle);
            QueryThreadCycleTime(entry.handle, &entry.last_cycles);
        }
        seen_registry_size = registry.size();
        threads.clear();
        for (const auto& entry : registry) {
            if (Wanted(entry->name)) {
                threads.push_back(entry.get());
            }
        }
    }

    /// Whether Options::threads lets a thread of this name be sampled.
    bool Wanted(const std::string& name) const {
        if (options.threads.empty()) {
            return true;
        }
        size_t start = 0;
        while (start <= options.threads.size()) {
            const size_t end = std::min(options.threads.find(',', start), options.threads.size());
            const std::string_view prefix{options.threads.data() + start, end - start};
            if (!prefix.empty() && std::string_view{name}.starts_with(prefix)) {
                return true;
            }
            start = end + 1;
        }
        return false;
    }

    void StartWindow() {
        RefreshThreads();
        window_start = std::chrono::steady_clock::now();
        window_ticks = 0;
        sampler_cpu_start = CpuTime100ns(GetCurrentThread());
        suspended_ns = 0;
        suspensions = 0;
        max_suspended_ns = 0;
        dropped_samples = 0;
        stacks.clear();
        stack_index.clear();
        frame_pool.clear();
        thunk_samples.clear();
        thunk_rips.clear();
        thread_states.clear();
        state_queries = 0;
        state_queries_ns = 0;
        stall_ticks = 0;
        late_ns_sum = 0;
        late_ns_samples = 0;
        for (ThreadEntry* entry : threads) {
            entry->window_cpu_start = CpuTime100ns(entry->handle);
            entry->running_samples = 0;
            entry->waiting_samples = 0;
            entry->capture_skips = 0;
            entry->slow_captures = 0;
        }
    }

    /// Options::nudge_between: suspends and resumes the emulated cores while a frame is late.
    void Nudge() {
        RefreshThreads();
        const u64 frame = g_last_frame_ns.load(std::memory_order_relaxed);
        u64 late_ns = stall_ns;
        if (options.follow_frame_rate) {
            const u32 swap_interval =
                std::clamp<u32>(g_swap_interval.load(std::memory_order_relaxed), 1, MAX_SWAP_INTERVAL);
            late_ns += u64{swap_interval - 1} * PERIOD_60_FPS_NS;
        }
        if (frame == 0 || NowNs() - frame <= late_ns) {
            return;
        }
        for (ThreadEntry* const entry : threads) {
            if (!entry->dead && entry->name.starts_with("CPUCore")) {
                CONTEXT context{};
                size_t copied{};
                ULONG_PTR origin{};
                Capture(*entry, context, copied, origin);
            }
        }
    }

    void Tick() {
        RefreshThreads();
        ++window_ticks;
        // A frame late by far: every thread, blocked or not, so the stacks show what holds it up.
        // Cycles are read every tick, so "ran" means since the previous tick.
        const u64 frame = g_last_frame_ns.load(std::memory_order_relaxed);
        u64 late_ns = stall_ns;
        if (options.follow_frame_rate) {
            // A game that asks for 30 fps is late 16.7 ms later; one at 60 fps that runs slower
            // is not, so the nudge still acts on its long frames.
            const u32 swap_interval =
                std::clamp<u32>(g_swap_interval.load(std::memory_order_relaxed), 1, MAX_SWAP_INTERVAL);
            late_ns += u64{swap_interval - 1} * PERIOD_60_FPS_NS;
            late_ns_sum += late_ns;
            ++late_ns_samples;
        }
        const bool burst = options.bursts != 0;
        if (!burst && frame != 0 && NowNs() - frame > late_ns) {
            ++stall_ticks;
            const bool sample = ++stall_tick_counter % options.stall_stride == 0;
            if (sample && !options.nudge_only) {
                CountThreadStates(true);
            }
            for (u32 index = 0; index < threads.size(); ++index) {
                ThreadEntry& entry = *threads[index];
                if (entry.dead) {
                    continue;
                }
                ULONG64 cycles{};
                if (!QueryThreadCycleTime(entry.handle, &cycles)) {
                    entry.dead = true;
                    continue;
                }
                const bool ran = cycles - entry.last_cycles >= RUNNING_CYCLES;
                entry.last_cycles = cycles;
                if (sample) {
                    if (options.nudge_only) {
                        // The same suspension a stalled sample makes, with nothing recorded.
                        CONTEXT context{};
                        size_t copied{};
                        ULONG_PTR origin{};
                        Capture(entry, context, copied, origin);
                    } else {
                        Sample(index, entry, !ran, 1, true);
                    }
                    QueryThreadCycleTime(entry.handle, &entry.last_cycles);
                }
            }
            return;
        }
        stall_tick_counter = 0;
        if (options.stall_only) {
            // Keep "ran since the previous tick" right for the first stalled tick.
            for (ThreadEntry* entry : threads) {
                if (!entry->dead) {
                    QueryThreadCycleTime(entry->handle, &entry->last_cycles);
                }
            }
            return;
        }
        if (!burst && window_ticks % STATE_STRIDE == 0) {
            CountThreadStates(false);
        }
        for (u32 index = 0; index < threads.size(); ++index) {
            ThreadEntry& entry = *threads[index];
            if (entry.dead) {
                continue;
            }
            ULONG64 cycles{};
            if (!QueryThreadCycleTime(entry.handle, &cycles)) {
                entry.dead = true;
                continue;
            }
            const bool ran = cycles - entry.last_cycles >= RUNNING_CYCLES;
            entry.last_cycles = cycles;
            u32 weight = 1;
            if (!ran) {
                if (++entry.waiting_ticks < WAITING_STRIDE) {
                    continue;
                }
                weight = WAITING_STRIDE;
            }
            entry.waiting_ticks = 0;
            Sample(index, entry, !ran, weight, false);
            // Without the suspension's own cycles, or a blocked thread would look running.
            QueryThreadCycleTime(entry.handle, &entry.last_cycles);
        }
    }

    /// Counts the system's state of every sampled thread. Runs while no thread is suspended.
    void CountThreadStates(bool stalled) {
        if (!query_system_information || states_failed) {
            return;
        }
        const u64 start = NowNs();
        ULONG needed = 0;
        LONG status = query_system_information(SYSTEM_PROCESS_INFORMATION_CLASS,
                                               state_buffer.data(),
                                               static_cast<ULONG>(state_buffer.size()), &needed);
        if (status == STATUS_INFO_LENGTH_MISMATCH_VALUE) {
            const size_t grown = std::max<size_t>(state_buffer.size() * 2, needed + 256 * 1024);
            if (grown > MAX_STATE_BUFFER) {
                states_failed = true;
                LOG_WARNING(Common, "profiler: thread states need {} KiB, not counted",
                            grown / 1024);
                return;
            }
            state_buffer.resize(grown);
            return; // next time
        }
        if (status < 0) {
            states_failed = true;
            LOG_WARNING(Common, "profiler: thread states not available (status {:#x})",
                        static_cast<u32>(status));
            return;
        }
        if (!states_logged) {
            states_logged = true;
            LOG_INFO(Common, "profiler: thread states available ({} KiB of process information)",
                     needed / 1024);
        }
        if (thread_by_id_generation != seen_generation) {
            thread_by_id_generation = seen_generation;
            thread_by_id.clear();
            for (u32 index = 0; index < threads.size(); ++index) {
                thread_by_id[threads[index]->id] = index;
            }
        }
        const auto own = static_cast<ULONG_PTR>(GetCurrentProcessId());
        size_t offset = 0;
        while (offset + sizeof(SystemProcessInfo) <= state_buffer.size()) {
            SystemProcessInfo process;
            std::memcpy(&process, state_buffer.data() + offset, sizeof(process));
            if (reinterpret_cast<ULONG_PTR>(process.unique_process_id) == own) {
                const size_t first = offset + sizeof(SystemProcessInfo);
                for (ULONG i = 0; i < process.number_of_threads; ++i) {
                    const size_t at = first + i * sizeof(SystemThreadInfo);
                    if (at + sizeof(SystemThreadInfo) > state_buffer.size()) {
                        break;
                    }
                    SystemThreadInfo info;
                    std::memcpy(&info, state_buffer.data() + at, sizeof(info));
                    const auto id = static_cast<DWORD>(
                        reinterpret_cast<ULONG_PTR>(info.unique_thread));
                    const auto found = thread_by_id.find(id);
                    if (found == thread_by_id.end()) {
                        continue;
                    }
                    // Waits keep their reason; other states (ready, running, standby) do not
                    // have one.
                    const u32 reason = info.thread_state == 5 ? info.wait_reason : 0xff;
                    ++thread_states[{found->second, stalled, info.thread_state, reason}];
                }
                break;
            }
            if (process.next_entry_offset == 0) {
                break;
            }
            offset += process.next_entry_offset;
        }
        state_queries_ns += NowNs() - start;
        ++state_queries;
    }

    bool Capture(ThreadEntry& entry, CONTEXT& context, size_t& copied, ULONG_PTR& origin) {
        LARGE_INTEGER start{}, end{};
        QueryPerformanceCounter(&start);
        const bool ok = CaptureThread(entry, stack_copy, context, copied, origin);
        if (entry.dead) {
            return false;
        }
        QueryPerformanceCounter(&end);
        const u64 elapsed = static_cast<u64>(end.QuadPart - start.QuadPart) * 1'000'000'000ULL /
                            static_cast<u64>(qpc_frequency.QuadPart);
        suspended_ns += elapsed;
        max_suspended_ns = std::max(max_suspended_ns, elapsed);
        ++suspensions;
        return ok;
    }

    size_t Unwind(CONTEXT context, size_t copied, ULONG_PTR origin, DWORD64* frames) {
        return UnwindCopy(context, stack_copy, copied, origin, frames);
    }

    void Sample(u32 thread_index, ThreadEntry& entry, bool waiting, u32 weight, bool stalled) {
        CONTEXT context{};
        size_t copied{};
        ULONG_PTR origin{};
        const u64 capture_start = NowNs();
        if (!entry.capture_backoff.Ready(capture_start)) {
            ++entry.capture_skips;
            return;
        }
        const bool captured = Capture(entry, context, copied, origin);
        // All policy, counters and logging run after Capture has resumed the target.
        const u64 capture_end = NowNs();
        const u64 took = capture_end - capture_start;
        entry.capture_backoff.Observe(capture_end, took);
        if (took > SLOW_CAPTURE_NS) {
            ++entry.slow_captures;
            LOG_WARNING(Common, "profiler: context capture for {} took {} ms; sampling backs off",
                        entry.name, took / 1'000'000);
        }
        if (!captured) {
            return;
        }
        if (!stalled) {
            (waiting ? entry.waiting_samples : entry.running_samples) += weight;
        }
        // A thunk keeps the return address on top of the stack, or under the register it saved.
        // The thread runs again by now, but these are the copy's words.
        u64 thunk_offset{};
        if (!waiting && !stalled && copied >= 2 * sizeof(u64) &&
            InJitThunks(context.Rip, &thunk_offset)) {
            u64 top[2];
            std::memcpy(top, stack_copy, sizeof(top));
            thunk_samples[{thread_index, top[0], top[1]}] += weight;
            thunk_rips[thunk_offset] += weight;
        }
        DWORD64 frames[MAX_FRAMES];
        const size_t depth = Unwind(context, copied, origin, frames);
        u64 hash = 0xcbf29ce484222325ULL ^ (static_cast<u64>(thread_index) << 1) ^
                   static_cast<u64>(waiting ? 1 : 0) ^ (stalled ? 0x5555ULL << 16 : 0);
        for (size_t i = 0; i < depth; ++i) {
            hash = (hash ^ frames[i]) * 0x100000001b3ULL;
        }
        for (u64 probe = hash;; ++probe) {
            const auto it = stack_index.find(probe);
            if (it == stack_index.end()) {
                if (stacks.size() >= MAX_STACKS) {
                    dropped_samples += weight;
                    return;
                }
                stack_index.emplace(probe, stacks.size());
                stacks.push_back({thread_index, waiting, static_cast<u32>(depth), frame_pool.size(),
                                  weight, stalled});
                frame_pool.insert(frame_pool.end(), frames, frames + depth);
                return;
            }
            StackRecord& record = stacks[it->second];
            if (record.thread == thread_index && record.waiting == waiting &&
                record.stalled == stalled &&
                record.depth == depth &&
                std::equal(frames, frames + depth, frame_pool.begin() + record.first_frame)) {
                record.count += weight;
                return;
            }
        }
    }

    /// The module of an address, or [jit] for code outside every module (Dynarmic's code cache).
    const std::string& ModuleName(DWORD64 pc, DWORD64& base) {
        PVOID image_base{};
        RtlPcToFileHeader(reinterpret_cast<PVOID>(pc), &image_base);
        base = reinterpret_cast<DWORD64>(image_base);
        auto [it, inserted] = module_names.try_emplace(base);
        if (inserted) {
            if (image_base == nullptr) {
                it->second = "[jit]";
            } else {
                wchar_t path[MAX_PATH]{};
                const DWORD length =
                    GetModuleFileNameW(static_cast<HMODULE>(image_base), path, MAX_PATH);
                std::wstring_view view{path, length};
                if (const size_t slash = view.find_last_of(L"\\/"); slash != view.npos) {
                    view.remove_prefix(slash + 1);
                }
                for (const wchar_t c : view) {
                    it->second.push_back(c < 0x80 && c != L' ' ? static_cast<char>(c) : '_');
                }
                if (it->second.empty()) {
                    it->second = fmt::format("module_{:x}", base);
                }
            }
        }
        return it->second;
    }

    /// The executable's link time stamp and size, so the PC can tell a PDB of another build.
    static void WriteModuleIdentity(std::FILE* file) {
        const auto* base = reinterpret_cast<const u8*>(GetModuleHandleW(nullptr));
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        std::fputs(fmt::format("executable timestamp 0x{:08x} size 0x{:x}\n",
                               nt->FileHeader.TimeDateStamp, nt->OptionalHeader.SizeOfImage)
                       .c_str(),
                   file);
    }

    void WriteWindow() {
        if (options.nudge_only) {
            const double late_ms =
                late_ns_samples ? static_cast<double>(late_ns_sum) / 1e6 /
                                      static_cast<double>(late_ns_samples)
                                : static_cast<double>(options.stall_ms);
            LOG_INFO(Common,
                     "core nudge: {} ticks with a frame over {:.1f} ms late{}, {} threads nudged "
                     "({:.1f} us held on average, {:.1f} us at most)",
                     stall_ticks, late_ms,
                     options.follow_frame_rate ? " (following the game's frame rate)" : "",
                     suspensions,
                     suspensions ? static_cast<double>(suspended_ns) / 1e3 /
                                       static_cast<double>(suspensions)
                                 : 0.0,
                     static_cast<double>(max_suspended_ns) / 1e3);
            return;
        }
        std::FILE* file = OpenOutput(L"a");
        if (!file) {
            if (!write_failure_logged) {
                write_failure_logged = true;
                LOG_WARNING(Common, "profiler: cannot write {} (error {})",
                            options.output.filename().string(), last_open_error);
            }
            return;
        }
        const double seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - window_start).count();
        const u64 sampler_cpu = CpuTime100ns(GetCurrentThread()) - sampler_cpu_start;
        std::fputs(
            fmt::format("window {} seconds {:.3f} hz {} ticks {} sampler_cpu_ms {:.1f} "
                        "suspensions {} suspended_us_avg {:.1f} suspended_us_max {:.1f} "
                        "stacks {} dropped_samples {} stall_ticks {} state_queries {} "
                        "state_query_us_avg {:.1f}\n",
                        ++window_counter, seconds, options.hz, window_ticks,
                        static_cast<double>(sampler_cpu) / 1e4, suspensions,
                        suspensions ? static_cast<double>(suspended_ns) / 1e3 / suspensions : 0.0,
                        static_cast<double>(max_suspended_ns) / 1e3, stacks.size(),
                        dropped_samples, stall_ticks, state_queries,
                        state_queries ? static_cast<double>(state_queries_ns) / 1e3 / state_queries
                                      : 0.0)
                .c_str(),
            file);
        u64 skipped = 0, slow = 0;
        for (const ThreadEntry* entry : threads) {
            skipped += entry->capture_skips;
            slow += entry->slow_captures;
        }
        std::fputs(fmt::format("capture_coverage cooldown_skips {} slow_captures {}\n",
                               skipped, slow).c_str(), file);
        // Names can change while a thread lives (RegisterCurrentThread again).
        std::vector<std::string> names;
        {
            std::scoped_lock lock{registry_mutex};
            for (ThreadEntry* entry : threads) {
                names.push_back(entry->name);
            }
        }
        for (u32 index = 0; index < threads.size(); ++index) {
            ThreadEntry* const entry = threads[index];
            const u64 cpu = CpuTime100ns(entry->handle);
            const u64 used = cpu >= entry->window_cpu_start ? cpu - entry->window_cpu_start : 0;
            if (Exited(entry->handle)) {
                entry->dead = true;
            }
            if (used == 0 && entry->running_samples == 0 && entry->waiting_samples == 0 &&
                entry->capture_skips == 0 && entry->slow_captures == 0) {
                continue;
            }
            std::fputs(fmt::format("thread {} id {} cpu_ms {:.1f} running {} waiting {}{} "
                                   "capture_skips {} slow_captures {}\n",
                                   names[index], entry->id, static_cast<double>(used) / 1e4,
                                   entry->running_samples, entry->waiting_samples,
                                   entry->dead ? " exited" : "",
                                   entry->capture_skips, entry->slow_captures)
                           .c_str(),
                       file);
        }
        // The system's state of each thread, by tick kind (N: normal, S: a stalled frame).
        for (const auto& [key, count] : thread_states) {
            const auto& [owner, stalled, state, reason] = key;
            std::fputs(fmt::format("threadstate {} {} {} {} {}\n", names[owner],
                                   stalled ? 'S' : 'N', state, reason, count)
                           .c_str(),
                       file);
        }
        // Stacks that differ only in JIT code addresses print alike ("[jit]"): one line each.
        const auto state_of = [](const StackRecord& record) {
            return record.stalled ? (record.waiting ? 'B' : 'S') : record.waiting ? 'W' : 'R';
        };
        struct Merged {
            size_t record;
            u64 count;
            size_t first;
            size_t depth;
        };
        std::vector<Merged> merged;
        std::vector<DWORD64> merged_frames;
        std::unordered_multimap<u64, size_t> merged_index;
        std::vector<DWORD64> normalized;
        for (size_t index = 0; index < stacks.size(); ++index) {
            const StackRecord& record = stacks[index];
            normalized.clear();
            u64 hash = 0xcbf29ce484222325ULL ^ (u64{record.thread} << 8) ^
                       static_cast<u64>(state_of(record));
            for (size_t i = 0; i < record.depth; ++i) {
                DWORD64 base{};
                const DWORD64 pc = frame_pool[record.first_frame + i];
                ModuleName(pc, base);
                normalized.push_back(base == 0 ? 0 : pc);
                hash = (hash ^ normalized.back()) * 0x100000001b3ULL;
            }
            bool found = false;
            const auto [begin, end] = merged_index.equal_range(hash);
            for (auto it = begin; it != end; ++it) {
                Merged& candidate = merged[it->second];
                const StackRecord& other = stacks[candidate.record];
                if (other.thread == record.thread && state_of(other) == state_of(record) &&
                    candidate.depth == normalized.size() &&
                    std::equal(normalized.begin(), normalized.end(),
                               merged_frames.begin() + candidate.first)) {
                    candidate.count += record.count;
                    found = true;
                    break;
                }
            }
            if (!found) {
                merged_index.emplace(hash, merged.size());
                merged.push_back({index, record.count, merged_frames.size(), normalized.size()});
                merged_frames.insert(merged_frames.end(), normalized.begin(), normalized.end());
            }
        }
        std::ranges::sort(merged, [](const Merged& a, const Merged& b) { return a.count > b.count; });
        std::string line;
        for (const Merged& entry : merged) {
            const StackRecord& record = stacks[entry.record];
            line.clear();
            fmt::format_to(std::back_inserter(line), "stack {} {} {} ", names[record.thread],
                           state_of(record), entry.count);
            // Root first, as flame graphs fold them.
            for (size_t i = record.depth; i-- > 0;) {
                const DWORD64 pc = frame_pool[record.first_frame + i];
                DWORD64 base{};
                const std::string& module = ModuleName(pc, base);
                if (base == 0) {
                    line += module;
                } else {
                    fmt::format_to(std::back_inserter(line), "{}+0x{:x}", module, pc - base);
                }
                if (i != 0) {
                    line += ';';
                }
            }
            line += '\n';
            std::fputs(line.c_str(), file);
        }
        WriteGuestCode(file, names);
        std::fputs("end\n", file);
        std::fclose(file);
    }

    /// Which guest code the running samples in JIT code ran: "self" with the leaf in the block,
    /// "calls" inside a callback it made into the emulator.
    void WriteGuestCode(std::FILE* file, const std::vector<std::string>& names) {
        std::vector<JitBlock> blocks;
        {
            std::scoped_lock lock{jit_blocks_mutex};
            blocks = jit_blocks;
        }
        if (blocks.empty()) {
            return;
        }
        std::ranges::stable_sort(blocks, {}, &JitBlock::host);
        const auto find_block = [&blocks](u64 pc) -> const JitBlock* {
            const auto next = std::ranges::upper_bound(blocks, pc, {}, &JitBlock::host);
            if (next == blocks.begin()) {
                return nullptr;
            }
            const JitBlock& block = *std::prev(next);
            return pc < block.host + block.host_size ? &block : nullptr;
        };
        struct Hits {
            u64 end{};
            u64 self{};
            u64 calls{};
        };
        std::map<std::pair<u32, u64>, Hits> hits;
        for (const StackRecord& record : stacks) {
            // Stall-only profiles have stalled samples only: those that ran count.
            if (record.waiting || (record.stalled && !options.stall_only)) {
                continue;
            }
            for (size_t i = 0; i < record.depth; ++i) {
                const DWORD64 pc = frame_pool[record.first_frame + i];
                DWORD64 base{};
                ModuleName(pc, base);
                if (base != 0) {
                    continue;
                }
                if (i == 0 && InJitThunks(pc)) {
                    break; // counted by thunk_samples, for the block that called the thunk
                }
                const JitBlock* const block = find_block(pc);
                // Host code that is no block (Dynarmic's dispatcher, its fallbacks) stays at pc 0.
                Hits& entry = hits[{record.thread, block ? block->guest_pc : 0}];
                entry.end = block ? block->guest_end : 0;
                (i == 0 ? entry.self : entry.calls) += record.count;
                break;
            }
        }
        std::map<u64, std::pair<u64, u64>> totals; // guest pc -> samples, end
        for (const auto& [key, entry] : hits) {
            std::fputs(fmt::format("guest {} 0x{:x} 0x{:x} {} {}\n", names[key.first], key.second,
                                   entry.end, entry.self, entry.calls)
                           .c_str(),
                       file);
            if (key.second != 0) {
                auto& total = totals[key.second];
                total.first += entry.self + entry.calls;
                total.second = entry.end;
            }
        }
        // Where in the thunks the samples fell, and the thunks' code to disassemble them with.
        for (const auto& [offset, samples] : thunk_rips) {
            std::fputs(fmt::format("thunkrip 0x{:x} {}\n", offset, samples).c_str(), file);
        }
        if (!thunk_rips.empty()) {
            std::string hex;
            {
                std::scoped_lock lock{jit_blocks_mutex};
                hex.reserve(jit_thunk_code.size() * 2);
                for (const u8 byte : jit_thunk_code) {
                    hex.push_back("0123456789abcdef"[byte >> 4]);
                    hex.push_back("0123456789abcdef"[byte & 15]);
                }
            }
            std::fputs("thunkcode ", file);
            std::fputs(hex.c_str(), file);
            std::fputs("\n", file);
        }
        std::map<std::pair<u32, u64>, std::pair<u64, u64>> thunk_hits; // caller: samples, end
        for (const auto& [key, samples] : thunk_samples) {
            const auto& [thread_index, first, second] = key;
            const JitBlock* block = find_block(first);
            if (!block) {
                block = find_block(second);
            }
            auto& entry = thunk_hits[{thread_index, block ? block->guest_pc : 0}];
            entry.first += samples;
            entry.second = block ? block->guest_end : 0;
        }
        for (const auto& [key, entry] : thunk_hits) {
            std::fputs(fmt::format("guestthunk {} 0x{:x} 0x{:x} {}\n", names[key.first], key.second,
                                   entry.second, entry.first)
                           .c_str(),
                       file);
            if (key.second != 0) {
                auto& total = totals[key.second];
                total.first += entry.first;
                total.second = entry.second;
            }
        }
        std::scoped_lock lock{guest_reader_mutex};
        if (!guest_reader) {
            return;
        }
        std::fputs(fmt::format("guestbase 0x{:x}\n", guest_code_base).c_str(), file);
        std::vector<std::pair<u64, u64>> hottest; // samples, guest pc
        for (const auto& [pc, total] : totals) {
            hottest.emplace_back(total.first, pc);
        }
        std::ranges::sort(hottest, std::greater{});
        hottest.resize(std::min(hottest.size(), GUEST_CODE_BLOCKS));
        u8 bytes[GUEST_CODE_BYTES];
        for (const auto& [samples, pc] : hottest) {
            const u64 end = totals[pc].second;
            const size_t size = end > pc ? std::min<u64>(end - pc, sizeof(bytes)) : 0;
            if (size == 0 || !guest_reader(pc, bytes, size)) {
                continue;
            }
            std::string line = fmt::format("guestcode 0x{:x} ", pc);
            for (size_t i = 0; i < size; ++i) {
                fmt::format_to(std::back_inserter(line), "{:02x}", bytes[i]);
            }
            line += '\n';
            std::fputs(line.c_str(), file);
        }
        // What the JIT made of them: the newest block compiled for each of those guest pcs.
        if (!options.stall_only) {
            return;
        }
        std::unordered_map<u64, JitBlock> newest;
        {
            std::scoped_lock blocks_lock{jit_blocks_mutex};
            for (const JitBlock& block : jit_blocks) {
                newest[block.guest_pc] = block;
            }
        }
        std::vector<u8> host_bytes;
        for (const auto& [samples, pc] : hottest) {
            const auto found = newest.find(pc);
            if (found == newest.end()) {
                continue;
            }
            const JitBlock& block = found->second;
            host_bytes.resize(std::min<u64>(block.host_size, HOST_CODE_BYTES));
            if (host_bytes.empty() ||
                !CopyGuarded(host_bytes.data(), reinterpret_cast<const void*>(block.host),
                             host_bytes.size())) {
                continue;
            }
            std::string line = fmt::format("hostcode 0x{:x} 0x{:x} {} ", pc, block.host,
                                           block.host_size);
            for (const u8 byte : host_bytes) {
                fmt::format_to(std::back_inserter(line), "{:02x}", byte);
            }
            line += '\n';
            std::fputs(line.c_str(), file);
        }
    }

    Options options;
    std::thread thread;
    HANDLE stop_event{};
    HANDLE timer{};
    LARGE_INTEGER qpc_frequency{[] {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        return frequency;
    }()};

    u8* stack_copy{};
    std::vector<ThreadEntry*> threads;
    u64 seen_generation{~u64{}};
    size_t seen_registry_size{};
    int last_open_error{};
    bool write_failure_logged{};

    std::chrono::steady_clock::time_point window_start;
    u64 window_ticks{};
    u64 sampler_cpu_start{};
    u64 suspended_ns{};
    u64 max_suspended_ns{};
    u64 suspensions{};
    u64 dropped_samples{};
    std::vector<StackRecord> stacks;
    std::unordered_map<u64, size_t> stack_index;
    std::vector<DWORD64> frame_pool;
    u64 stall_ns{};
    u64 stall_ticks{};
    /// follow_frame_rate: the lateness used by each tick of the window, to report its average.
    u64 late_ns_sum{};
    u64 late_ns_samples{};
    u32 stall_tick_counter{};
    // Options::bursts.
    u64 burst_end{}; ///< 0 while none is on
    u64 next_burst{};
    u32 bursts_done{};
    u32 burst_load{};
    u64 burst_frames{}; ///< g_frames when it began
    NtQuerySystemInformationFn query_system_information{};
    std::vector<u8> state_buffer;
    bool states_failed{};
    bool states_logged{};
    u64 state_queries{};
    u64 state_queries_ns{};
    std::unordered_map<DWORD, u32> thread_by_id;
    u64 thread_by_id_generation{~u64{}};
    /// thread, stalled, state, wait reason: ticks seen.
    std::map<std::tuple<u32, bool, u32, u32>, u64> thread_states;
    std::map<std::tuple<u32, u64, u64>, u64> thunk_samples; // thread, top two stack words
    std::map<u64, u64> thunk_rips; // offset into the thunks: samples
    std::unordered_map<DWORD64, std::string> module_names;
};

std::mutex sampler_mutex;
std::unique_ptr<Sampler> sampler;

} // Anonymous namespace

void RegisterCurrentThread(std::string_view name) {
    const DWORD id = GetCurrentThreadId();
    std::scoped_lock lock{registry_mutex};
    for (const auto& entry : registry) {
        // Thread ids are reused: an entry with this id is this thread only while its own lives.
        if (entry->id == id && !entry->dead && !Exited(entry->handle)) {
            entry->name = SanitizeName(name);
            return;
        }
    }
    HANDLE handle{};
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &handle,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                         FALSE, 0)) {
        return;
    }
    auto entry = std::make_unique<ThreadEntry>();
    entry->name = SanitizeName(name);
    entry->handle = handle;
    entry->id = id;
    GetCurrentThreadStackLimits(&entry->stack_low, &entry->stack_high);
    registry.push_back(std::move(entry));
    ++registry_generation;
}

void Start(const Options& options) {
    std::scoped_lock lock{sampler_mutex};
    if (sampler) {
        return;
    }
    {
        // Threads of earlier sessions (the library runs several games in one process).
        std::scoped_lock registry_lock{registry_mutex};
        std::erase_if(registry, [](const std::unique_ptr<ThreadEntry>& entry) {
            const bool exited = entry->dead || Exited(entry->handle);
            if (exited) {
                CloseHandle(entry->handle);
            }
            return exited;
        });
        ++registry_generation;
    }
    sampler = std::make_unique<Sampler>(options);
}

void Stop() {
    std::scoped_lock lock{sampler_mutex};
    sampler.reset();
}

bool Running() {
    std::scoped_lock lock{sampler_mutex};
    return sampler != nullptr;
}

void NoteJitBlock(const void* host, size_t host_size, u64 guest_pc, u64 guest_end) {
    std::scoped_lock lock{jit_blocks_mutex};
    jit_blocks.push_back({reinterpret_cast<u64>(host), host_size, guest_pc, guest_end});
}

void NoteJitThunks(const void* host, size_t host_size) {
    const u64 start = reinterpret_cast<u64>(host);
    std::scoped_lock lock{jit_blocks_mutex};
    jit_thunks.emplace_back(start, start + host_size);
    if (jit_thunk_code.empty()) {
        const u8* const bytes = static_cast<const u8*>(host);
        jit_thunk_code.assign(bytes, bytes + host_size);
    }
}

void ClearJitBlocks() {
    std::scoped_lock lock{jit_blocks_mutex};
    jit_blocks = {};
    jit_thunks = {};
    jit_thunk_code = {};
}

void SetGuestCodeReader(GuestCodeReader reader, u64 code_base) {
    std::scoped_lock lock{guest_reader_mutex};
    guest_reader = std::move(reader);
    guest_code_base = code_base;
}

void NoteFrame() {
    g_last_frame_ns.store(NowNs(), std::memory_order_relaxed);
    g_frames.fetch_add(1, std::memory_order_relaxed);
}

void NoteFrameLoad(u32 load) {
    g_frame_load.store(load, std::memory_order_relaxed);
}

void NoteSwapInterval(u32 swap_interval) {
    g_swap_interval.store(swap_interval, std::memory_order_relaxed);
}

u64 LastFrameNs() {
    return g_last_frame_ns.load(std::memory_order_relaxed);
}

u64 SteadyNs() {
    return NowNs();
}

std::vector<ThreadStack> CaptureStacks() {
    // One copy buffer for the process, taken once: a freeze report is rare. The registry lock is
    // held throughout so no entry goes away; nothing allocates while a thread is suspended, only
    // after it was resumed.
    static u8* const copy = static_cast<u8*>(
        VirtualAlloc(nullptr, MAX_STACK_COPY + COPY_SLACK, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    std::vector<ThreadStack> stacks;
    std::scoped_lock lock{registry_mutex};
    stacks.reserve(registry.size());
    DWORD64 frames[MAX_FRAMES];
    for (const auto& entry : registry) {
        // Suspending the calling thread would never return.
        if (entry->id == GetCurrentThreadId() || entry->dead || Exited(entry->handle)) {
            continue;
        }
        CONTEXT context{};
        size_t copied{};
        ULONG_PTR origin{};
        if (!CaptureThread(*entry, copy, context, copied, origin)) {
            continue;
        }
        const size_t depth = UnwindCopy(context, copy, copied, origin, frames);
        stacks.push_back({entry->name, entry->id, {frames, frames + depth}});
    }
    return stacks;
}

} // namespace Common::SamplingProfiler
