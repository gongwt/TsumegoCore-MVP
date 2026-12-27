#include <gtest/gtest.h>

#ifdef _WIN32

#include <windows.h>
#include <tlhelp32.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/process/v2/process.hpp>
#include <boost/process/v2/start_dir.hpp>
#include <boost/process/v2/stdio.hpp>

#include "engine/win_job_guard.hpp"

namespace {

namespace process = boost::process::v2;
using namespace tsumego::v1;
using namespace std::chrono_literals;

struct ScopedHandle {
    HANDLE h = nullptr;

    ScopedHandle() = default;
    explicit ScopedHandle(HANDLE handle) : h(handle) {}
    ~ScopedHandle() { Reset(); }

    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;

    ScopedHandle(ScopedHandle&& other) noexcept : h(other.h) { other.h = nullptr; }
    ScopedHandle& operator=(ScopedHandle&& other) noexcept {
        if (this != &other) {
            Reset();
            h = other.h;
            other.h = nullptr;
        }
        return *this;
    }

    void Reset() {
        if (h != nullptr && h != INVALID_HANDLE_VALUE) {
            ::CloseHandle(h);
        }
        h = nullptr;
    }

    HANDLE get() const { return h; }
};

[[noreturn]] void Sleeper() {
    for (;;) {
        ::Sleep(1000);
    }
}

std::wstring SelfModulePath() {
    std::wstring buf(32768, L'\0');
    const DWORD len = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (len == 0 || static_cast<std::size_t>(len) >= buf.size()) {
        return {};
    }
    buf.resize(len);
    return buf;
}

// Runs in the role process immediately on entry: spawns a grandchild before any handshake, then publishes
// both PIDs atomically. Both are unresponsive sleepers: cleanup must come from the Job Object, not goodwill.
int ChildRoleMain(const std::wstring& ready_name) {
    const std::wstring self = SelfModulePath();
    if (self.empty()) {
        return 2;
    }
    std::wstring cmd = L"\"" + self + L"\" --lc-grandchild";
    std::vector<wchar_t> mutable_cmd(cmd.begin(), cmd.end());
    mutable_cmd.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!::CreateProcessW(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                          nullptr, nullptr, &si, &pi)) {
        return 3;
    }
    const unsigned long grandchild_pid = pi.dwProcessId;
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);

    const std::filesystem::path ready(ready_name);
    const std::filesystem::path tmp = ready.wstring() + L".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << static_cast<unsigned long>(::GetCurrentProcessId()) << ' ' << grandchild_pid << '\n';
        out.flush();
        if (!out) {
            ::DeleteFileW(tmp.c_str());
            return 4;
        }
    }
    if (!::MoveFileExW(tmp.c_str(), ready.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        ::DeleteFileW(tmp.c_str());
        return 5;
    }
    Sleeper();
}

std::size_t CountCurrentThreads() {
    const DWORD pid = ::GetCurrentProcessId();
    ScopedHandle snapshot(::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0));
    if (snapshot.get() == INVALID_HANDLE_VALUE) {
        return 0;
    }
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    std::size_t count = 0;
    if (::Thread32First(snapshot.get(), &te)) {
        do {
            if (te.th32OwnerProcessID == pid) {
                ++count;
            }
        } while (::Thread32Next(snapshot.get(), &te));
    }
    return count;
}

DWORD CurrentHandleCount() {
    DWORD handles = 0;
    ::GetProcessHandleCount(::GetCurrentProcess(), &handles);
    return handles;
}

bool WaitPidsInFile(const std::filesystem::path& ready, unsigned long& child_pid, unsigned long& gc_pid) {
    const auto deadline = std::chrono::steady_clock::now() + 20s;
    while (std::chrono::steady_clock::now() < deadline) {
        std::ifstream in(ready, std::ios::binary);
        unsigned long c = 0;
        unsigned long g = 0;
        if (in >> c >> g && c != 0 && g != 0) {
            child_pid = c;
            gc_pid = g;
            return true;
        }
        std::this_thread::sleep_for(20ms);
    }
    return false;
}

struct CycleResult {
    unsigned long child_pid = 0;
    unsigned long gc_pid = 0;
    DWORD child_exit = 0;
    DWORD gc_exit = 0;
    bool both_exited = false;
    bool terminate_all_used = false;
};

CycleResult RunOneCycle(const std::filesystem::path& self_exe, unsigned int sequence, bool use_terminate_all) {
    CycleResult out;
    out.terminate_all_used = use_terminate_all;
    const std::filesystem::path dir = std::filesystem::temp_directory_path()
        / (L"tsumego_lc_" + std::to_wstring(::GetCurrentProcessId()) + L"_" + std::to_wstring(sequence));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir);

    WinJobGuard job;
    std::string error;
    if (!job.Create(error)) {
        std::fprintf(stderr, "WinJobGuard::Create failed: %s\n", error.c_str());
        std::filesystem::remove_all(dir, ec);
        return out;
    }
    const std::filesystem::path ready = dir / L"ready.txt";
    {
        boost::asio::io_context io;
        process::process child(
            io, process::filesystem::path(self_exe.wstring()),
            std::vector<std::string>{"--lc-parent-child", "ready.txt"},
            process::process_start_dir(process::filesystem::path(dir.wstring())),
            process::process_stdio{nullptr, nullptr, nullptr},
            JobOnCreate{job.native_handle()});

        if (!WaitPidsInFile(ready, out.child_pid, out.gc_pid)) {
            std::fprintf(stderr, "child never published grandchild PIDs\n");
            return out;
        }
        ScopedHandle h_child(::OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, out.child_pid));
        ScopedHandle h_gc(::OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, out.gc_pid));
        if (h_child.get() == nullptr || h_gc.get() == nullptr) {
            std::fprintf(stderr, "OpenProcess failed for spawned PIDs\n");
            return out;
        }
        BOOL in_job_child = FALSE;
        BOOL in_job_gc = FALSE;
        const HANDLE job_handle = static_cast<HANDLE>(job.native_handle());
        if (!::IsProcessInJob(child.native_handle(), job_handle, &in_job_child)
            || !::IsProcessInJob(h_gc.get(), job_handle, &in_job_gc)
            || !in_job_child || !in_job_gc) {
            std::fprintf(stderr, "IsProcessInJob false: child=%d gc=%d\n",
                         static_cast<int>(in_job_child), static_cast<int>(in_job_gc));
            return out;
        }
        JOBOBJECT_BASIC_ACCOUNTING_INFORMATION acct{};
        if (!::QueryInformationJobObject(job_handle, JobObjectBasicAccountingInformation, &acct,
                                         static_cast<DWORD>(sizeof(acct)), nullptr)
            || acct.ActiveProcesses < 2) {
            std::fprintf(stderr, "job ActiveProcesses below 2\n");
            return out;
        }

        if (use_terminate_all) {
            job.TerminateAll();
        } else {
            job.Close();
        }
        const DWORD wait_child = ::WaitForSingleObject(h_child.get(), 5000);
        const DWORD wait_gc = ::WaitForSingleObject(h_gc.get(), 5000);
        const bool exited = (wait_child == WAIT_OBJECT_0 && wait_gc == WAIT_OBJECT_0);
        ::GetExitCodeProcess(h_child.get(), &out.child_exit);
        ::GetExitCodeProcess(h_gc.get(), &out.gc_exit);
        if (exited && use_terminate_all && (out.child_exit != 1 || out.gc_exit != 1)) {
            std::fprintf(stderr, "TerminateAll exit codes %lu/%lu expected 1\n",
                         static_cast<unsigned long>(out.child_exit), static_cast<unsigned long>(out.gc_exit));
            return out;
        }
        out.both_exited = exited;
    }
    std::filesystem::remove_all(dir, ec);
    return out;
}

} // namespace

TEST(ProcessLifecycleTest, AtomicJobMembershipCoversChildAndImmediateGrandchildAndCloseReapsBoth) {
    const std::filesystem::path self_exe = SelfModulePath();
    ASSERT_FALSE(self_exe.empty());

    const DWORD handles_before = CurrentHandleCount();
    const std::size_t threads_before = CountCurrentThreads();
    const CycleResult result = RunOneCycle(self_exe, 900001, false);

    std::cout << "LC_SINGLE {\"child_pid\":" << result.child_pid << ",\"gc_pid\":" << result.gc_pid
              << ",\"both_exited\":" << (result.both_exited ? "true" : "false")
              << ",\"child_exit\":" << result.child_exit << ",\"gc_exit\":" << result.gc_exit
              << ",\"handles_before\":" << handles_before << ",\"handles_after\":" << CurrentHandleCount()
              << ",\"threads_before\":" << threads_before << ",\"threads_after\":" << CountCurrentThreads() << "}\n";

    EXPECT_TRUE(result.both_exited) << "job close did not reap both wedged processes within 5 s";
    EXPECT_NE(result.child_exit, static_cast<DWORD>(STILL_ACTIVE));
    EXPECT_NE(result.gc_exit, static_cast<DWORD>(STILL_ACTIVE));
}

TEST(ProcessLifecycleTest, RepeatedTerminateAndCloseCyclesDoNotLeakHandlesThreadsOrProcesses) {
    const std::filesystem::path self_exe = SelfModulePath();
    ASSERT_FALSE(self_exe.empty());

    for (unsigned int i = 0; i < 3; ++i) {
        const CycleResult warm = RunOneCycle(self_exe, 100 + i, (i % 2) == 1);
        ASSERT_TRUE(warm.both_exited) << "warmup cycle " << i << " failed to clean up";
    }
    std::this_thread::sleep_for(100ms);
    const DWORD base_handles = CurrentHandleCount();
    const std::size_t base_threads = CountCurrentThreads();

    std::vector<CycleResult> runs;
    for (unsigned int i = 0; i < 16; ++i) {
        runs.push_back(RunOneCycle(self_exe, 1000 + i, (i % 2) == 1));
    }
    std::this_thread::sleep_for(100ms);
    const DWORD after_handles = CurrentHandleCount();
    const std::size_t after_threads = CountCurrentThreads();

    std::cout << "LC_STRESS {\"cycles\":" << runs.size() << ",\"base_handles\":" << base_handles
              << ",\"after_handles\":" << after_handles
              << ",\"handle_delta\":" << (static_cast<long>(after_handles) - static_cast<long>(base_handles))
              << ",\"base_threads\":" << base_threads << ",\"after_threads\":" << after_threads << ",\"runs\":[";
    for (std::size_t i = 0; i < runs.size(); ++i) {
        const CycleResult& r = runs[i];
        if (i != 0) {
            std::cout << ',';
        }
        std::cout << "{\"child_pid\":" << r.child_pid << ",\"gc_pid\":" << r.gc_pid
                  << ",\"child_exit\":" << r.child_exit << ",\"gc_exit\":" << r.gc_exit
                  << ",\"exited\":" << (r.both_exited ? "true" : "false") << '}';
    }
    std::cout << "]}\n";

    for (std::size_t i = 0; i < runs.size(); ++i) {
        EXPECT_TRUE(runs[i].both_exited) << "cycle " << i << " left a process running";
    }
    EXPECT_LE(static_cast<long>(after_handles), static_cast<long>(base_handles) + 4L)
        << "handle count grew across repeated job close/terminate cycles";
    EXPECT_LE(after_threads, base_threads + 2U) << "thread count grew across repeated cycles";
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc >= 2 && std::string(argv[1]) == "--lc-grandchild") {
        Sleeper();
    }
    if (argc >= 3 && std::string(argv[1]) == "--lc-parent-child") {
        const char* name = argv[2];
        const std::wstring wide_name(name, name + std::char_traits<char>::length(name));
        return ChildRoleMain(wide_name);
    }
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

#elif defined(__linux__)

#include <cerrno>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "engine/parent_death_signal.hpp"

namespace {

int WaitForChild(const ::pid_t child, int& status) {
    for (;;) {
        const ::pid_t result = ::waitpid(child, &status, 0);
        if (result == child) {
            return 0;
        }
        if (result < 0 && errno == EINTR) {
            continue;
        }
        return errno;
    }
}

} // namespace

TEST(ProcessLifecycleTest, ParentDeathHookUsesPidCapturedBeforeFork) {
    const tsumego::v1::ParentDeathSignalOnLinux hook;
    ASSERT_EQ(hook.expected_parent, ::getpid());
    const ::pid_t child = ::fork();
    ASSERT_GE(child, 0) << "fork failed";
    if (child == 0) {
        const boost::system::error_code error = hook.Apply(hook.expected_parent);
        ::_exit(error ? 2 : 0);
    }
    int status = 0;
    ASSERT_EQ(WaitForChild(child, status), 0);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
}

TEST(ProcessLifecycleTest, ParentDeathHookRejectsAReplacedParentBeforeExec) {
    const tsumego::v1::ParentDeathSignalOnLinux hook;
    const ::pid_t replaced_parent = ::getppid();
    ASSERT_NE(replaced_parent, ::getpid());
    const ::pid_t child = ::fork();
    ASSERT_GE(child, 0) << "fork failed";
    if (child == 0) {
        const boost::system::error_code error = hook.Apply(replaced_parent);
        ::_exit(error ? 2 : 0);
    }
    int status = 0;
    ASSERT_EQ(WaitForChild(child, status), 0);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 1);
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

#endif // _WIN32 / __linux__
