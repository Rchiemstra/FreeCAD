// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <FCConfig.h>
#include <Base/Exception.h>

#if defined(__GNUC__) && defined(FC_OS_LINUX)
# include <charconv>
# include <csignal>
# include <cstdint>
# include <cstdlib>
# include <cstring>
# include <fcntl.h>
# include <setjmp.h>
# include <stdexcept>
# include <string_view>
# include <sys/mman.h>
# include <sys/resource.h>
# include <thread>
# include <unistd.h>
# include <utility>

// The native coverage runner supplies this hook only in instrumented runs.
extern "C" [[gnu::weak]] void fcSaveNativeTestCoverage();
#endif

TEST(FileException, TestWhatCombinesUntranslatedMessageAndPath)
{
    const Base::FileWritePermissionException exception("/home/user/model.FCStd");

    EXPECT_EQ(exception.getMessage(), "No write permission for the file or the file is read-only");
    EXPECT_STREQ(
        exception.what(),
        "No write permission for the file or the file is read-only: /home/user/model.FCStd"
    );
}

TEST(FileException, TestTranslatedMessageFallsBackToSourceAndKeepsPath)
{
    const Base::FileNotFoundException exception("/home/user/missing.step");

    EXPECT_EQ(exception.getTranslatedMessage(), "File not found: /home/user/missing.step");
}

// The messages double as the "Exceptions" translation keys, so changing one
// silently orphans the translations already made for it.
TEST(FileException, TestMessagesMatchTheTranslationKeys)
{
    EXPECT_EQ(Base::FileNotFoundException("f").getMessage(), "File not found");
    EXPECT_EQ(Base::FileReadPermissionException("f").getMessage(), "No permission to read the file");
    EXPECT_EQ(
        Base::FileWritePermissionException("f").getMessage(),
        "No write permission for the file or the file is read-only"
    );
    EXPECT_EQ(Base::FileFormatException("f").getMessage(), "File format not supported");
    EXPECT_EQ(Base::FileReadException("f").getMessage(), "Error reading from file");
    EXPECT_EQ(Base::FileWriteException("f").getMessage(), "Error writing to file");
    EXPECT_EQ(Base::DirectoryNotFoundException("d").getMessage(), "Directory does not exist");
}

#if defined(__GNUC__) && defined(FC_OS_LINUX)
# if defined(__has_feature)
#  if __has_feature(thread_sanitizer)
#   define FC_TSAN_ACTIVE
#  endif
#  if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) \
      || __has_feature(memory_sanitizer)
#   define FC_ALLOCATOR_IS_REPLACED
#  endif
# endif
# if defined(__SANITIZE_THREAD__)
#  define FC_TSAN_ACTIVE
# endif
# if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#  define FC_ALLOCATOR_IS_REPLACED
# endif

namespace
{

void sentinelSegvHandler(int, siginfo_t*, void*)
{}

int flagsForCompare(int flags)
{
# ifdef SA_RESTORER
    return flags & ~SA_RESTORER;
# else
    return flags;
# endif
}

struct sigaction querySegvAction()
{
    struct sigaction action {};
    EXPECT_EQ(sigaction(SIGSEGV, nullptr, &action), 0);
    return action;
}

class RestoreSegvAction
{
public:
    RestoreSegvAction()
        : saved(querySegvAction())
    {}

    ~RestoreSegvAction()
    {
        sigaction(SIGSEGV, &saved, nullptr);
    }

    RestoreSegvAction(const RestoreSegvAction&) = delete;
    RestoreSegvAction& operator=(const RestoreSegvAction&) = delete;

private:
    struct sigaction saved {};
};

# if !defined(FC_TSAN_ACTIVE)
[[noreturn]] void recoverFromOrdinarySegvTwice()
{
    const rlimit noCoreDumps {};
    setrlimit(RLIMIT_CORE, &noCoreDumps);
    alarm(10);
    std::signal(SIGABRT, SIG_DFL);

    // Invoke raise() via a non-noexcept function pointer so the try block always keeps a
    // landing pad for the exception thrown from the SIGSEGV handler.
    using RaiseFn = int (*)(int);
    RaiseFn volatile raiseSignal = &std::raise;

    for (int attempt = 0; attempt < 2; ++attempt) {
        bool caught = false;
        try {
            const Base::SignalException guard;
            raiseSignal(SIGSEGV);
            _exit(2);
        }
        catch (const std::runtime_error& error) {
            caught = std::strcmp(error.what(), "throw_signal") == 0;
        }
        if (!caught) {
            _exit(3);
        }
    }
    if (fcSaveNativeTestCoverage) {
        fcSaveNativeTestCoverage();
    }
    _exit(0);
}
# endif

# if !defined(FC_ALLOCATOR_IS_REPLACED)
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
    const char* preloaded = std::getenv("LD_PRELOAD");  // NOLINT(concurrency-mt-unsafe)
    if (preloaded && std::strstr(preloaded, "vgpreload")) {
        return false;
    }
    using AllocFn = void* (*)(std::size_t);
    using FreeFn = void (*)(void*);
    AllocFn volatile allocBytes = &std::malloc;
    FreeFn volatile freeBytes = &std::free;
    void* block = allocBytes(64);
    const auto address = reinterpret_cast<std::uintptr_t>(block);
    freeBytes(block);
    const auto [first, last] = programBreakRange();
    return first <= address && address < last;
}

void* makeUnmappedAddress()
{
    void* region = mmap(
        nullptr,
        4096,
        PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS,
        -1,
        0
    );
    if (region == MAP_FAILED) {
        _exit(3);
    }
    const auto badAddress = reinterpret_cast<std::uintptr_t>(region) + 0x100;
    static_cast<void>(munmap(region, 4096));
    return reinterpret_cast<void*>(badAddress);  // NOLINT
}

void startBackgroundThreadAndDrainTcache()
{
    // glibc locks the heap arena only when the process has more than one thread.
    std::thread([] {
        for (;;) {
            pause();
        }
    }).detach();

    // Drain the per-thread tcache so any allocation inside the signal handler has to acquire the
    // arena lock held by the crashing malloc/free call.
    using AllocFn = void* (*)(std::size_t);
    AllocFn volatile allocBytes = &std::malloc;
    constexpr std::size_t cachedBlocks {8};
    constexpr std::size_t largestCachedSize {1024};
    for (std::size_t size = 16; size <= largestCachedSize; size += 16) {
        for (std::size_t i = 0; i < cachedBlocks; ++i) {
            void* volatile kept = allocBytes(size);
            static_cast<void>(kept);
        }
    }
}

sigjmp_buf segvAbortReturn;

void returnFromControlledSegvAbort(int)
{
    siglongjmp(segvAbortReturn, 1);
}

[[noreturn]] void exerciseAllocatorAbortDiagnosticAndCoverage()
{
    const rlimit noCoreDumps {};
    setrlimit(RLIMIT_CORE, &noCoreDumps);
    alarm(10);

    // First hit the heapUnsafe branch (PROT_NONE on [heap]) and restore [heap] after siglongjmp
    // so subsequent coverage flushing and the second probe can use the heap cleanly.
    const auto [first, last] = programBreakRange();
    if (first == 0) {
        _exit(3);
    }
    using AllocFn = void* (*)(std::size_t);
    using FreeFn = void (*)(void*);
    AllocFn volatile allocBytes = &std::malloc;
    FreeFn volatile freeBytes = &std::free;

    {
        const Base::SignalException guard;
        if (sigsetjmp(segvAbortReturn, 1) == 0) {
            std::signal(SIGABRT, returnFromControlledSegvAbort);
            if (mprotect(reinterpret_cast<void*>(first), last - first, PROT_NONE) != 0) {  // NOLINT
                _exit(3);
            }
            void* volatile block = allocBytes(64);
            static_cast<void>(block);
            _exit(2);
        }
        if (mprotect(
                reinterpret_cast<void*>(first),  // NOLINT
                last - first,
                PROT_READ | PROT_WRITE
            )
            != 0) {
            _exit(3);
        }
    }

    // Second hit the allocatorUnsafe-only branch (fault outside [heap] inside free()).
    void* badPointer = makeUnmappedAddress();
    {
        const Base::SignalException guard;
        if (sigsetjmp(segvAbortReturn, 1) == 0) {
            std::signal(SIGABRT, returnFromControlledSegvAbort);
            freeBytes(badPointer);
            _exit(2);
        }
    }

    if (fcSaveNativeTestCoverage) {
        fcSaveNativeTestCoverage();
    }
    _exit(0);
}

[[noreturn]] void recoverFromLibcMemcpyFault()
{
    const rlimit noCoreDumps {};
    setrlimit(RLIMIT_CORE, &noCoreDumps);
    alarm(10);
    std::signal(SIGABRT, SIG_DFL);

    void* destination = mmap(nullptr, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (destination == MAP_FAILED) {
        _exit(3);
    }
    char source[4096] {};
    using CopyBytes = void* (*)(void*, const void*, std::size_t);
    CopyBytes volatile copyBytes = &::memcpy;

    bool caught = false;
    try {
        const Base::SignalException guard;
        // Force a call into libc's memcpy: an ordinary bad memcpy must convert to an exception,
        // not abort the process as an allocator crash.
        copyBytes(destination, source, sizeof(source));
        _exit(2);
    }
    catch (const std::runtime_error& error) {
        caught = std::strcmp(error.what(), "throw_signal") == 0;
    }
    if (!caught) {
        _exit(3);
    }
    if (fcSaveNativeTestCoverage) {
        fcSaveNativeTestCoverage();
    }
    _exit(0);
}

[[noreturn]] void crashInsideMallocWithUnreadableHeap()
{
    const rlimit noCoreDumps {};
    setrlimit(RLIMIT_CORE, &noCoreDumps);
    alarm(5);
    std::signal(SIGABRT, SIG_DFL);
    const auto [first, last] = programBreakRange();
    if (first == 0) {
        _exit(3);
    }
    using AllocFn = void* (*)(std::size_t);
    AllocFn volatile allocBytes = &std::malloc;
    try {
        const Base::SignalException guard;
        if (mprotect(reinterpret_cast<void*>(first), last - first, PROT_NONE) != 0) {  // NOLINT
            _exit(3);
        }
        void* volatile block = allocBytes(64);
        static_cast<void>(block);
        _exit(2);
    }
    catch (...) {
        _exit(4);
    }
}

[[noreturn]] void crashInMultithreadedMallocUnsortedBin()
{
    const rlimit noCoreDumps {};
    setrlimit(RLIMIT_CORE, &noCoreDumps);
    alarm(5);  // Bound a hang if the handler deadlocks on the heap arena lock.
    std::signal(SIGABRT, SIG_DFL);

    using AllocFn = void* (*)(std::size_t);
    using FreeFn = void (*)(void*);
    AllocFn volatile allocBytes = &std::malloc;
    FreeFn volatile freeBytes = &std::free;

    try {
        const Base::SignalException guard;
        startBackgroundThreadAndDrainTcache();

        // Drain any pre-existing unsorted chunks (below mmap_threshold so _int_malloc processes
        // the unsorted bin) so block is the sole unsorted chunk visited by the next malloc()
        // while main_arena's mutex is held. Allocate neighbor with the same non-tcache size so
        // it sits right after block and prevents free(block) from coalescing into the top chunk.
        void* volatile drain = allocBytes(0x10000);
        static_cast<void>(drain);
        void* block = allocBytes(0x500);
        void* volatile neighbor = allocBytes(0x500);
        if (block == nullptr || neighbor == nullptr) {
            _exit(3);
        }
        const auto blockAddress = reinterpret_cast<std::uintptr_t>(block);
        freeBytes(block);
        void* badPointer = makeUnmappedAddress();
        // Corrupt block's bk pointer so the next malloc() faults outside [heap] inside
        // _int_malloc while holding the arena lock.
        reinterpret_cast<std::uintptr_t*>(blockAddress)[1]
            = reinterpret_cast<std::uintptr_t>(badPointer);
        void* volatile result = allocBytes(0x500);
        static_cast<void>(result);
        _exit(2);
    }
    catch (...) {
        // Converting an allocator crash to an exception is unsafe and must not happen.
        _exit(4);
    }
}

[[noreturn]] void crashInMultithreadedMallocConsolidate()
{
    const rlimit noCoreDumps {};
    setrlimit(RLIMIT_CORE, &noCoreDumps);
    alarm(5);  // Bound a hang if the handler deadlocks on the heap arena lock.
    std::signal(SIGABRT, SIG_DFL);

    using AllocFn = void* (*)(std::size_t);
    using FreeFn = void (*)(void*);
    AllocFn volatile allocBytes = &std::malloc;
    FreeFn volatile freeBytes = &std::free;

    try {
        const Base::SignalException guard;
        startBackgroundThreadAndDrainTcache();

        // Fill tcache (7 blocks) for 0x20, then free an 8th block into the fastbin and corrupt
        // its safe-linked fd pointer so malloc_consolidate() faults while holding the arena lock.
        void* blocks[9] {};
        for (void*& block : blocks) {
            block = allocBytes(0x20);
            if (block == nullptr) {
                _exit(3);
            }
        }
        for (int i = 0; i < 7; ++i) {
            freeBytes(blocks[i]);
        }
        freeBytes(blocks[7]);

        void* badPointer = makeUnmappedAddress();
        const auto blockAddress = reinterpret_cast<std::uintptr_t>(blocks[7]);
        reinterpret_cast<std::uintptr_t*>(blockAddress)[0]
            = reinterpret_cast<std::uintptr_t>(badPointer) ^ (blockAddress >> 12);

        // Drain tcache again for small sizes before triggering malloc_consolidate so an
        // exception allocation in the old handler cannot bypass main_arena's lock.
        for (int i = 0; i < 7; ++i) {
            void* volatile kept = allocBytes(0x20);
            static_cast<void>(kept);
        }

        void* volatile big = allocBytes(0x20000);
        static_cast<void>(big);
        _exit(2);
    }
    catch (...) {
        _exit(4);
    }
}

[[noreturn]] void crashInFreeBadPointer()
{
    const rlimit noCoreDumps {};
    setrlimit(RLIMIT_CORE, &noCoreDumps);
    alarm(5);
    std::signal(SIGABRT, SIG_DFL);

    using FreeFn = void (*)(void*);
    FreeFn volatile freeBytes = &std::free;

    try {
        const Base::SignalException guard;
        void* badPointer = makeUnmappedAddress();
        // Reading the chunk header of the unmapped pointer faults inside free() outside [heap].
        freeBytes(badPointer);
        _exit(2);
    }
    catch (...) {
        _exit(4);
    }
}
# endif

}  // namespace

TEST(BaseSignalExceptionTest, InstallsSigInfoHandlerAndRestoresPreviousAction)
{
    [[maybe_unused]] const RestoreSegvAction restore;

    struct sigaction sentinel {};
    sentinel.sa_sigaction = sentinelSegvHandler;
    sentinel.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sentinel.sa_mask);
    sigaddset(&sentinel.sa_mask, SIGUSR1);
    ASSERT_EQ(sigaction(SIGSEGV, &sentinel, nullptr), 0);

    const struct sigaction installed = querySegvAction();
    ASSERT_EQ(installed.sa_sigaction, sentinelSegvHandler);

    {
        const Base::SignalException outer;
        const struct sigaction duringOuter = querySegvAction();
        EXPECT_NE(duringOuter.sa_sigaction, sentinelSegvHandler);
        EXPECT_EQ(duringOuter.sa_flags & SA_SIGINFO, SA_SIGINFO);

        {
            const Base::SignalException inner;
            const struct sigaction duringInner = querySegvAction();
            EXPECT_EQ(duringInner.sa_sigaction, duringOuter.sa_sigaction);
            EXPECT_EQ(duringInner.sa_flags & SA_SIGINFO, SA_SIGINFO);
        }

        const struct sigaction afterInner = querySegvAction();
        EXPECT_EQ(afterInner.sa_sigaction, duringOuter.sa_sigaction);
    }

    const struct sigaction restored = querySegvAction();
    EXPECT_EQ(restored.sa_sigaction, installed.sa_sigaction);
    EXPECT_EQ(flagsForCompare(restored.sa_flags), flagsForCompare(installed.sa_flags));
    EXPECT_EQ(sigismember(&restored.sa_mask, SIGUSR1), 1);
}

# if !defined(FC_TSAN_ACTIVE)
TEST(BaseSignalExceptionDeathTest, OrdinaryFaultConvertsToRuntimeErrorAndUnblocksSegv)
{
    EXPECT_EXIT(
        recoverFromOrdinarySegvTwice(),
        ::testing::ExitedWithCode(0),
        "SIGSEGV signal raised\n"
    );
}
# endif

# if !defined(FC_ALLOCATOR_IS_REPLACED)
TEST(BaseSignalExceptionDeathTest, AllocatorAbortDiagnosticPrecedesAbort)
{
    if (!mallocUsesProgramBreak()) {
        GTEST_SKIP() << "Another allocator is active, for example under Memcheck";
    }
    EXPECT_EXIT(
        exerciseAllocatorAbortDiagnosticAndCoverage(),
        ::testing::ExitedWithCode(0),
        "SIGSEGV signal raised\n"
    );
}

TEST(BaseSignalExceptionDeathTest, LibcMemcpyFaultConvertsToRuntimeError)
{
    if (!mallocUsesProgramBreak()) {
        GTEST_SKIP() << "Another allocator is active, for example under Memcheck";
    }
    EXPECT_EXIT(
        recoverFromLibcMemcpyFault(),
        ::testing::ExitedWithCode(0),
        "SIGSEGV signal raised\n"
    );
}

TEST(BaseSignalExceptionDeathTest, AbortsWhenHeapUnreadableInMalloc)
{
    if (!mallocUsesProgramBreak()) {
        GTEST_SKIP() << "Another allocator is active, for example under Memcheck";
    }
    EXPECT_EXIT(
        crashInsideMallocWithUnreadableHeap(),
        ::testing::KilledBySignal(SIGABRT),
        "SIGSEGV signal raised\n"
    );
}

TEST(BaseSignalExceptionDeathTest, AbortsWithoutHangOnMultithreadedMallocCorruption)
{
    if (!mallocUsesProgramBreak()) {
        GTEST_SKIP() << "Another allocator is active, for example under Memcheck";
    }
    EXPECT_EXIT(
        crashInMultithreadedMallocUnsortedBin(),
        ::testing::KilledBySignal(SIGABRT),
        "SIGSEGV signal raised\n"
    );
}

TEST(BaseSignalExceptionDeathTest, AbortsOnMallocConsolidateBadFastbinPointer)
{
    if (!mallocUsesProgramBreak()) {
        GTEST_SKIP() << "Another allocator is active, for example under Memcheck";
    }
    EXPECT_EXIT(
        crashInMultithreadedMallocConsolidate(),
        ::testing::KilledBySignal(SIGABRT),
        "SIGSEGV signal raised\n"
    );
}

TEST(BaseSignalExceptionDeathTest, AbortsOnFreeBadPointer)
{
    if (!mallocUsesProgramBreak()) {
        GTEST_SKIP() << "Another allocator is active, for example under Memcheck";
    }
    EXPECT_EXIT(
        crashInFreeBadPointer(),
        ::testing::KilledBySignal(SIGABRT),
        "SIGSEGV signal raised\n"
    );
}
# endif
#endif
