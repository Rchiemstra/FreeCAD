// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <system_error>

#if defined(__linux__)
# include <sys/wait.h>
# include <unistd.h>
#endif

namespace
{

#if defined(__linux__)
TEST(SaveLockAnchorGate, PassesOnThisBuild)
{
    const auto self = std::filesystem::read_symlink("/proc/self/exe");
    const auto probe = self.parent_path() / "save_lock_probe";
    ASSERT_TRUE(std::filesystem::is_regular_file(probe)) << probe;

    const auto workdir = std::filesystem::temp_directory_path()
        / ("save-lock-anchor-gate-" + std::to_string(::getpid()));
    const std::string python = SAVE_LOCK_ANCHOR_PYTHON;
    const std::string gate = SAVE_LOCK_ANCHOR_GATE;
    const std::string probePath = probe.string();
    const std::string workdirPath = workdir.string();

    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        char* const args[] = {
            const_cast<char*>(python.c_str()),
            const_cast<char*>(gate.c_str()),
            const_cast<char*>(probePath.c_str()),
            const_cast<char*>(workdirPath.c_str()),
            nullptr,
        };
        ::execv(python.c_str(), args);
        ::_exit(127);
    }

    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    std::error_code ignored;
    std::filesystem::remove_all(workdir, ignored);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
}
#else
TEST(SaveLockAnchorGate, SkippedOutsideLinux)
{
    GTEST_SKIP() << "the save-lock anchor gate uses Linux inotify";
}
#endif

}  // namespace
