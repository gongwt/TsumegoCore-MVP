#include "engine/win_job_guard.hpp"

#ifdef _WIN32

#include <windows.h>
#include <jobapi2.h>

#include <utility>

namespace tsumego::v1 {
namespace {

std::string SystemError(const char* what, const DWORD code) {
    return std::string(what) + " failed with Windows error " + std::to_string(code);
}

} // namespace

WinJobGuard::~WinJobGuard() {
    Close();
}

bool WinJobGuard::Create(std::string& error) {
    if (handle_ != nullptr) {
        return true;
    }
    HANDLE job = ::CreateJobObjectW(nullptr, nullptr);
    if (job == nullptr) {
        error = SystemError("CreateJobObjectW", ::GetLastError());
        return false;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) == 0) {
        error = SystemError("SetInformationJobObject", ::GetLastError());
        ::CloseHandle(job);
        return false;
    }
    handle_ = job;
    return true;
}

bool WinJobGuard::Assign(void* process, std::string& error) {
    if (handle_ == nullptr && !Create(error)) {
        return false;
    }
    // 不设 breakaway：被托管进程的子进程留在作业内，主进程异常退出时一并回收。
    if (::AssignProcessToJobObject(static_cast<HANDLE>(handle_), static_cast<HANDLE>(process)) == 0) {
        error = SystemError("AssignProcessToJobObject", ::GetLastError());
        return false;
    }
    return true;
}

void WinJobGuard::TerminateAll() {
    if (handle_ != nullptr) {
        ::TerminateJobObject(static_cast<HANDLE>(handle_), 1);
    }
}

void WinJobGuard::Close() {
    const HANDLE job = static_cast<HANDLE>(std::exchange(handle_, nullptr));
    if (job != nullptr) {
        // 关闭本身就是终止：系统先结束作业内的进程，再释放作业。
        ::CloseHandle(job);
    }
}

} // namespace tsumego::v1

#endif // _WIN32
