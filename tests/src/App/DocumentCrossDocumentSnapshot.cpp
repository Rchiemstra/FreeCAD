// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentCrossDocumentSnapshot.h>
#include <src/App/InitApplication.h>

#include <cstdlib>
#include <cstring>
#include <new>

namespace
{

thread_local bool failAllocationArmed = false;
thread_local std::size_t failAllocationSize = 0;

class ScopedAllocationFailure
{
public:
    explicit ScopedAllocationFailure(std::size_t size) noexcept
        : _previousArmed(failAllocationArmed)
        , _previousSize(failAllocationSize)
    {
        failAllocationSize = size;
        failAllocationArmed = true;
    }

    ~ScopedAllocationFailure()
    {
        failAllocationArmed = _previousArmed;
        failAllocationSize = _previousSize;
    }

    ScopedAllocationFailure(const ScopedAllocationFailure&) = delete;
    ScopedAllocationFailure& operator=(const ScopedAllocationFailure&) = delete;

private:
    bool _previousArmed;
    std::size_t _previousSize;
};

class DocumentCrossDocumentSnapshotTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        tests::initApplication();
        _docA = App::GetApplication().newDocument("CrossDocA");
        _docB = App::GetApplication().newDocument("CrossDocB");
        ASSERT_NE(_docA, nullptr);
        ASSERT_NE(_docB, nullptr);
    }

    void TearDown() override
    {
        App::GetApplication().closeDocument("CrossDocA");
        App::GetApplication().closeDocument("CrossDocB");
    }

    App::Document* _docA {nullptr};
    App::Document* _docB {nullptr};
};

}  // namespace

TEST_F(DocumentCrossDocumentSnapshotTest, CaptureBindsRevisionObservations)
{
    const auto keys = std::vector<App::DocumentRevisionKey> {
        App::DocumentRevisionKey::documentStructure()};
    const auto snapshot = App::captureCrossDocumentSnapshot(*_docA, keys);
    ASSERT_TRUE(snapshot.valid());
    EXPECT_TRUE(snapshot.revisionsAtCapture.size() >= 1);
    EXPECT_TRUE(snapshot.validateAgainstCurrent(*_docA).empty());
}

TEST_F(DocumentCrossDocumentSnapshotTest, UndeclaredLiveCrossDocumentDependencyIsUnsupported)
{
    const auto identityA = *_docA->collaborationRevisions().documentIdentity();
    const auto identityB = *_docB->collaborationRevisions().documentIdentity();
    const auto outcome = App::tryReserveDocumentsForCrossDocumentCommand(
        {identityA, identityB},
        App::DocumentCrossDocumentDependencyKind::UndeclaredLiveReference);
    EXPECT_EQ(outcome.result, App::DocumentCrossDocumentReservationResult::Unsupported);
}

TEST_F(DocumentCrossDocumentSnapshotTest, ReservationsUseStableDocumentIdOrder)
{
    const auto identityA = *_docA->collaborationRevisions().documentIdentity();
    const auto identityB = *_docB->collaborationRevisions().documentIdentity();
    std::vector<App::DocumentRevisionIdentityBinding> identities {identityB, identityA};
    const auto outcome = App::tryReserveDocumentsForCrossDocumentCommand(
        identities,
        App::DocumentCrossDocumentDependencyKind::DeclaredSnapshot);
    ASSERT_EQ(outcome.result, App::DocumentCrossDocumentReservationResult::Reserved);
    ASSERT_EQ(outcome.reservedInOrder.size(), 2U);
    EXPECT_LE(outcome.reservedInOrder.front().documentInstanceId,
              outcome.reservedInOrder.back().documentInstanceId);
    App::releaseCrossDocumentReservations(outcome.reservedInOrder);
}

TEST_F(DocumentCrossDocumentSnapshotTest, SecondReservationReturnsBusyWithoutWaiting)
{
    const auto identityA = *_docA->collaborationRevisions().documentIdentity();
    const auto first = App::tryReserveDocumentsForCrossDocumentCommand(
        {identityA},
        App::DocumentCrossDocumentDependencyKind::DeclaredSnapshot);
    ASSERT_EQ(first.result, App::DocumentCrossDocumentReservationResult::Reserved);

    const auto second = App::tryReserveDocumentsForCrossDocumentCommand(
        {identityA},
        App::DocumentCrossDocumentDependencyKind::DeclaredSnapshot);
    EXPECT_EQ(second.result, App::DocumentCrossDocumentReservationResult::Busy);

    App::releaseCrossDocumentReservations(first.reservedInOrder);
}

void* operator new(std::size_t size)
{
    if (failAllocationArmed && size == failAllocationSize) {
        throw std::bad_alloc();
    }
    if (void* pointer = std::malloc(size == 0 ? 1 : size)) {
        return pointer;
    }
    throw std::bad_alloc();
}

void* operator new[](std::size_t size)
{
    return ::operator new(size);
}

// AddressSanitizer brings its own nothrow variants. Without these, memory that they
// allocate reaches std::free() through the replaced operators and stops the program.
void* operator new(std::size_t size, const std::nothrow_t&) noexcept
{
    try {
        return ::operator new(size);
    }
    catch (const std::bad_alloc&) {
        return nullptr;
    }
}

void* operator new[](std::size_t size, const std::nothrow_t& tag) noexcept
{
    return ::operator new(size, tag);
}

void operator delete(void* pointer) noexcept
{
    std::free(pointer);
}

void operator delete[](void* pointer) noexcept
{
    std::free(pointer);
}

void operator delete(void* pointer, std::size_t) noexcept
{
    std::free(pointer);
}

void operator delete[](void* pointer, std::size_t) noexcept
{
    std::free(pointer);
}

void operator delete(void* pointer, const std::nothrow_t&) noexcept
{
    std::free(pointer);
}

void operator delete[](void* pointer, const std::nothrow_t&) noexcept
{
    std::free(pointer);
}

TEST_F(DocumentCrossDocumentSnapshotTest, AllocationFailureRollsBackReservations)
{
    const char* preloaded = std::getenv("LD_PRELOAD");  // NOLINT(concurrency-mt-unsafe)
    if (preloaded && std::strstr(preloaded, "vgpreload")) {
        GTEST_SKIP() << "Valgrind replaces the allocator used to inject allocation failures";
    }

    const auto identityA = *_docA->collaborationRevisions().documentIdentity();
    const auto identityB = *_docB->collaborationRevisions().documentIdentity();

    // Prepopulate the reservation slots so the armed call only allocates for
    // the reservedInOrder vector growth.
    const auto warmup = App::tryReserveDocumentsForCrossDocumentCommand(
        {identityA, identityB},
        App::DocumentCrossDocumentDependencyKind::DeclaredSnapshot);
    ASSERT_EQ(warmup.result, App::DocumentCrossDocumentReservationResult::Reserved);
    App::releaseCrossDocumentReservations(warmup.reservedInOrder);

    std::vector<App::DocumentRevisionIdentityBinding> identities {identityA, identityB};
    bool threw = false;
    try {
        ScopedAllocationFailure failure {2 * sizeof(App::DocumentRevisionIdentityBinding)};
        static_cast<void>(App::tryReserveDocumentsForCrossDocumentCommand(
            std::move(identities),
            App::DocumentCrossDocumentDependencyKind::DeclaredSnapshot));
    }
    catch (const std::bad_alloc&) {
        threw = true;
    }
    ASSERT_TRUE(threw);

    const auto retryFirst = App::tryReserveDocumentsForCrossDocumentCommand(
        {identityA},
        App::DocumentCrossDocumentDependencyKind::DeclaredSnapshot);
    EXPECT_EQ(retryFirst.result, App::DocumentCrossDocumentReservationResult::Reserved);
    App::releaseCrossDocumentReservations(retryFirst.reservedInOrder);

    const auto retryBoth = App::tryReserveDocumentsForCrossDocumentCommand(
        {identityA, identityB},
        App::DocumentCrossDocumentDependencyKind::DeclaredSnapshot);
    EXPECT_EQ(retryBoth.result, App::DocumentCrossDocumentReservationResult::Reserved);
    App::releaseCrossDocumentReservations(retryBoth.reservedInOrder);
}
