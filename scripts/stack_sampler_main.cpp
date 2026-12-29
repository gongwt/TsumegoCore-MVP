// Windows default-stack observer: launches a child unchanged, samples each thread's RSP against its TEB
// stack base until child exit, and prints sampled peak usage plus the PE stack reserve/commit settings.
// The sampled peak is a high-frequency observation lower bound, never a static upper-bound proof.
#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <winternl.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <iostream>
#include <string>
#include <vector>

namespace {

struct HandleGuard {
    HANDLE h = nullptr;
    explicit HandleGuard(HANDLE handle) : h(handle) {}
    ~HandleGuard() { Reset(); }
    void Reset() {
        if (h != nullptr && h != INVALID_HANDLE_VALUE) {
            ::CloseHandle(h);
        }
        h = nullptr;
    }
    HandleGuard(const HandleGuard&) = delete;
    HandleGuard& operator=(const HandleGuard&) = delete;
};

struct TebPrefix {
    void* exception_list;
    std::uint8_t* stack_base;
    std::uint8_t* stack_limit;
};

struct ThreadBasicInfoLocal {
    long exit_status;
    void* teb_base_address;
    struct { void* process_id; void* thread_id; } client_id;
    std::uintptr_t affinity_mask;
    long priority;
    long base_priority;
};

static_assert(offsetof(TebPrefix, stack_base) == 8, "x64 NT_TIB StackBase offset must be 8");
static_assert(sizeof(ThreadBasicInfoLocal) == 48, "x64 THREAD_BASIC_INFORMATION layout size");
static_assert(offsetof(ThreadBasicInfoLocal, teb_base_address) == 8, "x64 THREAD_BASIC_INFORMATION Teb offset");

std::wstring QuoteArg(const std::wstring& arg) {
    std::wstring out = L"\"";
    unsigned backslashes = 0;
    for (const wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
        } else if (ch == L'"') {
            out.append(static_cast<std::size_t>(backslashes) * 2U + 1U, L'\\');
            out.push_back(ch);
            backslashes = 0;
        } else {
            out.append(backslashes, L'\\');
            backslashes = 0;
            out.push_back(ch);
        }
    }
    out.append(static_cast<std::size_t>(backslashes) * 2U, L'\\');
    out.push_back(L'"');
    return out;
}

bool ReadPeStackSizes(const std::wstring& exe_path, std::uint64_t& reserve, std::uint64_t& commit) {
    HandleGuard file(::CreateFileW(exe_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL, nullptr));
    if (file.h == INVALID_HANDLE_VALUE) {
        return false;
    }
    std::vector<unsigned char> buf(65536, 0);
    DWORD read = 0;
    if (!::ReadFile(file.h, buf.data(), static_cast<DWORD>(buf.size()), &read, nullptr) || read < sizeof(IMAGE_DOS_HEADER)) {
        return false;
    }
    IMAGE_DOS_HEADER dos{};
    std::memcpy(&dos, buf.data(), sizeof(dos));
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0) {
        return false;
    }
    const std::size_t nt_off = static_cast<std::size_t>(dos.e_lfanew);
    if (nt_off + sizeof(IMAGE_NT_HEADERS64) > static_cast<std::size_t>(read)) {
        return false;
    }
    IMAGE_NT_HEADERS64 nt{};
    std::memcpy(&nt, buf.data() + nt_off, sizeof(nt));
    if (nt.Signature != IMAGE_NT_SIGNATURE || nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return false;
    }
    reserve = nt.OptionalHeader.SizeOfStackReserve;
    commit = nt.OptionalHeader.SizeOfStackCommit;
    return true;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 5) {
        std::cerr << "usage: stack_sampler <interval-ms> <child-log> -- <child-exe> [args...]\n";
        return 2;
    }
    const unsigned long interval_ms = std::wcstoul(argv[1], nullptr, 10);
    const std::wstring child_log(argv[2]);
    if (std::wcscmp(argv[3], L"--") != 0) {
        std::cerr << "missing -- separator\n";
        return 2;
    }
    const int sep = 4;
    const std::wstring exe_path(argv[sep]);

    std::wstring cmdline;
    for (int i = sep; i < argc; ++i) {
        if (!cmdline.empty()) {
            cmdline.push_back(L' ');
        }
        cmdline += QuoteArg(argv[i]);
    }

    std::uint64_t stack_reserve = 0;
    std::uint64_t stack_commit = 0;
    if (!ReadPeStackSizes(exe_path, stack_reserve, stack_commit)) {
        std::cerr << "cannot read PE stack header from child exe\n";
        return 2;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HandleGuard child_log_handle(::CreateFileW(child_log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa,
                                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    HandleGuard stdin_nul(::CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (child_log_handle.h == INVALID_HANDLE_VALUE || stdin_nul.h == INVALID_HANDLE_VALUE) {
        std::cerr << "cannot open child stdin/log handles\n";
        return 2;
    }

    std::vector<wchar_t> mutable_cmd(cmdline.begin(), cmdline.end());
    mutable_cmd.push_back(L'\0');
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = stdin_nul.h;
    si.hStdOutput = child_log_handle.h;
    si.hStdError = child_log_handle.h;
    PROCESS_INFORMATION pi{};

    if (!::CreateProcessW(exe_path.c_str(), mutable_cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                          nullptr, nullptr, &si, &pi)) {
        std::cerr << "CreateProcessW failed: " << ::GetLastError() << '\n';
        return 2;
    }
    HandleGuard h_process(pi.hProcess);
    HandleGuard h_thread(pi.hThread);
    const DWORD child_pid = pi.dwProcessId;
    child_log_handle.Reset();
    stdin_nul.Reset();

    std::uint64_t max_used = 0;
    std::size_t max_threads_seen = 0;
    std::uint64_t thread_samples = 0;
    std::uint64_t polls = 0;

    auto sample_once = [&]() {
        HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap == INVALID_HANDLE_VALUE) {
            return;
        }
        HandleGuard snap_guard(snap);
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        std::size_t this_poll_threads = 0;
        if (::Thread32First(snap, &te)) {
            do {
                if (te.th32OwnerProcessID != child_pid) {
                    continue;
                }
                HandleGuard ht(::OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                                            FALSE, te.th32ThreadID));
                if (ht.h == nullptr) {
                    continue;
                }
                const DWORD prev_suspend = ::SuspendThread(ht.h);
                if (prev_suspend == static_cast<DWORD>(-1)) {
                    continue;
                }
                CONTEXT ctx{};
                ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
                const BOOL got_ctx = ::GetThreadContext(ht.h, &ctx);
                ::ResumeThread(ht.h);
                if (!got_ctx) {
                    continue;
                }
                ThreadBasicInfoLocal tbi{};
                ULONG returned = 0;
                if (NtQueryInformationThread(ht.h, static_cast<THREADINFOCLASS>(0), &tbi,
                                             static_cast<ULONG>(sizeof(tbi)), &returned) != 0
                    || tbi.teb_base_address == nullptr) {
                    continue;
                }
                TebPrefix teb{};
                SIZE_T read_bytes = 0;
                const SIZE_T want_bytes = offsetof(TebPrefix, stack_limit) + sizeof(void*);
                if (!::ReadProcessMemory(h_process.h, tbi.teb_base_address, &teb, want_bytes, &read_bytes)
                    || read_bytes < want_bytes) {
                    continue;
                }
                const auto base = reinterpret_cast<std::uintptr_t>(teb.stack_base);
                const auto limit = reinterpret_cast<std::uintptr_t>(teb.stack_limit);
                const auto rsp = static_cast<std::uintptr_t>(ctx.Rsp);
                if (base != 0 && rsp <= base && rsp >= limit && (base - rsp) <= (1ULL << 30)) {
                    const std::uint64_t used = static_cast<std::uint64_t>(base - rsp);
                    if (used > max_used) {
                        max_used = used;
                    }
                    ++thread_samples;
                    ++this_poll_threads;
                }
            } while (::Thread32Next(snap, &te));
        }
        if (this_poll_threads > max_threads_seen) {
            max_threads_seen = this_poll_threads;
        }
        ++polls;
    };

    sample_once();
    while (::WaitForSingleObject(h_process.h, interval_ms) != WAIT_OBJECT_0) {
        sample_once();
    }
    sample_once();

    DWORD exit_code = 0;
    ::GetExitCodeProcess(h_process.h, &exit_code);
    std::cout << "STACK_SAMPLE {\"child_pid\":" << child_pid
              << ",\"child_exit_code\":" << exit_code
              << ",\"size_of_stack_reserve\":" << stack_reserve
              << ",\"size_of_stack_commit\":" << stack_commit
              << ",\"sampled_peak_stack_bytes\":" << max_used
              << ",\"max_threads_sampled\":" << max_threads_seen
              << ",\"thread_samples\":" << thread_samples
              << ",\"polls\":" << polls
              << ",\"interval_ms\":" << interval_ms << "}\n";
    return 0;
}

#else
#include <iostream>
int main() {
    std::cerr << "stack_sampler is Windows-only\n";
    return 2;
}
#endif
