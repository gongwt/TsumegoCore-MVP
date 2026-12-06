#pragma once

#ifdef _WIN32

#include <string>

namespace tsumego::v1 {

// T3.3：Windows Job Object 托管。作业带 JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE：作业的最后一个句柄一关闭
// （尤其是持有它的主进程崩溃或被强杀时），系统就终止作业内的全部进程，引擎不会残留着占用显存。
// 引擎启动后立刻 Assign，之后它拉起的子进程自动进入同一个作业。
class WinJobGuard {
public:
    WinJobGuard() = default;
    WinJobGuard(const WinJobGuard&) = delete;
    WinJobGuard& operator=(const WinJobGuard&) = delete;
    ~WinJobGuard();

    // 创建作业并设置 kill-on-close。失败时 error 说明系统原因，对象保持无效。
    [[nodiscard]] bool Create(std::string& error);
    // 把一个刚启动的进程（HANDLE）放进作业。
    [[nodiscard]] bool Assign(void* process, std::string& error);
    // 立即终止作业内的全部进程。
    void TerminateAll();
    // 关闭句柄；因为带 kill-on-close，这同样终止作业内的全部进程。
    void Close();

    [[nodiscard]] bool valid() const noexcept { return handle_ != nullptr; }

private:
    void* handle_ = nullptr;  // HANDLE
};

} // namespace tsumego::v1

#endif // _WIN32
