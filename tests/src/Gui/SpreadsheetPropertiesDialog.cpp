// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QCheckBox>
#include <QLineEdit>
#include <QRadioButton>
#include <QtTest/QTest>

#include <App/Application.h>
#include <App/Document.h>
#include <App/Range.h>
#include <Base/Exception.h>
#include <Base/Interpreter.h>
#include <Base/Tools.h>
#include <Gui/Application.h>
#include <Gui/Document.h>
#include <Mod/Spreadsheet/App/Cell.h>
#include <Mod/Spreadsheet/App/Sheet.h>
#include <Mod/Spreadsheet/Gui/PropertiesDialog.h>

#include "QtApplicationEnvironment.h"

#include <Python.h>

#include <atomic>
#include <functional>
#include <future>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace App::Internal
{
// Use the existing private Document friend solely in this test translation unit.
class DocumentStructuralCompatibilityTestAccess
{
public:
    static bool tryAcquireWriterExclusion(Document& document)
    {
        Document::WriterExclusionScope scope(document);
        return scope.acquired();
    }

    static bool tryAcquireAndHoldWriterExclusion(
        Document& document,
        std::promise<bool>& result,
        std::shared_future<void> releaseSignal
    )
    {
        Document::WriterExclusionScope scope(document);
        const bool acquired = scope.acquired();
        result.set_value(acquired);
        if (acquired) {
            releaseSignal.wait();
        }
        return acquired;
    }

    static void withWriterExclusion(Document& document, const std::function<void()>& action)
    {
        Document::WriterExclusionScope scope(document);
        if (!scope.acquired()) {
            throw Base::RuntimeError("writer exclusion was not acquired");
        }
        action();
    }
};
}  // namespace App::Internal

namespace
{

bool tryWriterExclusionOnOtherThread(App::Document& document)
{
    bool acquired = false;
    std::thread([&] {
        acquired = App::Internal::DocumentStructuralCompatibilityTestAccess::tryAcquireWriterExclusion(
            document
        );
    }).join();
    return acquired;
}

std::string callableName(PyObject* arg)
{
    if (!arg) {
        return {};
    }
    PyObject* nameObj = PyObject_GetAttrString(arg, "__name__");
    if (!nameObj) {
        PyErr_Clear();
        return {};
    }
    std::string result;
    if (const char* utf8 = PyUnicode_AsUTF8(nameObj)) {
        result = utf8;
    }
    else {
        PyErr_Clear();
    }
    Py_DECREF(nameObj);
    return result;
}

class PythonProfileGuard final
{
public:
    using Callback = std::function<void(int what, const std::string& name)>;

    explicit PythonProfileGuard(Callback callback)
        : _callback(std::move(callback))
    {
        Base::PyGILStateLocker lock;
        _activeCallback = &_callback;
        PyEval_SetProfile(&PythonProfileGuard::trampoline, nullptr);
    }

    ~PythonProfileGuard()
    {
        Base::PyGILStateLocker lock;
        PyEval_SetProfile(nullptr, nullptr);
        _activeCallback = nullptr;
    }

    PythonProfileGuard(const PythonProfileGuard&) = delete;
    PythonProfileGuard& operator=(const PythonProfileGuard&) = delete;

private:
    static int trampoline(PyObject* /*obj*/, PyFrameObject* /*frame*/, int what, PyObject* arg)
    {
        if (!_activeCallback || (what != PyTrace_C_CALL && what != PyTrace_C_RETURN)) {
            return 0;
        }
        try {
            const std::string name = callableName(arg);
            if (!name.empty()) {
                (*_activeCallback)(what, name);
            }
        }
        catch (...) {
            // Never let a C++ exception unwind across CPython's C profiler frame.
        }
        return 0;
    }

    Callback _callback;
    static inline Callback* _activeCallback {nullptr};
};

class ScopedBackgroundWriterExclusion final
{
public:
    explicit ScopedBackgroundWriterExclusion(App::Document& document)
        : _releaseFuture(_releasePromise.get_future().share())
        , _thread([this, &document] {
            App::Internal::DocumentStructuralCompatibilityTestAccess::tryAcquireAndHoldWriterExclusion(
                document,
                _acquiredPromise,
                _releaseFuture
            );
        })
        , _acquired(_acquiredPromise.get_future().get())
    {}

    ~ScopedBackgroundWriterExclusion()
    {
        release();
    }

    ScopedBackgroundWriterExclusion(const ScopedBackgroundWriterExclusion&) = delete;
    ScopedBackgroundWriterExclusion& operator=(const ScopedBackgroundWriterExclusion&) = delete;

    [[nodiscard]] bool acquired() const noexcept
    {
        return _acquired;
    }

    void release()
    {
        if (!_released) {
            _released = true;
            _releasePromise.set_value();
        }
        if (_thread.joinable()) {
            _thread.join();
        }
    }

private:
    std::promise<bool> _acquiredPromise;
    std::promise<void> _releasePromise;
    std::shared_future<void> _releaseFuture;
    std::thread _thread;
    bool _acquired {false};
    bool _released {false};
};

class SpreadsheetPropertiesDialogTest : public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        Gui::Test::ensureGuiApplication(true);
        Base::Interpreter().runString("import Spreadsheet, SpreadsheetGui");
    }

    void SetUp() override
    {
        _documentName = App::GetApplication().getUniqueDocumentName("SpreadsheetPropertiesDialog");
        _document = App::GetApplication().newDocument(_documentName.c_str());
        ASSERT_NE(_document, nullptr);
        auto* guiDocument = Gui::Application::Instance->getDocument(_document);
        ASSERT_NE(guiDocument, nullptr);
        Gui::Application::Instance->setActiveDocument(guiDocument);
        App::GetApplication().setActiveDocument(_document->getName());

        _sheet = _document->addObject<Spreadsheet::Sheet>("Sheet");
        ASSERT_NE(_sheet, nullptr);
        _sheet->setCell("A1", "10");
        _sheet->setCell("B1", "20");
        _document->recompute();
    }

    void TearDown() override
    {
        if (!_documentName.empty() && App::GetApplication().getDocument(_documentName.c_str())) {
            App::GetApplication().closeDocument(_documentName.c_str());
        }
    }

    int cellAlignment(const char* address) const
    {
        const auto* cell = _sheet->getCell(App::CellAddress(address));
        int alignment = 0;
        if (cell) {
            (void)cell->getAlignment(alignment);
        }
        return alignment;
    }

    std::set<std::string> cellStyle(const char* address) const
    {
        const auto* cell = _sheet->getCell(App::CellAddress(address));
        std::set<std::string> style;
        if (cell) {
            (void)cell->getStyle(style);
        }
        return style;
    }

    std::string cellDisplayUnit(const char* address) const
    {
        const auto* cell = _sheet->getCell(App::CellAddress(address));
        Spreadsheet::DisplayUnit unit;
        if (cell && cell->getDisplayUnit(unit)) {
            return unit.stringRep;
        }
        return {};
    }

    std::string cellAlias(const char* address) const
    {
        const auto* cell = _sheet->getCell(App::CellAddress(address));
        std::string alias;
        if (cell && cell->getAlias(alias)) {
            return alias;
        }
        return {};
    }

    std::string _documentName;
    App::Document* _document {nullptr};
    Spreadsheet::Sheet* _sheet {nullptr};
};

TEST_F(SpreadsheetPropertiesDialogTest, WriterSpanBlocksConcurrentCommandBetweenPropertyChanges)
{
    SpreadsheetGui::PropertiesDialog dialog(_sheet, {App::Range("A1")});

    auto* alignRight = dialog.findChild<QRadioButton*>(QStringLiteral("alignRight"));
    auto* styleBold = dialog.findChild<QCheckBox*>(QStringLiteral("styleBold"));
    auto* displayUnit = dialog.findChild<QLineEdit*>(QStringLiteral("displayUnit"));
    auto* aliasEdit = dialog.findChild<QLineEdit*>(QStringLiteral("alias"));
    ASSERT_NE(alignRight, nullptr);
    ASSERT_NE(styleBold, nullptr);
    ASSERT_NE(displayUnit, nullptr);
    ASSERT_NE(aliasEdit, nullptr);

    alignRight->click();
    styleBold->click();
    QTest::keyClicks(displayUnit, QStringLiteral("mm"));
    QTest::keyClicks(aliasEdit, QStringLiteral("Width"));

    std::promise<void> startAttempt;
    std::promise<bool> attemptResult;
    std::promise<void> releaseExclusion;
    auto releaseFuture = releaseExclusion.get_future().share();
    std::thread competitor([&] {
        startAttempt.get_future().wait();
        App::Internal::DocumentStructuralCompatibilityTestAccess::tryAcquireAndHoldWriterExclusion(
            *_document,
            attemptResult,
            releaseFuture
        );
    });
    bool startedCompetitor = false;
    bool releasedCompetitor = false;
    Base::ScopeGuard joinCompetitor([&] {
        if (!startedCompetitor) {
            startAttempt.set_value();
        }
        if (!releasedCompetitor) {
            releaseExclusion.set_value();
        }
        if (competitor.joinable()) {
            competitor.join();
        }
    });

    bool sawAlignmentReturn = false;
    bool acquiredBetweenChanges = true;
    bool sawCommitSignal = false;
    bool acquiredDuringCommit = true;
    bool sawRecomputeCall = false;
    bool acquiredBeforeRecompute = false;

    auto commitConnection = _document->signalCommitTransaction.connect([&](const App::Document&) {
        sawCommitSignal = true;
        acquiredDuringCommit = tryWriterExclusionOnOtherThread(*_document);
    });
    Base::ScopeGuard disconnectCommit([&] { commitConnection.disconnect(); });

    {
        PythonProfileGuard profile([&](int what, const std::string& name) {
            if (what == PyTrace_C_RETURN && name == "setAlignment" && !sawAlignmentReturn) {
                sawAlignmentReturn = true;
                startedCompetitor = true;
                startAttempt.set_value();
                Py_BEGIN_ALLOW_THREADS
                acquiredBetweenChanges = attemptResult.get_future().get();
                Py_END_ALLOW_THREADS
            }
            else if (what == PyTrace_C_CALL && name == "recompute" && !sawRecomputeCall) {
                sawRecomputeCall = true;
                Py_BEGIN_ALLOW_THREADS
                acquiredBeforeRecompute = tryWriterExclusionOnOtherThread(*_document);
                Py_END_ALLOW_THREADS
            }
        });

        EXPECT_NO_THROW(dialog.apply());
    }

    releasedCompetitor = true;
    releaseExclusion.set_value();
    competitor.join();

    EXPECT_TRUE(sawAlignmentReturn);
    EXPECT_FALSE(acquiredBetweenChanges);
    EXPECT_TRUE(sawCommitSignal);
    EXPECT_FALSE(acquiredDuringCommit);
    EXPECT_TRUE(sawRecomputeCall);
    EXPECT_TRUE(acquiredBeforeRecompute);
    EXPECT_FALSE(_document->hasPendingTransaction());
    EXPECT_EQ(_document->getBookedTransactionID(), App::NullTransaction);
    EXPECT_NE(cellAlignment("A1") & Spreadsheet::Cell::ALIGNMENT_RIGHT, 0);
    EXPECT_EQ(cellStyle("A1"), std::set<std::string>({"bold"}));
    EXPECT_EQ(cellDisplayUnit("A1"), "mm");
    EXPECT_EQ(cellAlias("A1"), "Width");
    EXPECT_TRUE(tryWriterExclusionOnOtherThread(*_document));
}

TEST_F(SpreadsheetPropertiesDialogTest, WriterSpanCoversMultipleSelectedRanges)
{
    SpreadsheetGui::PropertiesDialog dialog(_sheet, {App::Range("A1"), App::Range("B1")});

    auto* alignRight = dialog.findChild<QRadioButton*>(QStringLiteral("alignRight"));
    ASSERT_NE(alignRight, nullptr);
    alignRight->click();

    std::promise<void> startAttempt;
    std::promise<bool> attemptResult;
    std::promise<void> releaseExclusion;
    auto releaseFuture = releaseExclusion.get_future().share();
    std::thread competitor([&] {
        startAttempt.get_future().wait();
        App::Internal::DocumentStructuralCompatibilityTestAccess::tryAcquireAndHoldWriterExclusion(
            *_document,
            attemptResult,
            releaseFuture
        );
    });
    bool startedCompetitor = false;
    bool releasedCompetitor = false;
    Base::ScopeGuard joinCompetitor([&] {
        if (!startedCompetitor) {
            startAttempt.set_value();
        }
        if (!releasedCompetitor) {
            releaseExclusion.set_value();
        }
        if (competitor.joinable()) {
            competitor.join();
        }
    });

    int alignmentReturns = 0;
    bool acquiredBetweenRanges = true;
    {
        PythonProfileGuard profile([&](int what, const std::string& name) {
            if (what == PyTrace_C_RETURN && name == "setAlignment") {
                ++alignmentReturns;
                if (alignmentReturns == 1) {
                    startedCompetitor = true;
                    startAttempt.set_value();
                    Py_BEGIN_ALLOW_THREADS
                    acquiredBetweenRanges = attemptResult.get_future().get();
                    Py_END_ALLOW_THREADS
                }
            }
        });

        EXPECT_NO_THROW(dialog.apply());
    }

    releasedCompetitor = true;
    releaseExclusion.set_value();
    competitor.join();

    EXPECT_EQ(alignmentReturns, 2);
    EXPECT_FALSE(acquiredBetweenRanges);
    EXPECT_FALSE(_document->hasPendingTransaction());
    EXPECT_NE(cellAlignment("A1") & Spreadsheet::Cell::ALIGNMENT_RIGHT, 0);
    EXPECT_NE(cellAlignment("B1") & Spreadsheet::Cell::ALIGNMENT_RIGHT, 0);
    EXPECT_TRUE(tryWriterExclusionOnOtherThread(*_document));
}

TEST_F(SpreadsheetPropertiesDialogTest, WriterExclusionBeforeApplyRefusesBeforeOpeningTransaction)
{
    SpreadsheetGui::PropertiesDialog dialog(_sheet, {App::Range("A1")});
    const int initialAlignment = cellAlignment("A1");

    auto* alignRight = dialog.findChild<QRadioButton*>(QStringLiteral("alignRight"));
    auto* styleBold = dialog.findChild<QCheckBox*>(QStringLiteral("styleBold"));
    ASSERT_NE(alignRight, nullptr);
    ASSERT_NE(styleBold, nullptr);
    alignRight->click();
    styleBold->click();

    ScopedBackgroundWriterExclusion holder(*_document);
    ASSERT_TRUE(holder.acquired());
    EXPECT_THROW(dialog.apply(), Base::RuntimeError);
    EXPECT_FALSE(_document->hasPendingTransaction());
    EXPECT_EQ(_document->getBookedTransactionID(), App::NullTransaction);
    EXPECT_EQ(cellAlignment("A1"), initialAlignment);
    EXPECT_TRUE(cellStyle("A1").empty());

    holder.release();
    EXPECT_TRUE(tryWriterExclusionOnOtherThread(*_document));
}

TEST_F(SpreadsheetPropertiesDialogTest, NoChangesAbortsTransactionAndHonorsWriterExclusion)
{
    SpreadsheetGui::PropertiesDialog dialog(_sheet, {App::Range("A1")});

    {
        ScopedBackgroundWriterExclusion holder(*_document);
        ASSERT_TRUE(holder.acquired());
        EXPECT_THROW(dialog.apply(), Base::RuntimeError);
        EXPECT_FALSE(_document->hasPendingTransaction());
        EXPECT_EQ(_document->getBookedTransactionID(), App::NullTransaction);
    }

    bool sawRecomputeCall = false;
    {
        PythonProfileGuard profile([&](int what, const std::string& name) {
            if (what == PyTrace_C_CALL && name == "recompute") {
                sawRecomputeCall = true;
            }
        });
        EXPECT_NO_THROW(dialog.apply());
    }

    EXPECT_FALSE(sawRecomputeCall);
    EXPECT_FALSE(_document->hasPendingTransaction());
    EXPECT_EQ(_document->getBookedTransactionID(), App::NullTransaction);
    EXPECT_TRUE(tryWriterExclusionOnOtherThread(*_document));
}

TEST_F(SpreadsheetPropertiesDialogTest, FailureMidApplyAbortsTransactionUnderWriterSpan)
{
    SpreadsheetGui::PropertiesDialog dialog(_sheet, {App::Range("A1")});
    const int initialAlignment = cellAlignment("A1");

    auto* alignRight = dialog.findChild<QRadioButton*>(QStringLiteral("alignRight"));
    auto* styleBold = dialog.findChild<QCheckBox*>(QStringLiteral("styleBold"));
    auto* aliasEdit = dialog.findChild<QLineEdit*>(QStringLiteral("alias"));
    ASSERT_NE(alignRight, nullptr);
    ASSERT_NE(styleBold, nullptr);
    ASSERT_NE(aliasEdit, nullptr);

    alignRight->click();
    styleBold->click();
    QTest::keyClicks(aliasEdit, QStringLiteral("SharedAlias"));

    // Create an alias conflict after dialog validation so setAlias fails after
    // setAlignment and setStyle have already run inside apply().
    _sheet->setAlias(App::CellAddress("B1"), "SharedAlias");

    bool sawAbortSignal = false;
    bool acquiredDuringAbort = true;
    auto abortConnection = _document->signalAbortTransaction.connect([&](const App::Document&) {
        sawAbortSignal = true;
        acquiredDuringAbort = tryWriterExclusionOnOtherThread(*_document);
    });
    Base::ScopeGuard disconnectAbort([&] { abortConnection.disconnect(); });

    EXPECT_THROW(dialog.apply(), Base::Exception);
    EXPECT_TRUE(sawAbortSignal);
    EXPECT_FALSE(acquiredDuringAbort);
    EXPECT_FALSE(_document->hasPendingTransaction());
    EXPECT_EQ(_document->getBookedTransactionID(), App::NullTransaction);
    EXPECT_EQ(cellAlignment("A1"), initialAlignment);
    EXPECT_TRUE(cellStyle("A1").empty());
    EXPECT_EQ(cellAlias("A1"), "");
    EXPECT_EQ(cellAlias("B1"), "SharedAlias");
    EXPECT_TRUE(tryWriterExclusionOnOtherThread(*_document));
}

TEST_F(SpreadsheetPropertiesDialogTest, SameThreadWriterExclusionReentersApply)
{
    SpreadsheetGui::PropertiesDialog dialog(_sheet, {App::Range("A1")});

    auto* alignRight = dialog.findChild<QRadioButton*>(QStringLiteral("alignRight"));
    auto* styleBold = dialog.findChild<QCheckBox*>(QStringLiteral("styleBold"));
    ASSERT_NE(alignRight, nullptr);
    ASSERT_NE(styleBold, nullptr);
    alignRight->click();
    styleBold->click();

    _document->setStatus(App::Document::SkipRecompute, true);
    Base::ScopeGuard restoreSkipRecompute([&] {
        _document->setStatus(App::Document::SkipRecompute, false);
    });

    App::Internal::DocumentStructuralCompatibilityTestAccess::withWriterExclusion(*_document, [&] {
        EXPECT_NO_THROW(dialog.apply());
    });

    EXPECT_FALSE(_document->hasPendingTransaction());
    EXPECT_NE(cellAlignment("A1") & Spreadsheet::Cell::ALIGNMENT_RIGHT, 0);
    EXPECT_EQ(cellStyle("A1"), std::set<std::string>({"bold"}));
    EXPECT_TRUE(tryWriterExclusionOnOtherThread(*_document));
}

}  // namespace
