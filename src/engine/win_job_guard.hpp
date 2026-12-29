#pragma once

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <string>

#include <boost/process/v2/windows/default_launcher.hpp>
#include <boost/system/error_code.hpp>

namespace tsumego::v1 {

// T3.3 / T8.3：Windows Job Object 托管。作业带 JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE：作业的最后一个句柄一关闭
// （尤其是持有它的主进程崩溃或被强杀时），系统就终止作业内的全部进程，引擎不会残留着占用显存。
// 生产客户端先用 JobOnCreate 在 CreateProcess 时原子放入作业，引擎及其子进程从第一条指令起就在作业内。
class WinJobGuard {
public:
    WinJobGuard() = default;
    WinJobGuard(const WinJobGuard&) = delete;
    WinJobGuard& operator=(const WinJobGuard&) = delete;
    ~WinJobGuard();

    // 创建作业并设置 kill-on-close。失败时 error 说明系统原因，对象保持无效。
    [[nodiscard]] bool Create(std::string& error);
    // 手动把一个已有进程（HANDLE）放进作业；生产启动路径用 JobOnCreate 在创建时原子完成，避免窗口期。
    [[nodiscard]] bool Assign(void* process, std::string& error);
    // 立即终止作业内的全部进程。
    void TerminateAll();
    // 关闭句柄；因为带 kill-on-close，这同样终止作业内的全部进程。
    void Close();

    [[nodiscard]] bool valid() const noexcept { return handle_ != nullptr; }
    [[nodiscard]] void* native_handle() const noexcept { return handle_; }

private:
    void* handle_ = nullptr;  // HANDLE
};

// Boost.Process v2 initializer：CreateProcessW 之前把 PROC_THREAD_ATTRIBUTE_JOB_LIST 写入属性列表。
// 预留 4 个属性槽：Boost 的 process_stdio 随后还会用同一列表加入 PROC_THREAD_ATTRIBUTE_HANDLE_LIST，
// 而 Boost 默认 get_thread_attribute_list 只按 1 槽初始化，若先调它会放不下第二个属性。
struct JobOnCreate {
    void* job_handle = nullptr;

    template <typename CmdLine>
    boost::system::error_code on_setup(boost::process::v2::windows::default_launcher& launcher,
                                      const boost::process::v2::filesystem::path&,
                                      CmdLine&&) const {
        if (job_handle == nullptr) {
            return boost::system::error_code(ERROR_INVALID_HANDLE, boost::system::system_category());
        }
        launcher.creation_flags |= EXTENDED_STARTUPINFO_PRESENT;
        if (launcher.startup_info.lpAttributeList == nullptr) {
            constexpr DWORD kAttributeCapacity = 4;
            SIZE_T size = 0;
            if (::InitializeProcThreadAttributeList(nullptr, kAttributeCapacity, 0, &size) != 0
                || ::GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
                return boost::system::error_code(static_cast<int>(::GetLastError()),
                                                 boost::system::system_category());
            }
            void* storage = ::HeapAlloc(::GetProcessHeap(), 0, size);
            if (storage == nullptr) {
                return boost::system::error_code(ERROR_OUTOFMEMORY, boost::system::system_category());
            }
            auto list = static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage);
            if (!::InitializeProcThreadAttributeList(list, kAttributeCapacity, 0, &size)) {
                const DWORD code = ::GetLastError();
                ::HeapFree(::GetProcessHeap(), 0, storage);
                return boost::system::error_code(static_cast<int>(code), boost::system::system_category());
            }
            launcher.proc_attribute_list_storage.reset(list);
            launcher.startup_info.lpAttributeList = launcher.proc_attribute_list_storage.get();
        }
        // UpdateProcThreadAttribute keeps the lpValue address for PROC_THREAD_ATTRIBUTE_JOB_LIST and the
        // kernel reads it during CreateProcessW, after on_setup has returned. A stack-local HANDLE here
        // dangles by then (observed as CreateProcessW ERROR_INVALID_HANDLE). Use a thread-local slot:
        // default_launcher calls CreateProcessW synchronously on this thread before any other launch on it.
        static thread_local HANDLE job_value_for_launch = nullptr;
        job_value_for_launch = static_cast<HANDLE>(job_handle);
        if (!::UpdateProcThreadAttribute(launcher.startup_info.lpAttributeList, 0,
                                         PROC_THREAD_ATTRIBUTE_JOB_LIST, &job_value_for_launch,
                                         sizeof(HANDLE), nullptr, nullptr)) {
            return boost::system::error_code(static_cast<int>(::GetLastError()),
                                             boost::system::system_category());
        }
        return {};
    }
};

} // namespace tsumego::v1

#endif // _WIN32
