#pragma once

#include <cerrno>
#include <signal.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/prctl.h>
#endif

#include <boost/process/v2/default_launcher.hpp>
#include <boost/system/error_code.hpp>

namespace tsumego::v1 {

struct ParentDeathSignalOnLinux {
    const ::pid_t expected_parent = ::getpid();

    static boost::system::error_code Apply(const ::pid_t expected) {
#if defined(__linux__)
        if (::getppid() != expected) {
            ::_exit(1);
        }
        if (::prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) != 0) {
            return boost::system::error_code(errno, boost::system::system_category());
        }
        if (::getppid() != expected) {
            ::_exit(1);
        }
#else
        (void)expected;
#endif
        return {};
    }

    template <typename CmdLine>
    boost::system::error_code on_exec_setup(boost::process::v2::posix::default_launcher&,
                                            const boost::process::v2::filesystem::path&, CmdLine&&) const {
        return Apply(expected_parent);
    }
};

} // namespace tsumego::v1
