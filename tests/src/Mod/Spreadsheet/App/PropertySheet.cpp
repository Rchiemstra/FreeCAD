// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <QScopeGuard>
#include "src/App/InitApplication.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <ostream>
#include <stdexcept>
#include <thread>

#include <App/Application.h>
#include <App/Document.h>
#include <App/Expression.h>
#include <App/ExpressionParser.h>
#include <App/ObjectIdentifier.h>
#include <App/Property.h>
#include <App/PropertyStandard.h>
#include <App/Transactions.h>
#include <Base/Exception.h>
#include <Base/Interpreter.h>
#include <Mod/Spreadsheet/App/Sheet.h>
#include <Mod/Spreadsheet/App/PropertySheet.h>

namespace App
{
AppExport void markExpressionContainerSnapshotForTest(PropertyExpressionContainer& container);
AppExport void registerExpressionContainerWithdrawWaitHook(void (*hook)()) noexcept;
}

class PropertySheetTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }
    void SetUp() override
    {
        _sheet = std::make_unique<Spreadsheet::Sheet>();
        _propertySheet = std::make_unique<Spreadsheet::PropertySheet>(_sheet.get());
    }
    void TearDown() override
    {
        _sheet.reset();
        _propertySheet.reset();
    }

    /// Get a non-owning pointer to the internal PropertySheet for this test
    Spreadsheet::PropertySheet* propertySheet()
    {
        return _propertySheet.get();
    }

private:
    std::unique_ptr<Spreadsheet::Sheet> _sheet;
    std::unique_ptr<Spreadsheet::PropertySheet> _propertySheet;
};

TEST_F(PropertySheetTest, isValidCellAddressNameValidNames)  // NOLINT
{
    std::vector<std::string> validAddressNames {"A1", "Z1024", "AA42", "ZZ4096"};
    for (const auto& name : validAddressNames) {
        EXPECT_TRUE(propertySheet()->isValidCellAddressName(name))
            << "\"" << name << "\" was not accepted as a cell name, and should be";
    }
}

TEST_F(PropertySheetTest, isValidCellAddressNameInvalidNames)  // NOLINT
{
    std::vector<std::string> invalidAddressNames {
        "Bork",
        "Bork_de_bork",
        "A",
        "42",
        "AAA1",     // Too many characters to start, AAA is not a valid column
        "ZZ123456"  // Too large a number to end, 123456 is not a valid row
    };
    for (const auto& name : invalidAddressNames) {
        EXPECT_FALSE(propertySheet()->isValidCellAddressName(name))
            << "\"" << name << "\" was accepted as a cell name, and should not be";
    }
}

TEST_F(PropertySheetTest, validAliases)  // NOLINT
{
    std::vector<std::string> validAliases {
        "Bork",
        "Bork_de_bork"
        "A",
        "AA123456"
    };
    for (const auto& name : validAliases) {
        EXPECT_TRUE(propertySheet()->isValidAlias(name))
            << "\"" << name << "\" was not accepted as an alias name, and should be";
    }
}

TEST_F(PropertySheetTest, invalidAliases)  // NOLINT
{
    std::vector<std::string>
        invalidAliases {"A1", "ZZ1234", "mm", "no spaces allowed", "\'NoLeadingQuotes"};

    for (const auto& name : invalidAliases) {
        EXPECT_FALSE(propertySheet()->isValidAlias(name))
            << "\"" << name << "\" was accepted as an alias name, and should not be";
    }
}

namespace
{
int liveTrackingExpressions = 0;

class TrackingExpression: public App::Expression
{
public:
    explicit TrackingExpression(const App::DocumentObject* owner)
        : App::Expression(owner)
    {
        ++liveTrackingExpressions;
    }

    ~TrackingExpression() override
    {
        --liveTrackingExpressions;
    }

    App::ExpressionPtr simplify() const override
    {
        return copy();
    }

protected:
    App::Expression* _copy() const override
    {
        return new TrackingExpression(owner);
    }

    void _toString(std::ostream& ss, bool, int) const override
    {
        ss << "1";
    }

    Py::Object _getPyValue() const override
    {
        return Py::Object();
    }
};

class ThrowingCopyExpression: public App::Expression
{
public:
    explicit ThrowingCopyExpression(const App::DocumentObject* owner)
        : App::Expression(owner)
    {}

    App::ExpressionPtr simplify() const override
    {
        return copy();
    }

protected:
    App::Expression* _copy() const override
    {
        throw std::runtime_error("cell copy failed");
    }

    void _toString(std::ostream&, bool, int) const override
    {}

    Py::Object _getPyValue() const override
    {
        return Py::Object();
    }
};
}  // namespace

TEST(PropertySheetCopyTest, FreesCopiedCellsWhenCellCopyThrows)
{
    tests::initApplication();
    const std::string docName =
        App::GetApplication().getUniqueDocumentName("PropertySheetCopyThrow");
    auto* doc = App::GetApplication().newDocument(docName.c_str());
    ASSERT_NE(doc, nullptr);
    auto* sheet = freecad_cast<Spreadsheet::Sheet*>(
        doc->addObject("Spreadsheet::Sheet", "Sheet")
    );
    ASSERT_NE(sheet, nullptr);

    std::map<App::ObjectIdentifier, App::ExpressionPtr> expressions;
    expressions.emplace(
        App::ObjectIdentifier(sheet, std::string("A1")),
        std::make_unique<TrackingExpression>(sheet)
    );
    expressions.emplace(
        App::ObjectIdentifier(sheet, std::string("B1")),
        std::make_unique<ThrowingCopyExpression>(sheet)
    );
    sheet->getCells()->setExpressions(std::move(expressions));

    const int beforeCopy = liveTrackingExpressions;
    ASSERT_EQ(beforeCopy, 1);
    std::unique_ptr<App::Property> copy;
    EXPECT_THROW(copy.reset(sheet->getCells()->Copy()), std::runtime_error);
    EXPECT_EQ(liveTrackingExpressions, beforeCopy);

    sheet->getCells()->clear();
    EXPECT_EQ(liveTrackingExpressions, 0);
    App::GetApplication().closeDocument(docName.c_str());
}

namespace
{
struct SheetSnapshotProbe
{
    std::mutex mutex;
    std::condition_variable changed;
    bool visitEntered = false;
    bool releaseVisit = false;
    bool expressionDestroyed = false;
    bool withdrawalWaited = false;
    bool destroyedBeforeWithdrawal = false;
    bool removalFinished = false;
};

class BlockingSheetExpression final: public App::Expression
{
public:
    BlockingSheetExpression(const App::DocumentObject* owner,
                            bool copied,
                            std::shared_ptr<SheetSnapshotProbe> probe)
        : App::Expression(owner)
        , copied(copied)
        , probe(std::move(probe))
    {}

    ~BlockingSheetExpression() override
    {
        if (blocked) {
            std::lock_guard lock(probe->mutex);
            probe->expressionDestroyed = true;
            probe->changed.notify_all();
        }
    }

    App::ExpressionPtr simplify() const override
    {
        return copy();
    }

protected:
    App::Expression* _copy() const override
    {
        return new BlockingSheetExpression(getOwner(), true, probe);
    }

    void _toString(std::ostream& ss, bool, int) const override
    {
        ss << "1";
    }

    Py::Object _getPyValue() const override
    {
        return Py::Object();
    }

    bool _relabeledDocument(const std::string&,
                            const std::string&,
                            App::ExpressionVisitor&) override
    {
        if (copied) {
            std::unique_lock lock(probe->mutex);
            blocked = true;
            probe->visitEntered = true;
            probe->changed.notify_all();
            probe->changed.wait(lock, [&] { return probe->releaseVisit; });
        }
        return false;
    }

private:
    bool copied;
    bool blocked = false;
    std::shared_ptr<SheetSnapshotProbe> probe;
};

std::atomic<SheetSnapshotProbe*> activeSheetSnapshotProbe {nullptr};

void sheetSnapshotWithdrawHook()
{
    auto* probe = activeSheetSnapshotProbe.load(std::memory_order_acquire);
    if (!probe) {
        return;
    }
    std::lock_guard lock(probe->mutex);
    probe->withdrawalWaited = true;
    probe->destroyedBeforeWithdrawal = probe->expressionDestroyed;
    probe->changed.notify_all();
}

struct SheetSnapshotOutcome
{
    bool waited = false;
    bool destroyedBeforeWithdrawal = false;
    bool timedOut = false;
};

SheetSnapshotOutcome withdrawSheetTransactionSnapshot(
    App::Document& doc,
    std::unique_ptr<App::Transaction> transaction,
    const std::shared_ptr<SheetSnapshotProbe>& probe)
{
    SheetSnapshotOutcome outcome;
    activeSheetSnapshotProbe.store(probe.get(), std::memory_order_release);
    App::registerExpressionContainerWithdrawWaitHook(sheetSnapshotWithdrawHook);
    const auto cleanup = qScopeGuard([] {
        App::registerExpressionContainerWithdrawWaitHook(nullptr);
        activeSheetSnapshotProbe.store(nullptr, std::memory_order_release);
    });

    std::thread visitor([&] { App::GetApplication().signalRelabelDocument(doc); });
    {
        std::unique_lock lock(probe->mutex);
        if (!probe->changed.wait_for(
                lock,
                std::chrono::seconds(30),
                [&] { return probe->visitEntered; }
            )) {
            probe->releaseVisit = true;
            probe->changed.notify_all();
            lock.unlock();
            visitor.join();
            transaction.reset();
            outcome.timedOut = true;
            return outcome;
        }
    }

    std::thread remover([&] {
        transaction.reset();
        std::lock_guard lock(probe->mutex);
        probe->removalFinished = true;
        probe->changed.notify_all();
    });
    {
        std::unique_lock lock(probe->mutex);
        if (!probe->changed.wait_for(
                lock,
                std::chrono::seconds(30),
                [&] { return probe->withdrawalWaited || probe->removalFinished; }
            )) {
            outcome.timedOut = true;
        }
        outcome.waited = probe->withdrawalWaited;
        outcome.destroyedBeforeWithdrawal = probe->destroyedBeforeWithdrawal;
        probe->releaseVisit = true;
        probe->changed.notify_all();
    }
    visitor.join();
    remover.join();
    return outcome;
}
}  // namespace

TEST(PropertySheetRegistryTest, undoCopyWithdrawsBeforeCellsAreDestroyed)
{
    tests::initApplication();
    auto& application = App::GetApplication();
    const std::string docName = application.getUniqueDocumentName("PropertySheetRegistry");
    auto* doc = application.newDocument(docName.c_str());
    ASSERT_NE(doc, nullptr);
    const auto closeDocument = qScopeGuard([&] { application.closeDocument(docName.c_str()); });
    auto* sheet = freecad_cast<Spreadsheet::Sheet*>(
        doc->addObject("Spreadsheet::Sheet", "Sheet")
    );
    ASSERT_NE(sheet, nullptr);
    doc->Label.setValue(std::string(doc->Label.getValue()) + "-relabeled");

    auto probe = std::make_shared<SheetSnapshotProbe>();
    std::map<App::ObjectIdentifier, App::ExpressionPtr> expressions;
    expressions.emplace(
        App::ObjectIdentifier(sheet, std::string("A1")),
        std::make_unique<BlockingSheetExpression>(sheet, false, probe)
    );
    sheet->getCells()->setExpressions(std::move(expressions));

    auto transaction = std::make_unique<App::Transaction>();
    transaction->addObjectChange(sheet, sheet->getCells());

    const auto outcome = withdrawSheetTransactionSnapshot(*doc, std::move(transaction), probe);
    EXPECT_FALSE(outcome.timedOut);
    EXPECT_TRUE(outcome.waited);
    EXPECT_FALSE(outcome.destroyedBeforeWithdrawal);
}

namespace
{
struct SheetRenameProbe
{
    std::mutex mutex;
    std::condition_variable changed;
    bool renameEntered = false;
    bool releaseRename = false;
    bool abortRename = false;
    bool withdrawWaiting = false;
    bool gilHeldWhileWaiting = false;
    bool renameCompleted = false;
    bool visitorFinished = false;
    bool visitorFailed = false;
    bool removalFinished = false;
    bool removalFailed = false;
};

class BlockingRenameExpression final: public App::VariableExpression
{
public:
    BlockingRenameExpression(const App::DocumentObject* owner,
                             const App::ObjectIdentifier& path,
                             std::shared_ptr<SheetRenameProbe> probe)
        : App::VariableExpression(owner, path)
        , probe(std::move(probe))
    {}

protected:
    App::Expression* _copy() const override
    {
        return new BlockingRenameExpression(getOwner(), getPath(), probe);
    }

    bool _renameObjectIdentifier(
        const std::map<App::ObjectIdentifier, App::ObjectIdentifier>& paths,
        const App::ObjectIdentifier& path,
        App::ExpressionVisitor& visitor) override
    {
        {
            std::unique_lock lock(probe->mutex);
            probe->renameEntered = true;
            probe->changed.notify_all();
            probe->changed.wait(lock, [&] { return probe->releaseRename; });
            if (probe->abortRename) {
                return false;
            }
        }
        const bool renamed = App::VariableExpression::_renameObjectIdentifier(paths, path, visitor);
        std::lock_guard lock(probe->mutex);
        probe->renameCompleted = renamed;
        return renamed;
    }

private:
    std::shared_ptr<SheetRenameProbe> probe;
};

std::atomic<SheetRenameProbe*> activeSheetRenameProbe {nullptr};

void sheetRenameWithdrawHook()
{
    auto* probe = activeSheetRenameProbe.load(std::memory_order_acquire);
    if (!probe) {
        return;
    }
    std::lock_guard lock(probe->mutex);
    probe->withdrawWaiting = true;
    probe->gilHeldWhileWaiting = PyGILState_Check() != 0;
    probe->changed.notify_all();
}
}  // namespace

TEST(PropertySheetRegistryTest, withdrawalReleasesGilForRename)
{
    tests::initApplication();
    auto& application = App::GetApplication();
    const std::string docName = application.getUniqueDocumentName("PropertySheetRegistryGil");
    auto* doc = application.newDocument(docName.c_str());
    ASSERT_NE(doc, nullptr);
    const auto closeDocument = qScopeGuard([&] { application.closeDocument(docName.c_str()); });
    auto* sheet = freecad_cast<Spreadsheet::Sheet*>(
        doc->addObject("Spreadsheet::Sheet", "Sheet")
    );
    ASSERT_NE(sheet, nullptr);
    auto* target = doc->addObject("App::VarSet", "Target");
    ASSERT_NE(target, nullptr);
    auto* property = target->addDynamicProperty("App::PropertyInteger", "Old");
    ASSERT_NE(property, nullptr);

    auto* snapshot = dynamic_cast<Spreadsheet::PropertySheet*>(
        sheet->addDynamicProperty("Spreadsheet::PropertySheet", "Snapshot")
    );
    ASSERT_NE(snapshot, nullptr);
    auto probe = std::make_shared<SheetRenameProbe>();
    std::map<App::ObjectIdentifier, App::ExpressionPtr> expressions;
    expressions.emplace(
        App::ObjectIdentifier(sheet, std::string("A1")),
        std::make_unique<BlockingRenameExpression>(
            sheet,
            App::ObjectIdentifier::parse(sheet, "Target.Old"),
            probe
        )
    );
    snapshot->setExpressions(std::move(expressions));
    App::markExpressionContainerSnapshotForTest(*snapshot);

    activeSheetRenameProbe.store(probe.get(), std::memory_order_release);
    App::registerExpressionContainerWithdrawWaitHook(sheetRenameWithdrawHook);
    const auto cleanup = qScopeGuard([] {
        App::registerExpressionContainerWithdrawWaitHook(nullptr);
        activeSheetRenameProbe.store(nullptr, std::memory_order_release);
    });

    std::thread visitor([&] {
        try {
            if (!target->renameDynamicProperty(property, "Moved")) {
                std::lock_guard lock(probe->mutex);
                probe->visitorFailed = true;
            }
        }
        catch (...) {
            std::lock_guard lock(probe->mutex);
            probe->visitorFailed = true;
        }
        std::lock_guard lock(probe->mutex);
        probe->visitorFinished = true;
        probe->changed.notify_all();
    });
    bool entered = false;
    {
        std::unique_lock lock(probe->mutex);
        entered = probe->changed.wait_for(lock, std::chrono::seconds(30), [&] {
            return probe->renameEntered;
        });
        if (!entered) {
            probe->abortRename = true;
            probe->releaseRename = true;
            probe->changed.notify_all();
        }
    }
    if (!entered) {
        visitor.join();
        EXPECT_TRUE(entered);
        return;
    }

    std::thread remover([&] {
        Base::PyGILStateLocker gil;
        bool removed = false;
        try {
            removed = sheet->removeDynamicProperty("Snapshot");
        }
        catch (...) {
        }
        // Property::destroy() queues removal; a touch flushes the cleaner.
        App::PropertyString scrubber;
        scrubber.touch();
        std::lock_guard lock(probe->mutex);
        probe->removalFailed = !removed;
        probe->removalFinished = true;
        probe->changed.notify_all();
    });

    bool withdrawWaiting = false;
    bool gilHeldWhileWaiting = false;
    {
        std::unique_lock lock(probe->mutex);
        withdrawWaiting = probe->changed.wait_for(lock, std::chrono::seconds(30), [&] {
            return probe->withdrawWaiting;
        });
        gilHeldWhileWaiting = probe->gilHeldWhileWaiting;
        probe->abortRename = !withdrawWaiting || gilHeldWhileWaiting;
        probe->releaseRename = true;
        probe->changed.notify_all();
    }
    {
        std::unique_lock lock(probe->mutex);
        EXPECT_TRUE(probe->changed.wait_for(lock, std::chrono::seconds(30), [&] {
            return probe->removalFinished && probe->visitorFinished;
        }));
    }
    visitor.join();
    remover.join();

    EXPECT_TRUE(withdrawWaiting);
    EXPECT_FALSE(gilHeldWhileWaiting);
    EXPECT_FALSE(probe->abortRename);
    EXPECT_TRUE(probe->renameCompleted);
    EXPECT_FALSE(probe->visitorFailed);
    EXPECT_FALSE(probe->removalFailed);
    EXPECT_NE(target->getPropertyByName("Moved"), nullptr);
}

namespace
{
class HookedCellExpression final: public App::Expression
{
public:
    HookedCellExpression(const App::DocumentObject* owner, std::function<void()> hook)
        : App::Expression(owner)
        , hook(std::move(hook))
    {}

    App::ExpressionPtr simplify() const override
    {
        return copy();
    }

protected:
    App::Expression* _copy() const override
    {
        return new HookedCellExpression(getOwner(), {});
    }

    void _toString(std::ostream& ss, bool, int) const override
    {
        ss << "1";
    }

    Py::Object _getPyValue() const override
    {
        return Py::Object();
    }

    bool _relabeledDocument(const std::string&,
                            const std::string&,
                            App::ExpressionVisitor&) override
    {
        if (const auto local = hook) {
            local();
        }
        return false;
    }

private:
    std::function<void()> hook;
};

class BlockingRemovedSheetExpression final: public App::Expression
{
public:
    BlockingRemovedSheetExpression(const App::DocumentObject* owner,
                                   std::shared_ptr<SheetSnapshotProbe> probe)
        : App::Expression(owner)
        , probe(std::move(probe))
    {}

    ~BlockingRemovedSheetExpression() override
    {
        auto local = probe;
        if (blocked.load()) {
            std::lock_guard lock(local->mutex);
            local->expressionDestroyed = true;
            local->changed.notify_all();
        }
    }

    App::ExpressionPtr simplify() const override
    {
        return copy();
    }

protected:
    App::Expression* _copy() const override
    {
        return new BlockingRemovedSheetExpression(getOwner(), probe);
    }

    void _toString(std::ostream& ss, bool, int) const override
    {
        ss << "1";
    }

    Py::Object _getPyValue() const override
    {
        return Py::Object();
    }

    bool _relabeledDocument(const std::string&,
                            const std::string&,
                            App::ExpressionVisitor&) override
    {
        auto local = probe;
        std::unique_lock lock(local->mutex);
        blocked = true;
        local->visitEntered = true;
        local->changed.notify_all();
        local->changed.wait(lock, [&] { return local->releaseVisit; });
        if (local->expressionDestroyed) {
            throw Base::RuntimeError("sheet owner destroyed during visit");
        }
        return false;
    }

private:
    std::shared_ptr<SheetSnapshotProbe> probe;
    std::atomic<bool> blocked {false};
};
}  // namespace

TEST(PropertySheetRegistryTest, attachedSheetRemovalOnAnotherThreadIsRefusedDuringCellCallback)
{
    tests::initApplication();
    auto& application = App::GetApplication();
    const std::string docName =
        application.getUniqueDocumentName("PropertySheetAttachedRemoval");
    auto* doc = application.newDocument(docName.c_str());
    ASSERT_NE(doc, nullptr);
    const auto closeDocument = qScopeGuard([&] { application.closeDocument(docName.c_str()); });
    auto* sheet = freecad_cast<Spreadsheet::Sheet*>(
        doc->addObject("Spreadsheet::Sheet", "Sheet")
    );
    ASSERT_NE(sheet, nullptr);
    doc->Label.setValue(std::string(doc->Label.getValue()) + "-relabeled");
    const std::string sheetName = sheet->getNameInDocument();

    int calls = 0;
    std::string refusal;
    std::map<App::ObjectIdentifier, App::ExpressionPtr> expressions;
    expressions.emplace(
        App::ObjectIdentifier(sheet, std::string("A1")),
        std::make_unique<HookedCellExpression>(sheet, [&] {
            ++calls;
            std::thread other([&] {
                try {
                    doc->removeObject(sheetName.c_str());
                }
                catch (const Base::Exception& e) {
                    refusal = e.what();
                }
            });
            other.join();
            EXPECT_NE(doc->getObject(sheetName.c_str()), nullptr);
        })
    );
    sheet->getCells()->setExpressions(std::move(expressions));

    EXPECT_NO_THROW(application.signalRelabelDocument(*doc));
    EXPECT_EQ(calls, 1);
    EXPECT_NE(refusal.find("in use by an external link"), std::string::npos) << refusal;
    EXPECT_NO_THROW(doc->removeObject(sheetName.c_str()));
    EXPECT_EQ(doc->getObject(sheetName.c_str()), nullptr);
}

TEST(PropertySheetRegistryTest, removedSheetHistoryPurgeWaitsForCellCallback)
{
    tests::initApplication();
    auto& application = App::GetApplication();
    const std::string docName =
        application.getUniqueDocumentName("PropertySheetRemovedPurge");
    auto* doc = application.newDocument(docName.c_str());
    ASSERT_NE(doc, nullptr);
    const auto closeDocument = qScopeGuard([&] { application.closeDocument(docName.c_str()); });
    auto* sheet = freecad_cast<Spreadsheet::Sheet*>(
        doc->addObject("Spreadsheet::Sheet", "Sheet")
    );
    ASSERT_NE(sheet, nullptr);
    doc->Label.setValue(std::string(doc->Label.getValue()) + "-relabeled");
    const std::string sheetName = sheet->getNameInDocument();

    auto probe = std::make_shared<SheetSnapshotProbe>();
    std::map<App::ObjectIdentifier, App::ExpressionPtr> expressions;
    expressions.emplace(
        App::ObjectIdentifier(sheet, std::string("A1")),
        std::make_unique<BlockingRemovedSheetExpression>(sheet, probe)
    );
    sheet->getCells()->setExpressions(std::move(expressions));
    doc->openTransaction("remove sheet");
    doc->removeObject(sheetName.c_str());
    doc->commitTransaction();

    activeSheetSnapshotProbe.store(probe.get(), std::memory_order_release);
    App::registerExpressionContainerWithdrawWaitHook(sheetSnapshotWithdrawHook);
    const auto cleanup = qScopeGuard([] {
        App::registerExpressionContainerWithdrawWaitHook(nullptr);
        activeSheetSnapshotProbe.store(nullptr, std::memory_order_release);
    });

    bool visitorFailed = false;
    std::thread visitor([&] {
        try {
            App::GetApplication().signalRelabelDocument(*doc);
        }
        catch (...) {
            visitorFailed = true;
        }
    });
    bool entered = false;
    {
        std::unique_lock lock(probe->mutex);
        entered = probe->changed.wait_for(lock, std::chrono::seconds(30), [&] {
            return probe->visitEntered;
        });
        if (!entered) {
            probe->releaseVisit = true;
            probe->changed.notify_all();
        }
    }
    if (!entered) {
        visitor.join();
        FAIL() << "visit did not enter";
    }

    std::thread remover([&] {
        doc->clearUndos();
        std::lock_guard lock(probe->mutex);
        probe->removalFinished = true;
        probe->changed.notify_all();
    });
    bool observed = false;
    bool waited = false;
    bool finishedBeforeRelease = false;
    bool destroyedBeforeWithdrawal = false;
    {
        std::unique_lock lock(probe->mutex);
        observed = probe->changed.wait_for(lock, std::chrono::seconds(30), [&] {
            return probe->withdrawalWaited || probe->removalFinished;
        });
        waited = probe->withdrawalWaited;
        finishedBeforeRelease = probe->removalFinished;
        destroyedBeforeWithdrawal = probe->destroyedBeforeWithdrawal;
        probe->releaseVisit = true;
        probe->changed.notify_all();
    }
    visitor.join();
    remover.join();

    EXPECT_TRUE(observed);
    EXPECT_TRUE(waited);
    EXPECT_FALSE(finishedBeforeRelease);
    EXPECT_FALSE(destroyedBeforeWithdrawal);
    EXPECT_FALSE(visitorFailed);
}
