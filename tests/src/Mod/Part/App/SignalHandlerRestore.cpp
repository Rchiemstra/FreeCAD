// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <FCConfig.h>

#if defined(__GNUC__) && defined(FC_OS_LINUX)
# include <array>
# include <charconv>
# include <csignal>
# include <cstdint>
# include <cstdlib>
# include <cstring>
# include <fcntl.h>
# include <setjmp.h>
# include <string_view>
# include <sys/mman.h>
# include <sys/resource.h>
# include <unistd.h>
# include <utility>
# include <variant>
# include <BRepPrimAPI_MakeBox.hxx>
# include <OSD_SIGSEGV.hxx>
# include <Standard_ErrorHandler.hxx>
# include <Standard_Version.hxx>
# include <gp_Pnt.hxx>
# include "Mod/Part/App/FCBRepAlgoAPI_Cut.h"
# include "Mod/Part/App/SignalException.h"

// The native coverage runner supplies this hook only in instrumented runs.
extern "C" [[gnu::weak]] void fcSaveNativeTestCoverage();
#endif

#include <src/App/InitApplication.h>

// Part::SignalException swaps these handlers on Linux GCC/Clang. SIGABRT is
// intentionally absent: the crash reporter owns it and setSignal does not.
#if defined(__GNUC__) && defined(FC_OS_LINUX)
namespace
{

constexpr std::array<int, 8> kSignals {
    SIGFPE,
    SIGHUP,
    SIGINT,
    SIGQUIT,
    SIGILL,
    SIGBUS,
    SIGSYS,
    SIGSEGV,
};

void knownSignalHandler(int, siginfo_t*, void*)
{}

struct sigaction queryAction(int signo)
{
    struct sigaction action {};
    EXPECT_EQ(sigaction(signo, nullptr, &action), 0) << "sigaction query failed for " << signo;
    return action;
}

void installKnownHandler(int signo)
{
    struct sigaction action {};
    action.sa_sigaction = knownSignalHandler;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    // A bit the OCC installer does not set, so a mask restore is observable.
    sigaddset(&action.sa_mask, SIGUSR1);
    ASSERT_EQ(sigaction(signo, &action, nullptr), 0) << "sigaction install failed for " << signo;
}

// SA_RESTORER is Linux-specific. glibc sets it on every sigaction() install; mask it out so the
// comparison accepts that bit without requiring a kernel rt_sigaction layout.
int flagsForCompare(int flags)
{
#ifdef SA_RESTORER
    return flags & ~SA_RESTORER;
#else
    return flags;
#endif
}

testing::AssertionResult actionMatches(int signo, const struct sigaction& expected)
{
    struct sigaction actual {};
    if (sigaction(signo, nullptr, &actual) != 0) {
        return testing::AssertionFailure() << "sigaction query failed for signal " << signo;
    }
    const bool sameHandler = actual.sa_sigaction == expected.sa_sigaction;
    const int actualFlags = flagsForCompare(actual.sa_flags);
    const int expectedFlags = flagsForCompare(expected.sa_flags);
    const bool sameFlags = actualFlags == expectedFlags;
    // glibc's sigset_t is 128 bytes and sigaction() does not define the bytes past the
    // kernel's 64 signals, so compare membership instead of the whole object.
    bool sameMask = true;
    int mismatchedSignal = 0;
    for (int bit = 1; bit < NSIG; ++bit) {
        if (sigismember(&actual.sa_mask, bit) != sigismember(&expected.sa_mask, bit)) {
            sameMask = false;
            mismatchedSignal = bit;
            break;
        }
    }
    if (sameHandler && sameFlags && sameMask) {
        return testing::AssertionSuccess();
    }
    return testing::AssertionFailure()
        << "signal " << signo << " handler " << reinterpret_cast<void*>(actual.sa_sigaction)
        << " flags 0x" << std::hex << actual.sa_flags << " expected handler "
        << reinterpret_cast<void*>(expected.sa_sigaction) << " flags 0x" << expected.sa_flags
        << " masked 0x" << actualFlags << " expected 0x" << expectedFlags << std::dec
        << " mask=" << sameMask << " mismatchedSignal=" << mismatchedSignal;
}

class RestoreProcessHandlers
{
public:
    RestoreProcessHandlers()
    {
        for (std::size_t index = 0; index < kSignals.size(); ++index) {
            saved[index] = queryAction(kSignals[index]);
        }
    }

    ~RestoreProcessHandlers()
    {
        for (std::size_t index = 0; index < kSignals.size(); ++index) {
            sigaction(kSignals[index], &saved[index], nullptr);
        }
    }

    RestoreProcessHandlers(const RestoreProcessHandlers&) = delete;
    RestoreProcessHandlers& operator=(const RestoreProcessHandlers&) = delete;

private:
    std::array<struct sigaction, kSignals.size()> saved {};
};

void runBoxCut()
{
    const TopoDS_Shape base = BRepPrimAPI_MakeBox(10.0, 10.0, 10.0).Shape();
    const TopoDS_Shape tool = BRepPrimAPI_MakeBox(gp_Pnt(5.0, 0.0, 0.0), 10.0, 10.0, 10.0).Shape();
    FCBRepAlgoAPI_Cut cut(base, tool);
    EXPECT_TRUE(cut.IsDone());
}

std::array<struct sigaction, kSignals.size()> installAndSnapshot()
{
    std::array<struct sigaction, kSignals.size()> installed {};
    for (std::size_t index = 0; index < kSignals.size(); ++index) {
        installKnownHandler(kSignals[index]);
        // Read back the installed action. Flag checks below mask SA_RESTORER.
        installed[index] = queryAction(kSignals[index]);
        EXPECT_EQ(installed[index].sa_sigaction, knownSignalHandler);
        EXPECT_EQ(installed[index].sa_flags & SA_SIGINFO, SA_SIGINFO);
        EXPECT_EQ(installed[index].sa_flags & SA_ONSTACK, SA_ONSTACK);
    }
    return installed;
}

void expectRestored(const std::array<struct sigaction, kSignals.size()>& installed)
{
    for (std::size_t index = 0; index < kSignals.size(); ++index) {
        EXPECT_TRUE(actionMatches(kSignals[index], installed[index]));
    }
}

}  // namespace

class SignalHandlerRestoreTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }
};

TEST_F(SignalHandlerRestoreTest, booleanRestoresInstalledHandlers)
{
    [[maybe_unused]] const RestoreProcessHandlers restore;
    const auto installed = installAndSnapshot();

    runBoxCut();
    expectRestored(installed);

    runBoxCut();
    expectRestored(installed);
}

TEST_F(SignalHandlerRestoreTest, nestedGuardRestoresOnlyAfterOutermost)
{
    [[maybe_unused]] const RestoreProcessHandlers restore;
    const auto installed = installAndSnapshot();

    {
        Part::SignalException outer;
        for (int signo : kSignals) {
            const struct sigaction during = queryAction(signo);
            EXPECT_NE(during.sa_sigaction, knownSignalHandler) << signo;
        }
        {
            Part::SignalException inner;
        }
        for (int signo : kSignals) {
            const struct sigaction during = queryAction(signo);
            EXPECT_NE(during.sa_sigaction, knownSignalHandler) << signo;
        }
    }

    expectRestored(installed);
}

namespace
{

sigjmp_buf segvAbortReturn;

void returnFromControlledSegvAbort(int)
{
    siglongjmp(segvAbortReturn, 1);
}

[[noreturn]] void exerciseSegvDiagnostic()
{
    // This child raises SIGSEGV deliberately while Part::SignalException is active.
    // Only the signal-safe diagnostic and abort path run between the saved context
    // and the jump.
    if (sigsetjmp(segvAbortReturn, 1) == 0) {
        alarm(10);
        const Part::SignalException guard;
        std::signal(SIGABRT, returnFromControlledSegvAbort);
        std::raise(SIGSEGV);
        _exit(2);
    }
    // Flush outside the signal handler. The separate death tests verify real termination.
    if (fcSaveNativeTestCoverage) {
        fcSaveNativeTestCoverage();
    }
    _exit(0);
}

// OCCT 8 keeps the caught signal in a variant instead of a transient handle.
bool caughtSegv(Standard_ErrorHandler& handler)
{
# if OCC_VERSION_HEX >= 0x080000
    return std::holds_alternative<OSD_SIGSEGV>(handler.Error());
# else
    return handler.Catches(STANDARD_TYPE(OSD_SIGSEGV));
# endif
}

[[noreturn]] void recoverFromSegvInsideOccTryBlock()
{
    const rlimit noCoreDumps {};
    setrlimit(RLIMIT_CORE, &noCoreDumps);
    alarm(10);
    std::signal(SIGABRT, SIG_DFL);
    const Part::SignalException guard;
    Standard_ErrorHandler occtErrorHandler;
    if (setjmp(occtErrorHandler.Label()) == 0) {
        std::raise(SIGSEGV);
        _exit(2);
    }
    // The handler must longjmp into the active OCCT handler instead of aborting.
    if (!caughtSegv(occtErrorHandler)) {
        _exit(3);
    }
    if (fcSaveNativeTestCoverage) {
        fcSaveNativeTestCoverage();
    }
    _exit(0);
}

# if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
// Address range of the program break, which holds the main arena of malloc.
// Read directly via POSIX open/read so it allocates nothing and stays fork-safe.
std::pair<std::uintptr_t, std::uintptr_t> programBreakRange()
{
    const int fd = open("/proc/self/maps", O_RDONLY);
    if (fd < 0) {
        return {0, 0};
    }
    char chunk[4096];
    char line[512];
    std::size_t lineLen = 0;
    bool lineOverflow = false;

    for (;;) {
        const ssize_t bytesRead = read(fd, chunk, sizeof(chunk));
        if (bytesRead <= 0) {
            break;
        }
        for (ssize_t i = 0; i < bytesRead; ++i) {
            if (chunk[i] == '\n') {
                if (!lineOverflow) {
                    const std::string_view sv(line, lineLen);
                    if (sv.find("[heap]") != std::string_view::npos) {
                        const std::size_t dash = sv.find('-');
                        const std::size_t space = sv.find(' ');
                        if (dash != std::string_view::npos && space != std::string_view::npos
                            && dash < space) {
                            std::uintptr_t first = 0;
                            std::uintptr_t last = 0;
                            const auto firstRes
                                = std::from_chars(sv.data(), sv.data() + dash, first, 16);
                            const auto lastRes = std::from_chars(
                                sv.data() + dash + 1,
                                sv.data() + space,
                                last,
                                16
                            );
                            if (firstRes.ec == std::errc {} && lastRes.ec == std::errc {}) {
                                close(fd);
                                return {first, last};
                            }
                        }
                    }
                }
                lineLen = 0;
                lineOverflow = false;
            }
            else if (lineLen < sizeof(line)) {
                line[lineLen++] = chunk[i];
            }
            else {
                lineOverflow = true;
            }
        }
    }
    close(fd);
    return {0, 0};
}

bool mallocUsesProgramBreak()
{
    void* block = std::malloc(64);  // NOLINT
    const auto address = reinterpret_cast<std::uintptr_t>(block);  // NOLINT
    std::free(block);  // NOLINT
    const auto [first, last] = programBreakRange();
    return first <= address && address < last;
}

[[noreturn]] void crashInsideMallocWithPartSignalGuard(bool withOccErrorHandler)
{
    const rlimit noCoreDumps {};
    setrlimit(RLIMIT_CORE, &noCoreDumps);
    alarm(10);  // Bound a failure if the handler deadlocks or loops.
    std::signal(SIGABRT, SIG_DFL);
    const auto [first, last] = programBreakRange();
    const Part::SignalException guard;
    if (first == 0) {
        _exit(3);
    }
    if (withOccErrorHandler) {
        Standard_ErrorHandler occtErrorHandler;
        static_cast<void>(occtErrorHandler);
        if (mprotect(reinterpret_cast<void*>(first), last - first, PROT_NONE) != 0) {  // NOLINT
            _exit(3);
        }
        void* volatile block = std::malloc(64);  // NOLINT
        static_cast<void>(block);
        _exit(2);
    }
    if (mprotect(reinterpret_cast<void*>(first), last - first, PROT_NONE) != 0) {  // NOLINT
        _exit(3);
    }
    void* volatile block = std::malloc(64);  // NOLINT
    static_cast<void>(block);
    _exit(2);
}

[[noreturn]] void corruptUnsortedBinAndMalloc()
{
    // Drain any pre-existing unsorted chunks so the freed block is the only
    // unsorted chunk and is visited by the next malloc while the arena lock is held.
    void* volatile drain = std::malloc(64 * 1024 * 1024);  // NOLINT
    static_cast<void>(drain);
    // Everything here is volatile: the compiler may otherwise remove the
    // allocations, the free and the write, and no fault would happen.
    void* volatile block = std::malloc(0x500);  // NOLINT
    void* volatile neighbor = std::malloc(0x40);  // NOLINT
    if (block == nullptr || neighbor == nullptr) {
        _exit(3);
    }
    const auto blockAddress = reinterpret_cast<std::uintptr_t>(block);
    std::free(block);  // NOLINT
    void* unmapped = mmap(
        nullptr,
        4096,
        PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS,
        -1,
        0
    );
    if (unmapped == MAP_FAILED) {
        _exit(3);
    }
    static_cast<void>(munmap(unmapped, 4096));
    const auto badAddress = reinterpret_cast<std::uintptr_t>(unmapped) + 0x100;
    // block is in the unsorted bin: corrupt its bk pointer so the following malloc
    // faults on an address outside the main heap while holding the arena lock.
    reinterpret_cast<volatile std::uintptr_t*>(blockAddress)[1] = badAddress;
    void* volatile result = std::malloc(0x500);  // NOLINT
    static_cast<void>(result);
    _exit(2);
}

[[noreturn]] void crashInMallocWithBadPointer(bool withOccErrorHandler)
{
    const rlimit noCoreDumps {};
    setrlimit(RLIMIT_CORE, &noCoreDumps);
    alarm(10);
    std::signal(SIGABRT, SIG_DFL);
    const Part::SignalException guard;
    if (withOccErrorHandler) {
        Standard_ErrorHandler occtErrorHandler;
        if (setjmp(occtErrorHandler.Label()) == 0) {
            corruptUnsortedBinAndMalloc();
        }
        // Recovering here would mean the handler allocated with the arena lock held.
        _exit(4);
    }
    corruptUnsortedBinAndMalloc();
}

[[noreturn]] void crashInLibcMemcpyWithOccErrorHandler()
{
    const rlimit noCoreDumps {};
    setrlimit(RLIMIT_CORE, &noCoreDumps);
    alarm(10);
    std::signal(SIGABRT, SIG_DFL);
    const Part::SignalException guard;
    Standard_ErrorHandler occtErrorHandler;
    if (setjmp(occtErrorHandler.Label()) == 0) {
        void* destination = mmap(
            nullptr,
            4096,
            PROT_READ,
            MAP_PRIVATE | MAP_ANONYMOUS,
            -1,
            0
        );
        if (destination == MAP_FAILED) {
            _exit(3);
        }
        char source[4096] {};
        using CopyBytes = void* (*)(void*, const void*, std::size_t);
        CopyBytes volatile copyBytes = &::memcpy;
        // Force a call into libc's memcpy: a bad memcpy must fail the OCCT feature, not abort.
        copyBytes(destination, source, sizeof(source));
        _exit(2);
    }
    if (!caughtSegv(occtErrorHandler)) {
        _exit(3);
    }
    if (fcSaveNativeTestCoverage) {
        fcSaveNativeTestCoverage();
    }
    _exit(0);
}

[[noreturn]] void crashInFreeWithBadPointer()
{
    const rlimit noCoreDumps {};
    setrlimit(RLIMIT_CORE, &noCoreDumps);
    alarm(10);
    std::signal(SIGABRT, SIG_DFL);
    const Part::SignalException guard;
    Standard_ErrorHandler occtErrorHandler;
    if (setjmp(occtErrorHandler.Label()) == 0) {
        void* unmapped = mmap(
            nullptr,
            4096,
            PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS,
            -1,
            0
        );
        if (unmapped == MAP_FAILED) {
            _exit(3);
        }
        const auto badPointer
            = reinterpret_cast<std::uintptr_t>(unmapped) + 0x100;
        static_cast<void>(munmap(unmapped, 4096));
        // Reading the chunk header of the unmapped pointer faults inside free() at an
        // address outside the main heap.
        std::free(reinterpret_cast<void*>(badPointer));  // NOLINT
        _exit(2);
    }
    // Recovering here would mean the handler treated the allocator crash as an OCCT error.
    _exit(4);
}
# endif

}  // namespace

TEST(PartSignalExceptionDeathTest, segvHandlerDiagnosticPrecedesAbort)
{
    EXPECT_EXIT(
        exerciseSegvDiagnostic(),
        ::testing::ExitedWithCode(0),
        "SIGSEGV 'segmentation violation' detected[.]"
    );
}

TEST(PartSignalExceptionDeathTest, segvHandlerRecoversInsideOccTryBlock)
{
# if defined(__SANITIZE_THREAD__)
    GTEST_SKIP() << "OCCT allocates its signal object inside the handler";
# endif
    EXPECT_EXIT(
        recoverFromSegvInsideOccTryBlock(),
        ::testing::ExitedWithCode(0),
        "SIGSEGV 'segmentation violation' detected[.]"
    );
}

TEST(PartSignalExceptionDeathTest, segvHandlerReportsAndTerminates)
{
    EXPECT_EXIT(
        {
            const rlimit noCoreDumps {};
            setrlimit(RLIMIT_CORE, &noCoreDumps);
            alarm(10);
            std::signal(SIGABRT, SIG_DFL);
            const Part::SignalException guard;
            std::raise(SIGSEGV);
            _exit(2);
        },
        ::testing::KilledBySignal(SIGABRT),
        "SIGSEGV 'segmentation violation' detected[.]"
    );
}

# if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
// The heap is unusable when a crash occurs inside malloc() or free(). A handler that
// allocates (for example via std::cerr, boost::stacktrace, or OCCT exception allocation)
// faults again while handling SIGSEGV and is killed by SIGSEGV instead of reporting and
// terminating cleanly.
TEST(PartSignalExceptionDeathTest, segvHandlerWorksWithoutHeap)
{
    if (!mallocUsesProgramBreak()) {
        GTEST_SKIP() << "Another allocator is active, for example under Memcheck";
    }
    EXPECT_EXIT(
        crashInsideMallocWithPartSignalGuard(false),
        ::testing::KilledBySignal(SIGABRT),
        "SIGSEGV 'segmentation violation' detected[.]"
    );
}

TEST(PartSignalExceptionDeathTest, segvHandlerWorksWithoutHeapInsideOccTryBlock)
{
    if (!mallocUsesProgramBreak()) {
        GTEST_SKIP() << "Another allocator is active, for example under Memcheck";
    }
    EXPECT_EXIT(
        crashInsideMallocWithPartSignalGuard(true),
        ::testing::KilledBySignal(SIGABRT),
        "SIGSEGV 'segmentation violation' detected[.]"
    );
}

TEST(PartSignalExceptionDeathTest, segvHandlerAbortsOnMallocBadPointerInsideOccTryBlock)
{
    if (!mallocUsesProgramBreak()) {
        GTEST_SKIP() << "Another allocator is active, for example under Memcheck";
    }
    EXPECT_EXIT(
        crashInMallocWithBadPointer(true),
        ::testing::KilledBySignal(SIGABRT),
        "SIGSEGV 'segmentation violation' detected[.]"
    );
}

TEST(PartSignalExceptionDeathTest, segvHandlerAbortsOnFreeBadPointerInsideOccTryBlock)
{
    if (!mallocUsesProgramBreak()) {
        GTEST_SKIP() << "Another allocator is active, for example under Memcheck";
    }
    EXPECT_EXIT(
        crashInFreeWithBadPointer(),
        ::testing::KilledBySignal(SIGABRT),
        "SIGSEGV 'segmentation violation' detected[.]"
    );
}

TEST(PartSignalExceptionDeathTest, segvHandlerRecoversFromLibcMemcpyFaultInsideOccTryBlock)
{
    EXPECT_EXIT(
        crashInLibcMemcpyWithOccErrorHandler(),
        ::testing::ExitedWithCode(0),
        "SIGSEGV 'segmentation violation' detected[.]"
    );
}
# endif
#else
TEST(SignalHandlerRestoreTest, booleanRestoresInstalledHandlers)
{
    GTEST_SKIP() << "Part signal-handler swap is compiled only for Linux GCC/Clang";
}
#endif
