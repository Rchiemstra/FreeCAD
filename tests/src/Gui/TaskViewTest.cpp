// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <functional>
#include <string>
#include <utility>
#include <vector>

#include <QDialogButtonBox>
#include <QPointer>
#include <QWidget>

#include <App/Application.h>
#include <App/Document.h>
#include <Base/Exception.h>
#include <Base/Interpreter.h>
#include <Gui/Application.h>
#include <Gui/Control.h>
#include <Gui/Document.h>
#include <Gui/DockWindowManager.h>
#include <Gui/TaskView/TaskDialog.h>
#include <Gui/TaskView/TaskView.h>

#include "QtApplicationEnvironment.h"

namespace
{

class CallbackTaskDialog: public Gui::TaskView::TaskDialog
{
public:
    using Callback = std::function<bool(CallbackTaskDialog&)>;
    using VoidCallback = std::function<void(CallbackTaskDialog&)>;

    CallbackTaskDialog(
        Callback onAccept,
        Callback onReject,
        bool* closedFlag = nullptr,
        bool* destroyedSignalFlag = nullptr,
        bool withContent = true,
        VoidCallback onOpen = nullptr,
        VoidCallback onUndo = nullptr,
        VoidCallback onRedo = nullptr
    )
        : acceptCallback(std::move(onAccept))
        , rejectCallback(std::move(onReject))
        , openCallback(std::move(onOpen))
        , undoCallback(std::move(onUndo))
        , redoCallback(std::move(onRedo))
        , closedCalled(closedFlag)
    {
        if (withContent) {
            addTaskBox(new QWidget());
        }
        if (destroyedSignalFlag) {
            QObject::connect(
                this,
                &Gui::TaskView::TaskDialog::aboutToBeDestroyed,
                [destroyedSignalFlag]() { *destroyedSignalFlag = true; }
            );
        }
    }

    bool accept() override
    {
        if (acceptCallback) {
            auto callback = acceptCallback;
            return callback(*this);
        }
        return true;
    }

    bool reject() override
    {
        if (rejectCallback) {
            auto callback = rejectCallback;
            return callback(*this);
        }
        return true;
    }

    void open() override
    {
        if (openCallback) {
            auto callback = openCallback;
            callback(*this);
        }
    }

    void onUndo() override
    {
        if (undoCallback) {
            auto callback = undoCallback;
            callback(*this);
        }
    }

    void onRedo() override
    {
        if (redoCallback) {
            auto callback = redoCallback;
            callback(*this);
        }
    }

    void closed() override
    {
        if (closedCalled) {
            *closedCalled = true;
        }
    }

private:
    Callback acceptCallback;
    Callback rejectCallback;
    VoidCallback openCallback;
    VoidCallback undoCallback;
    VoidCallback redoCallback;
    bool* closedCalled {nullptr};
};

class ReviewTaskDialog: public CallbackTaskDialog
{
public:
    using CallbackTaskDialog::CallbackTaskDialog;
    using Action = std::function<void(ReviewTaskDialog&)>;

    void autoClosedOnTransactionChange() override
    {
        if (onAutoCloseTransaction) {
            auto callback = onAutoCloseTransaction;
            callback(*this);
        }
    }

    void activate() override
    {
        if (onActivate) {
            auto callback = onActivate;
            callback(*this);
        }
    }

    void deactivate() override
    {
        if (onDeactivate) {
            auto callback = onDeactivate;
            callback(*this);
        }
    }

    Action onAutoCloseTransaction;
    Action onActivate;
    Action onDeactivate;
};

class TaskViewAcceptRejectTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        Gui::Test::ensureGuiApplication();
        if (!Gui::Control().taskPanel()) {
            auto* dockManager = Gui::DockWindowManager::instance();
            auto* tasks = dockManager->findRegisteredDockWindow("Std_TaskView");
            ASSERT_NE(tasks, nullptr);
            ASSERT_NE(dockManager->addDockWindow("Tasks", tasks, Qt::RightDockWidgetArea), nullptr);
        }
    }

    void SetUp() override
    {
        taskView = Gui::Control().taskPanel();
        ASSERT_NE(taskView, nullptr);
    }

    void TearDown() override
    {
        for (auto it = createdDocs.rbegin(); it != createdDocs.rend(); ++it) {
            if (auto* doc = App::GetApplication().getDocument(it->c_str())) {
                if (Gui::Control().activeDialog(doc)) {
                    Gui::Control().closeDialog(doc);
                }
                App::GetApplication().closeDocument(it->c_str());
            }
        }
        createdDocs.clear();
    }

    App::Document* createDocument(const char* prefix, bool activate = true)
    {
        App::DocumentInitFlags flags;
        flags.createView = false;
        const std::string name = App::GetApplication().getUniqueDocumentName(prefix);
        auto* doc = App::GetApplication().newDocument(name.c_str(), name.c_str(), flags);
        createdDocs.push_back(name);
        if (activate) {
            App::GetApplication().setActiveDocument(doc);
        }
        return doc;
    }

    Gui::TaskView::TaskView* taskView {nullptr};
    std::vector<std::string> createdDocs;
};

TEST_F(TaskViewAcceptRejectTest, AcceptClosingDocumentReturnsCleanlyAndRemovesTaskEntry)
{
    App::Document* doc = createDocument("TaskViewAcceptClose");
    App::Document* trailingDoc = createDocument("TaskViewAcceptTrailing");
    ASSERT_NE(doc, nullptr);
    ASSERT_NE(trailingDoc, nullptr);
    const std::string docName = doc->getName();
    const int countBeforeClose = taskView->count();

    bool closedCalled = false;
    bool destroyedEmitted = false;
    auto* dialog = new CallbackTaskDialog(
        [docName](CallbackTaskDialog&) {
            App::GetApplication().closeDocument(docName.c_str());
            return true;
        },
        nullptr,
        &closedCalled,
        &destroyedEmitted
    );
    QPointer<Gui::TaskView::TaskDialog> dialogGuard(dialog);

    Gui::Control().showDialog(dialog, doc);
    ASSERT_EQ(Gui::Control().activeDialog(doc), dialog);

    Gui::Control().accept(doc);

    EXPECT_EQ(App::GetApplication().getDocument(docName.c_str()), nullptr);
    EXPECT_EQ(taskView->dialog(doc), nullptr);
    EXPECT_EQ(taskView->count(), countBeforeClose - 1);
    EXPECT_TRUE(dialogGuard.isNull());
    EXPECT_TRUE(closedCalled);
    EXPECT_TRUE(destroyedEmitted);
    EXPECT_EQ(taskView->dialog(trailingDoc), nullptr);

    // Also cover closing the tail entry while accept() returns false.
    const std::string trailingName = trailingDoc->getName();
    const int tailCountBeforeClose = taskView->count();
    bool tailClosed = false;
    bool tailDestroyed = false;
    auto* tailDialog = new CallbackTaskDialog(
        [trailingName](CallbackTaskDialog&) {
            App::GetApplication().closeDocument(trailingName.c_str());
            return false;
        },
        nullptr,
        &tailClosed,
        &tailDestroyed
    );
    QPointer<Gui::TaskView::TaskDialog> tailGuard(tailDialog);

    Gui::Control().showDialog(tailDialog, trailingDoc);
    ASSERT_EQ(Gui::Control().activeDialog(trailingDoc), tailDialog);

    Gui::Control().accept(trailingDoc);

    EXPECT_EQ(App::GetApplication().getDocument(trailingName.c_str()), nullptr);
    EXPECT_EQ(taskView->dialog(trailingDoc), nullptr);
    EXPECT_EQ(taskView->count(), tailCountBeforeClose - 1);
    EXPECT_TRUE(tailGuard.isNull());
    EXPECT_TRUE(tailClosed);
    EXPECT_TRUE(tailDestroyed);
}

TEST_F(TaskViewAcceptRejectTest, RejectClosingDocumentReturnsCleanlyAndRemovesTaskEntry)
{
    App::Document* doc = createDocument("TaskViewRejectClose");
    App::Document* trailingDoc = createDocument("TaskViewRejectTrailing");
    ASSERT_NE(doc, nullptr);
    ASSERT_NE(trailingDoc, nullptr);
    const std::string docName = doc->getName();
    const int countBeforeClose = taskView->count();

    bool closedCalled = false;
    bool destroyedEmitted = false;
    auto* dialog = new CallbackTaskDialog(
        nullptr,
        [docName](CallbackTaskDialog&) {
            App::GetApplication().closeDocument(docName.c_str());
            return true;
        },
        &closedCalled,
        &destroyedEmitted
    );
    QPointer<Gui::TaskView::TaskDialog> dialogGuard(dialog);

    Gui::Control().showDialog(dialog, doc);
    ASSERT_EQ(Gui::Control().activeDialog(doc), dialog);

    Gui::Control().reject(doc);

    EXPECT_EQ(App::GetApplication().getDocument(docName.c_str()), nullptr);
    EXPECT_EQ(taskView->dialog(doc), nullptr);
    EXPECT_EQ(taskView->count(), countBeforeClose - 1);
    EXPECT_TRUE(dialogGuard.isNull());
    EXPECT_TRUE(closedCalled);
    EXPECT_TRUE(destroyedEmitted);
    EXPECT_EQ(taskView->dialog(trailingDoc), nullptr);

    // Also cover closing the tail entry while reject() returns false.
    const std::string trailingName = trailingDoc->getName();
    const int tailCountBeforeClose = taskView->count();
    bool tailClosed = false;
    bool tailDestroyed = false;
    auto* tailDialog = new CallbackTaskDialog(
        nullptr,
        [trailingName](CallbackTaskDialog&) {
            App::GetApplication().closeDocument(trailingName.c_str());
            return false;
        },
        &tailClosed,
        &tailDestroyed
    );
    QPointer<Gui::TaskView::TaskDialog> tailGuard(tailDialog);

    Gui::Control().showDialog(tailDialog, trailingDoc);
    ASSERT_EQ(Gui::Control().activeDialog(trailingDoc), tailDialog);

    Gui::Control().reject(trailingDoc);

    EXPECT_EQ(App::GetApplication().getDocument(trailingName.c_str()), nullptr);
    EXPECT_EQ(taskView->dialog(trailingDoc), nullptr);
    EXPECT_EQ(taskView->count(), tailCountBeforeClose - 1);
    EXPECT_TRUE(tailGuard.isNull());
    EXPECT_TRUE(tailClosed);
    EXPECT_TRUE(tailDestroyed);
}

TEST_F(TaskViewAcceptRejectTest, AcceptAndRejectReplacingDialogPreserveReplacement)
{
    App::Document* doc = createDocument("TaskViewReplace");
    ASSERT_NE(doc, nullptr);
    const int buttonBoxesBefore = taskView->findChildren<QDialogButtonBox*>().size();

    bool initialAcceptClosed = false;
    bool initialAcceptDestroyed = false;
    QPointer<Gui::TaskView::TaskDialog> replacementAcceptGuard;
    auto* initialAccept = new CallbackTaskDialog(
        [doc, &replacementAcceptGuard](CallbackTaskDialog&) {
            auto* replacement = new CallbackTaskDialog(nullptr, nullptr);
            replacementAcceptGuard = replacement;
            Gui::Control().showDialog(replacement, doc);
            return true;
        },
        nullptr,
        &initialAcceptClosed,
        &initialAcceptDestroyed
    );
    QPointer<Gui::TaskView::TaskDialog> initialAcceptGuard(initialAccept);

    Gui::Control().showDialog(initialAccept, doc);
    ASSERT_EQ(Gui::Control().activeDialog(doc), initialAccept);

    Gui::Control().accept(doc);

    EXPECT_TRUE(initialAcceptGuard.isNull());
    EXPECT_TRUE(initialAcceptClosed);
    EXPECT_TRUE(initialAcceptDestroyed);
    ASSERT_FALSE(replacementAcceptGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(doc), replacementAcceptGuard.data());
    EXPECT_EQ(taskView->findChildren<QDialogButtonBox*>().size(), buttonBoxesBefore + 1);

    Gui::Control().accept(doc);
    EXPECT_TRUE(replacementAcceptGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(doc), nullptr);
    EXPECT_EQ(taskView->findChildren<QDialogButtonBox*>().size(), buttonBoxesBefore);

    bool initialRejectClosed = false;
    bool initialRejectDestroyed = false;
    QPointer<Gui::TaskView::TaskDialog> replacementRejectGuard;
    auto* initialReject = new CallbackTaskDialog(
        nullptr,
        [doc, &replacementRejectGuard](CallbackTaskDialog&) {
            auto* replacement = new CallbackTaskDialog(nullptr, nullptr);
            replacementRejectGuard = replacement;
            Gui::Control().showDialog(replacement, doc);
            return true;
        },
        &initialRejectClosed,
        &initialRejectDestroyed,
        /*withContent=*/false
    );
    QPointer<Gui::TaskView::TaskDialog> initialRejectGuard(initialReject);

    Gui::Control().showDialog(initialReject, doc);
    ASSERT_EQ(Gui::Control().activeDialog(doc), initialReject);

    Gui::Control().reject(doc);

    EXPECT_TRUE(initialRejectGuard.isNull());
    EXPECT_TRUE(initialRejectClosed);
    EXPECT_TRUE(initialRejectDestroyed);
    ASSERT_FALSE(replacementRejectGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(doc), replacementRejectGuard.data());
    EXPECT_EQ(taskView->findChildren<QDialogButtonBox*>().size(), buttonBoxesBefore + 1);

    Gui::Control().reject(doc);
    EXPECT_TRUE(replacementRejectGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(doc), nullptr);
    EXPECT_EQ(taskView->findChildren<QDialogButtonBox*>().size(), buttonBoxesBefore);
}

TEST_F(TaskViewAcceptRejectTest, AcceptAndRejectSurviveTaskInfoReallocation)
{
    App::Document* doc = createDocument("TaskViewRealloc");
    ASSERT_NE(doc, nullptr);

    auto* acceptDialog = new CallbackTaskDialog(
        [this](CallbackTaskDialog&) {
            const int additions = std::max(16, taskView->count() * 2 + 4);
            for (int i = 0; i < additions; ++i) {
                createDocument("TaskViewGrowAccept", true);
            }
            return true;
        },
        nullptr
    );
    QPointer<Gui::TaskView::TaskDialog> acceptGuard(acceptDialog);

    Gui::Control().showDialog(acceptDialog, doc);
    Gui::Control().accept(doc);

    EXPECT_TRUE(acceptGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(doc), nullptr);

    auto* rejectDialog = new CallbackTaskDialog(
        nullptr,
        [this](CallbackTaskDialog&) {
            const int additions = std::max(32, taskView->count() * 2 + 4);
            for (int i = 0; i < additions; ++i) {
                createDocument("TaskViewGrowReject", true);
            }
            return true;
        }
    );
    QPointer<Gui::TaskView::TaskDialog> rejectGuard(rejectDialog);

    Gui::Control().showDialog(rejectDialog, doc);
    Gui::Control().reject(doc);

    EXPECT_TRUE(rejectGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(doc), nullptr);
}

TEST_F(TaskViewAcceptRejectTest, AcceptAndRejectHandleMissingEntryNullDialogAndSelfRemoval)
{
    App::Document* unregisteredDoc = createDocument("TaskViewUnregistered", /*activate=*/false);
    ASSERT_NE(unregisteredDoc, nullptr);

    Gui::Control().accept(unregisteredDoc);
    Gui::Control().reject(unregisteredDoc);
    EXPECT_EQ(Gui::Control().activeDialog(unregisteredDoc), nullptr);

    App::Document* idleDoc = createDocument("TaskViewIdle", /*activate=*/true);
    ASSERT_NE(idleDoc, nullptr);

    Gui::Control().accept(idleDoc);
    Gui::Control().reject(idleDoc);
    EXPECT_EQ(Gui::Control().activeDialog(idleDoc), nullptr);

    auto* selfClosingAccept = new CallbackTaskDialog(
        [idleDoc](CallbackTaskDialog& self) {
            self.setProperty("taskview_accept_or_reject", QVariant());
            Gui::Control().closeDialog(idleDoc);
            return true;
        },
        nullptr
    );
    QPointer<Gui::TaskView::TaskDialog> acceptGuard(selfClosingAccept);

    Gui::Control().showDialog(selfClosingAccept, idleDoc);
    Gui::Control().accept(idleDoc);
    EXPECT_TRUE(acceptGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(idleDoc), nullptr);

    auto* selfClosingReject = new CallbackTaskDialog(
        nullptr,
        [idleDoc](CallbackTaskDialog& self) {
            self.setProperty("taskview_accept_or_reject", QVariant());
            Gui::Control().closeDialog(idleDoc);
            return true;
        }
    );
    QPointer<Gui::TaskView::TaskDialog> rejectGuard(selfClosingReject);

    Gui::Control().showDialog(selfClosingReject, idleDoc);
    Gui::Control().reject(idleDoc);
    EXPECT_TRUE(rejectGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(idleDoc), nullptr);
}

TEST_F(TaskViewAcceptRejectTest, AcceptAndRejectPreserveDeferredCloseAndStayOpenSemantics)
{
    App::Document* doc = createDocument("TaskViewDeferred");
    ASSERT_NE(doc, nullptr);

    bool requestDeferredClose = false;
    auto* acceptDialog = new CallbackTaskDialog(
        [doc, &requestDeferredClose](CallbackTaskDialog&) {
            if (requestDeferredClose) {
                Gui::Control().closeDialog(doc);
            }
            return false;
        },
        nullptr
    );
    QPointer<Gui::TaskView::TaskDialog> acceptGuard(acceptDialog);

    Gui::Control().showDialog(acceptDialog, doc);
    Gui::Control().accept(doc);
    ASSERT_FALSE(acceptGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(doc), acceptDialog);
    EXPECT_TRUE(acceptDialog->property("taskview_accept_or_reject").isNull());

    requestDeferredClose = true;
    Gui::Control().accept(doc);
    EXPECT_TRUE(acceptGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(doc), nullptr);

    bool requestRejectDeferredClose = false;
    auto* rejectDialog = new CallbackTaskDialog(
        nullptr,
        [doc, &requestRejectDeferredClose](CallbackTaskDialog&) {
            if (requestRejectDeferredClose) {
                Gui::Control().closeDialog(doc);
            }
            return false;
        }
    );
    QPointer<Gui::TaskView::TaskDialog> rejectGuard(rejectDialog);

    Gui::Control().showDialog(rejectDialog, doc);
    Gui::Control().reject(doc);
    ASSERT_FALSE(rejectGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(doc), rejectDialog);
    EXPECT_TRUE(rejectDialog->property("taskview_accept_or_reject").isNull());

    requestRejectDeferredClose = true;
    Gui::Control().reject(doc);
    EXPECT_TRUE(rejectGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(doc), nullptr);
}


TEST_F(TaskViewAcceptRejectTest, OpenClosingDialogReturnsCleanlyAndRemovesDialog)
{
    App::Document* doc = createDocument("TaskViewOpenClose");
    ASSERT_NE(doc, nullptr);
    const int buttonBoxesBefore = taskView->findChildren<QDialogButtonBox*>().size();

    bool closedCalled = false;
    bool destroyedEmitted = false;
    auto* dialog = new CallbackTaskDialog(
        nullptr,
        nullptr,
        &closedCalled,
        &destroyedEmitted,
        /*withContent=*/true,
        [doc](CallbackTaskDialog&) {
            Gui::Control().closeDialog(doc);
        }
    );
    QPointer<Gui::TaskView::TaskDialog> dialogGuard(dialog);

    Gui::Control().showDialog(dialog, doc);

    EXPECT_TRUE(dialogGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(doc), nullptr);
    EXPECT_EQ(taskView->dialog(doc), nullptr);
    EXPECT_TRUE(closedCalled);
    EXPECT_TRUE(destroyedEmitted);
    EXPECT_EQ(taskView->findChildren<QDialogButtonBox*>().size(), buttonBoxesBefore);
}

TEST_F(TaskViewAcceptRejectTest, OpenClosingDocumentReturnsCleanlyAndRemovesTaskEntry)
{
    App::Document* doc = createDocument("TaskViewOpenCloseDoc");
    ASSERT_NE(doc, nullptr);
    const std::string docName = doc->getName();
    const int countBefore = taskView->count();

    bool closedCalled = false;
    bool destroyedEmitted = false;
    auto* dialog = new CallbackTaskDialog(
        nullptr,
        nullptr,
        &closedCalled,
        &destroyedEmitted,
        /*withContent=*/true,
        [docName](CallbackTaskDialog&) {
            App::GetApplication().closeDocument(docName.c_str());
        }
    );
    QPointer<Gui::TaskView::TaskDialog> dialogGuard(dialog);

    Gui::Control().showDialog(dialog, doc);

    EXPECT_EQ(App::GetApplication().getDocument(docName.c_str()), nullptr);
    EXPECT_TRUE(dialogGuard.isNull());
    EXPECT_EQ(taskView->dialog(doc), nullptr);
    EXPECT_EQ(taskView->count(), countBefore - 1);
    EXPECT_TRUE(closedCalled);
    EXPECT_TRUE(destroyedEmitted);
}

TEST_F(TaskViewAcceptRejectTest, OpenGrowingTaskInfosKeepsDialogActive)
{
    App::Document* doc = createDocument("TaskViewOpenGrow");
    ASSERT_NE(doc, nullptr);
    const int buttonBoxesBefore = taskView->findChildren<QDialogButtonBox*>().size();

    auto* dialog = new CallbackTaskDialog(
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        /*withContent=*/true,
        [this](CallbackTaskDialog&) {
            const int additions = std::max(16, taskView->count() * 2 + 4);
            for (int i = 0; i < additions; ++i) {
                createDocument("TaskViewGrowOpen", true);
            }
        }
    );
    QPointer<Gui::TaskView::TaskDialog> dialogGuard(dialog);

    Gui::Control().showDialog(dialog, doc);

    ASSERT_FALSE(dialogGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(doc), dialog);
    EXPECT_EQ(taskView->findChildren<QDialogButtonBox*>().size(), buttonBoxesBefore + 1);

    Gui::Control().accept(doc);
    EXPECT_TRUE(dialogGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(doc), nullptr);
    EXPECT_EQ(taskView->findChildren<QDialogButtonBox*>().size(), buttonBoxesBefore);
}

TEST_F(TaskViewAcceptRejectTest, OpenReplacingDialogPreservesReplacement)
{
    App::Document* doc = createDocument("TaskViewOpenReplace");
    ASSERT_NE(doc, nullptr);
    const int buttonBoxesBefore = taskView->findChildren<QDialogButtonBox*>().size();

    bool initialClosed = false;
    bool initialDestroyed = false;
    QPointer<Gui::TaskView::TaskDialog> replacementGuard;
    auto* initial = new CallbackTaskDialog(
        nullptr,
        nullptr,
        &initialClosed,
        &initialDestroyed,
        /*withContent=*/true,
        [doc, &replacementGuard](CallbackTaskDialog&) {
            auto* replacement = new CallbackTaskDialog(nullptr, nullptr);
            replacementGuard = replacement;
            Gui::Control().showDialog(replacement, doc);
        }
    );
    QPointer<Gui::TaskView::TaskDialog> initialGuard(initial);

    Gui::Control().showDialog(initial, doc);

    EXPECT_TRUE(initialGuard.isNull());
    EXPECT_TRUE(initialClosed);
    EXPECT_TRUE(initialDestroyed);
    ASSERT_FALSE(replacementGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(doc), replacementGuard.data());
    EXPECT_EQ(taskView->findChildren<QDialogButtonBox*>().size(), buttonBoxesBefore + 1);

    Gui::Control().accept(doc);
    EXPECT_TRUE(replacementGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(doc), nullptr);
    EXPECT_EQ(taskView->findChildren<QDialogButtonBox*>().size(), buttonBoxesBefore);
}

TEST_F(TaskViewAcceptRejectTest, TransactionCallbacksClosingDialogReturnCleanly)
{
    App::Document* doc = createDocument("TaskViewUndoClose");
    ASSERT_NE(doc, nullptr);
    const int buttonBoxesBefore = taskView->findChildren<QDialogButtonBox*>().size();

    bool undoClosed = false;
    bool undoDestroyed = false;
    auto* undoDialog = new CallbackTaskDialog(
        nullptr,
        nullptr,
        &undoClosed,
        &undoDestroyed,
        /*withContent=*/true,
        nullptr,
        [doc](CallbackTaskDialog&) {
            Gui::Control().closeDialog(doc);
        }
    );
    QPointer<Gui::TaskView::TaskDialog> undoGuard(undoDialog);

    Gui::Control().showDialog(undoDialog, doc);
    ASSERT_EQ(Gui::Control().activeDialog(doc), undoDialog);

    App::GetApplication().signalUndoDocument(*doc);

    EXPECT_TRUE(undoGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(doc), nullptr);
    EXPECT_TRUE(undoClosed);
    EXPECT_TRUE(undoDestroyed);
    EXPECT_EQ(taskView->findChildren<QDialogButtonBox*>().size(), buttonBoxesBefore);

    bool redoClosed = false;
    bool redoDestroyed = false;
    auto* redoDialog = new CallbackTaskDialog(
        nullptr,
        nullptr,
        &redoClosed,
        &redoDestroyed,
        /*withContent=*/true,
        nullptr,
        nullptr,
        [doc](CallbackTaskDialog&) {
            Gui::Control().closeDialog(doc);
        }
    );
    QPointer<Gui::TaskView::TaskDialog> redoGuard(redoDialog);

    Gui::Control().showDialog(redoDialog, doc);
    ASSERT_EQ(Gui::Control().activeDialog(doc), redoDialog);

    App::GetApplication().signalRedoDocument(*doc);

    EXPECT_TRUE(redoGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(doc), nullptr);
    EXPECT_TRUE(redoClosed);
    EXPECT_TRUE(redoDestroyed);
    EXPECT_EQ(taskView->findChildren<QDialogButtonBox*>().size(), buttonBoxesBefore);

    auto* stayingDialog = new CallbackTaskDialog(nullptr, nullptr);
    QPointer<Gui::TaskView::TaskDialog> stayingGuard(stayingDialog);

    Gui::Control().showDialog(stayingDialog, doc);
    ASSERT_EQ(Gui::Control().activeDialog(doc), stayingDialog);

    App::GetApplication().signalUndoDocument(*doc);
    ASSERT_FALSE(stayingGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(doc), stayingDialog);
    EXPECT_TRUE(stayingDialog->property("taskview_accept_or_reject").isNull());

    App::GetApplication().signalRedoDocument(*doc);
    ASSERT_FALSE(stayingGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(doc), stayingDialog);
    EXPECT_TRUE(stayingDialog->property("taskview_accept_or_reject").isNull());

    Gui::Control().accept(doc);
    EXPECT_TRUE(stayingGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(doc), nullptr);
}

TEST_F(TaskViewAcceptRejectTest, TransactionCallbacksClosingDocumentAndReplacingDialogReturnCleanly)
{
    App::Document* doc = createDocument("TaskViewUndoCloseDoc");
    ASSERT_NE(doc, nullptr);
    const std::string docName = doc->getName();
    const int countBefore = taskView->count();

    bool closedCalled = false;
    bool destroyedEmitted = false;
    auto* dialog = new CallbackTaskDialog(
        nullptr,
        nullptr,
        &closedCalled,
        &destroyedEmitted,
        /*withContent=*/true,
        nullptr,
        [docName](CallbackTaskDialog&) {
            App::GetApplication().closeDocument(docName.c_str());
        }
    );
    QPointer<Gui::TaskView::TaskDialog> dialogGuard(dialog);

    Gui::Control().showDialog(dialog, doc);
    ASSERT_EQ(Gui::Control().activeDialog(doc), dialog);

    App::GetApplication().signalUndoDocument(*doc);

    EXPECT_EQ(App::GetApplication().getDocument(docName.c_str()), nullptr);
    EXPECT_TRUE(dialogGuard.isNull());
    EXPECT_EQ(taskView->dialog(doc), nullptr);
    EXPECT_EQ(taskView->count(), countBefore - 1);
    EXPECT_TRUE(closedCalled);
    EXPECT_TRUE(destroyedEmitted);

    App::Document* replaceDoc = createDocument("TaskViewRedoReplace");
    ASSERT_NE(replaceDoc, nullptr);
    const int buttonBoxesBefore = taskView->findChildren<QDialogButtonBox*>().size();

    bool initialClosed = false;
    bool initialDestroyed = false;
    QPointer<Gui::TaskView::TaskDialog> replacementGuard;
    auto* initial = new CallbackTaskDialog(
        nullptr,
        nullptr,
        &initialClosed,
        &initialDestroyed,
        /*withContent=*/true,
        nullptr,
        nullptr,
        [replaceDoc, &replacementGuard](CallbackTaskDialog&) {
            auto* replacement = new CallbackTaskDialog(nullptr, nullptr);
            replacementGuard = replacement;
            Gui::Control().showDialog(replacement, replaceDoc);
        }
    );
    QPointer<Gui::TaskView::TaskDialog> initialGuard(initial);

    Gui::Control().showDialog(initial, replaceDoc);
    ASSERT_EQ(Gui::Control().activeDialog(replaceDoc), initial);

    App::GetApplication().signalRedoDocument(*replaceDoc);

    EXPECT_TRUE(initialGuard.isNull());
    EXPECT_TRUE(initialClosed);
    EXPECT_TRUE(initialDestroyed);
    ASSERT_FALSE(replacementGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(replaceDoc), replacementGuard.data());
    EXPECT_EQ(taskView->findChildren<QDialogButtonBox*>().size(), buttonBoxesBefore + 1);

    Gui::Control().accept(replaceDoc);
    EXPECT_TRUE(replacementGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(replaceDoc), nullptr);
    EXPECT_EQ(taskView->findChildren<QDialogButtonBox*>().size(), buttonBoxesBefore);
}



class TaskViewReviewTest: public TaskViewAcceptRejectTest
{
protected:
    ::testing::AssertionResult runPython(const char* script)
    {
        Base::PyGILStateLocker lock;
        try {
            Base::Interpreter().runString(script);
            return ::testing::AssertionSuccess();
        }
        catch (const Base::Exception& error) {
            return ::testing::AssertionFailure() << error.what();
        }
        catch (...) {
            return ::testing::AssertionFailure() << "Unknown Python exception";
        }
    }

    App::Document* createViewDocument(const char* prefix)
    {
        App::DocumentInitFlags flags;
        flags.createView = true;
        const std::string name = App::GetApplication().getUniqueDocumentName(prefix);
        auto* doc = App::GetApplication().newDocument(name.c_str(), name.c_str(), flags);
        if (!doc) {
            return nullptr;
        }
        createdDocs.push_back(name);
        App::GetApplication().setActiveDocument(doc);
        if (auto* guiDoc = Gui::Application::Instance->getDocument(doc)) {
            Gui::Application::Instance->setActiveDocument(guiDoc);
        }
        return doc;
    }
};

TEST_F(TaskViewReviewTest, PythonOpenClosingDialogReturnsCleanly)
{
    App::Document* doc = createViewDocument("TaskViewReviewPyClose");
    ASSERT_NE(doc, nullptr);
    const int buttonBoxesBefore = taskView->findChildren<QDialogButtonBox*>().size();

    ASSERT_TRUE(runPython(R"(
import FreeCADGui as Gui
class ReviewOpenClosePanel:
    def open(self):
        Gui.Control.closeDialog()
panel = ReviewOpenClosePanel()
result = Gui.Control.showDialog(panel)
assert not Gui.Control.activeDialog()
assert result is None
class ReviewStayingPanel:
    pass
staying = Gui.Control.showDialog(ReviewStayingPanel())
assert staying is not None
assert Gui.Control.activeDialog()
assert repr(staying)
Gui.Control.closeDialog()
assert not Gui.Control.activeDialog()
)")) << "Python task panel that closes itself from open() failed";

    EXPECT_EQ(Gui::Control().activeDialog(doc), nullptr);
    EXPECT_EQ(taskView->dialog(doc), nullptr);
    EXPECT_EQ(taskView->findChildren<QDialogButtonBox*>().size(), buttonBoxesBefore);
}

TEST_F(TaskViewReviewTest, PythonOpenClosingDocumentReturnsCleanly)
{
    App::Document* doc = createViewDocument("TaskViewReviewPyCloseDoc");
    ASSERT_NE(doc, nullptr);
    const std::string docName = doc->getName();
    const std::string script =
        "import FreeCAD as App\n"
        "import FreeCADGui as Gui\n"
        "class ReviewOpenCloseDocPanel:\n"
        "    def open(self):\n"
        "        App.closeDocument(App.ActiveDocument.Name)\n"
        "panel = ReviewOpenCloseDocPanel()\n"
        "result = Gui.Control.showDialog(panel)\n"
        "assert result is None\n"
        "assert '" + docName + "' not in App.listDocuments()\n";

    ASSERT_TRUE(runPython(script.c_str()))
        << "Python task panel that closes its document from open() failed";

    EXPECT_EQ(App::GetApplication().getDocument(docName.c_str()), nullptr);
    EXPECT_EQ(taskView->dialog(doc), nullptr);
}

TEST_F(TaskViewReviewTest, OpenAcceptingDialogReturnsCleanly)
{
    App::Document* doc = createDocument("TaskViewReviewOpenAccept");
    ASSERT_NE(doc, nullptr);
    const int buttonBoxesBefore = taskView->findChildren<QDialogButtonBox*>().size();

    bool closedCalled = false;
    bool destroyedEmitted = false;
    auto* dialog = new CallbackTaskDialog(
        nullptr,
        nullptr,
        &closedCalled,
        &destroyedEmitted,
        /*withContent=*/true,
        [doc](CallbackTaskDialog&) {
            Gui::Control().accept(doc);
        }
    );
    QPointer<Gui::TaskView::TaskDialog> dialogGuard(dialog);

    Gui::Control().showDialog(dialog, doc);

    EXPECT_TRUE(dialogGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(doc), nullptr);
    EXPECT_EQ(taskView->dialog(doc), nullptr);
    EXPECT_TRUE(closedCalled);
    EXPECT_TRUE(destroyedEmitted);
    EXPECT_EQ(taskView->findChildren<QDialogButtonBox*>().size(), buttonBoxesBefore);
}

TEST_F(TaskViewReviewTest, TransactionUndoAcceptingDialogReturnsCleanly)
{
    App::Document* doc = createDocument("TaskViewReviewUndoAccept");
    ASSERT_NE(doc, nullptr);
    const int buttonBoxesBefore = taskView->findChildren<QDialogButtonBox*>().size();

    bool closedCalled = false;
    bool destroyedEmitted = false;
    auto* dialog = new CallbackTaskDialog(
        nullptr,
        nullptr,
        &closedCalled,
        &destroyedEmitted,
        /*withContent=*/true,
        nullptr,
        [doc](CallbackTaskDialog&) {
            Gui::Control().accept(doc);
        }
    );
    QPointer<Gui::TaskView::TaskDialog> dialogGuard(dialog);

    Gui::Control().showDialog(dialog, doc);
    ASSERT_EQ(Gui::Control().activeDialog(doc), dialog);

    App::GetApplication().signalUndoDocument(*doc);

    EXPECT_TRUE(dialogGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(doc), nullptr);
    EXPECT_EQ(taskView->dialog(doc), nullptr);
    EXPECT_TRUE(closedCalled);
    EXPECT_TRUE(destroyedEmitted);
    EXPECT_EQ(taskView->findChildren<QDialogButtonBox*>().size(), buttonBoxesBefore);
}

TEST_F(TaskViewReviewTest, RealUndoClosesDialogFromOnUndoAndOnRedo)
{
    App::Document* doc = createDocument("TaskViewReviewRealUndo");
    ASSERT_NE(doc, nullptr);
    ASSERT_NE(doc->openTransaction("Review"), 0);
    auto* object = doc->addObject("App::FeatureTest", "Object");
    ASSERT_NE(object, nullptr);
    doc->commitTransaction();
    ASSERT_EQ(doc->getAvailableUndos(), 1);

    const int buttonBoxesBefore = taskView->findChildren<QDialogButtonBox*>().size();
    bool undoClosed = false;
    bool undoDestroyed = false;
    auto* undoDialog = new CallbackTaskDialog(
        nullptr,
        nullptr,
        &undoClosed,
        &undoDestroyed,
        /*withContent=*/true,
        nullptr,
        [doc](CallbackTaskDialog&) {
            Gui::Control().closeDialog(doc);
        }
    );
    QPointer<Gui::TaskView::TaskDialog> undoGuard(undoDialog);
    Gui::Control().showDialog(undoDialog, doc);
    ASSERT_EQ(Gui::Control().activeDialog(doc), undoDialog);

    ASSERT_TRUE(doc->undo());
    EXPECT_TRUE(undoGuard.isNull());
    EXPECT_TRUE(undoClosed);
    EXPECT_TRUE(undoDestroyed);
    EXPECT_EQ(Gui::Control().activeDialog(doc), nullptr);

    bool redoClosed = false;
    bool redoDestroyed = false;
    auto* redoDialog = new CallbackTaskDialog(
        nullptr,
        nullptr,
        &redoClosed,
        &redoDestroyed,
        /*withContent=*/true,
        nullptr,
        nullptr,
        [doc](CallbackTaskDialog&) {
            Gui::Control().closeDialog(doc);
        }
    );
    QPointer<Gui::TaskView::TaskDialog> redoGuard(redoDialog);
    Gui::Control().showDialog(redoDialog, doc);
    ASSERT_EQ(Gui::Control().activeDialog(doc), redoDialog);

    ASSERT_TRUE(doc->redo());
    EXPECT_TRUE(redoGuard.isNull());
    EXPECT_TRUE(redoClosed);
    EXPECT_TRUE(redoDestroyed);
    EXPECT_EQ(Gui::Control().activeDialog(doc), nullptr);
    EXPECT_EQ(taskView->findChildren<QDialogButtonBox*>().size(), buttonBoxesBefore);
}


TEST_F(TaskViewReviewTest, AutoCloseTransactionCallbacksHandleGoneReplacedAndDeferredDialog)
{
    App::Document* doc = createDocument("TaskViewReviewAutoClose");
    ASSERT_NE(doc, nullptr);
    const int buttonBoxesBefore = taskView->findChildren<QDialogButtonBox*>().size();

    // The callback closes the dialog through closeDialog(); deletion must wait until it returns.
    bool deferredAlive = false;
    bool closeClosed = false;
    bool closeDestroyed = false;
    auto* closeDialog = new ReviewTaskDialog(
        nullptr,
        nullptr,
        &closeClosed,
        &closeDestroyed,
        /*withContent=*/true
    );
    closeDialog->setAutoCloseOnTransactionChange(true);
    QPointer<Gui::TaskView::TaskDialog> closeGuard(closeDialog);
    closeDialog->onAutoCloseTransaction = [doc, &closeGuard, &deferredAlive](ReviewTaskDialog&) {
        Gui::Control().closeDialog(doc);
        deferredAlive = !closeGuard.isNull();
    };

    Gui::Control().showDialog(closeDialog, doc);
    ASSERT_EQ(Gui::Control().activeDialog(doc), closeDialog);
    App::GetApplication().signalUndoDocument(*doc);

    EXPECT_TRUE(deferredAlive);
    EXPECT_TRUE(closeGuard.isNull());
    EXPECT_TRUE(closeClosed);
    EXPECT_TRUE(closeDestroyed);
    EXPECT_EQ(Gui::Control().activeDialog(doc), nullptr);
    EXPECT_EQ(taskView->dialog(doc), nullptr);
    EXPECT_EQ(taskView->findChildren<QDialogButtonBox*>().size(), buttonBoxesBefore);

    // The callback replaces the dialog; the replacement must remain active.
    bool replacedClosed = false;
    bool replacedDestroyed = false;
    QPointer<Gui::TaskView::TaskDialog> replacementGuard;
    auto* replacedDialog = new ReviewTaskDialog(
        nullptr,
        nullptr,
        &replacedClosed,
        &replacedDestroyed,
        /*withContent=*/true
    );
    replacedDialog->setAutoCloseOnTransactionChange(true);
    QPointer<Gui::TaskView::TaskDialog> replacedGuard(replacedDialog);
    replacedDialog->onAutoCloseTransaction = [doc, &replacementGuard](ReviewTaskDialog&) {
        auto* replacement = new CallbackTaskDialog(nullptr, nullptr);
        replacementGuard = replacement;
        Gui::Control().showDialog(replacement, doc);
    };

    Gui::Control().showDialog(replacedDialog, doc);
    ASSERT_EQ(Gui::Control().activeDialog(doc), replacedDialog);
    App::GetApplication().signalRedoDocument(*doc);

    EXPECT_TRUE(replacedGuard.isNull());
    EXPECT_TRUE(replacedClosed);
    EXPECT_TRUE(replacedDestroyed);
    ASSERT_FALSE(replacementGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(doc), replacementGuard.data());
    EXPECT_EQ(taskView->findChildren<QDialogButtonBox*>().size(), buttonBoxesBefore + 1);

    Gui::Control().accept(doc);
    EXPECT_TRUE(replacementGuard.isNull());
    EXPECT_EQ(Gui::Control().activeDialog(doc), nullptr);
    EXPECT_EQ(taskView->findChildren<QDialogButtonBox*>().size(), buttonBoxesBefore);

    // The callback accepts the dialog itself; the entry stays without a dialog.
    bool acceptedClosed = false;
    bool acceptedDestroyed = false;
    auto* acceptedDialog = new ReviewTaskDialog(
        nullptr,
        nullptr,
        &acceptedClosed,
        &acceptedDestroyed,
        /*withContent=*/true
    );
    acceptedDialog->setAutoCloseOnTransactionChange(true);
    QPointer<Gui::TaskView::TaskDialog> acceptedGuard(acceptedDialog);
    acceptedDialog->onAutoCloseTransaction = [doc](ReviewTaskDialog&) {
        Gui::Control().accept(doc);
    };

    Gui::Control().showDialog(acceptedDialog, doc);
    ASSERT_EQ(Gui::Control().activeDialog(doc), acceptedDialog);
    App::GetApplication().signalUndoDocument(*doc);

    EXPECT_TRUE(acceptedGuard.isNull());
    EXPECT_TRUE(acceptedClosed);
    EXPECT_TRUE(acceptedDestroyed);
    EXPECT_EQ(Gui::Control().activeDialog(doc), nullptr);
    EXPECT_EQ(taskView->findChildren<QDialogButtonBox*>().size(), buttonBoxesBefore);

    // The callback closes the document; the entry disappears.
    App::Document* docToClose = createDocument("TaskViewReviewAutoCloseDoc");
    ASSERT_NE(docToClose, nullptr);
    const std::string docToCloseName = docToClose->getName();
    bool docClosedCalled = false;
    bool docDestroyed = false;
    auto* docDialog = new ReviewTaskDialog(
        nullptr,
        nullptr,
        &docClosedCalled,
        &docDestroyed,
        /*withContent=*/true
    );
    docDialog->setAutoCloseOnTransactionChange(true);
    QPointer<Gui::TaskView::TaskDialog> docGuard(docDialog);
    docDialog->onAutoCloseTransaction = [docToCloseName](ReviewTaskDialog&) {
        App::GetApplication().closeDocument(docToCloseName.c_str());
    };

    Gui::Control().showDialog(docDialog, docToClose);
    ASSERT_EQ(Gui::Control().activeDialog(docToClose), docDialog);
    App::GetApplication().signalRedoDocument(*docToClose);

    EXPECT_EQ(App::GetApplication().getDocument(docToCloseName.c_str()), nullptr);
    EXPECT_TRUE(docGuard.isNull());
    EXPECT_TRUE(docClosedCalled);
    EXPECT_TRUE(docDestroyed);
    EXPECT_EQ(taskView->dialog(docToClose), nullptr);
    EXPECT_EQ(taskView->findChildren<QDialogButtonBox*>().size(), buttonBoxesBefore);
}

TEST_F(TaskViewReviewTest, DeactivateCallbackChangingTaskEntriesActivatesRefetchedTarget)
{
    App::Document* docA = createDocument("TaskViewReviewDeactivateA", true);
    ASSERT_NE(docA, nullptr);
    App::Document* docB = createDocument("TaskViewReviewDeactivateB", false);
    ASSERT_NE(docB, nullptr);
    App::Document* docC = createDocument("TaskViewReviewDeactivateC", false);
    ASSERT_NE(docC, nullptr);
    auto& app = App::GetApplication();
    app.setActiveDocument(docB);
    app.setActiveDocument(docC);
    const std::string docAName = docA->getName();

    int bActivations = 0;
    auto* dialogB = new ReviewTaskDialog(nullptr, nullptr);
    QPointer<Gui::TaskView::TaskDialog> guardB(dialogB);
    dialogB->onActivate = [&bActivations](ReviewTaskDialog&) { ++bActivations; };
    Gui::Control().showDialog(dialogB, docB);
    ASSERT_EQ(Gui::Control().activeDialog(docB), dialogB);

    int cActivations = 0;
    auto* dialogC = new ReviewTaskDialog(nullptr, nullptr);
    QPointer<Gui::TaskView::TaskDialog> guardC(dialogC);
    dialogC->onActivate = [&cActivations](ReviewTaskDialog&) { ++cActivations; };
    Gui::Control().showDialog(dialogC, docC);
    ASSERT_EQ(Gui::Control().activeDialog(docC), dialogC);

    bool deactivateCalled = false;
    auto* dialogA = new ReviewTaskDialog(nullptr, nullptr);
    QPointer<Gui::TaskView::TaskDialog> guardA(dialogA);
    dialogA->onDeactivate = [&, docAName](ReviewTaskDialog&) {
        deactivateCalled = true;
        app.closeDocument(docAName.c_str());
    };
    Gui::Control().showDialog(dialogA, docA);
    ASSERT_EQ(Gui::Control().activeDialog(docA), dialogA);
    const int bBefore = bActivations;
    const int cBefore = cActivations;

    app.setActiveDocument(docB);

    EXPECT_TRUE(deactivateCalled);
    EXPECT_TRUE(guardA.isNull());
    EXPECT_EQ(App::GetApplication().getDocument(docAName.c_str()), nullptr);
    EXPECT_EQ(bActivations, bBefore + 1);
    EXPECT_EQ(cActivations, cBefore);
    EXPECT_EQ(taskView->dialog(docB), dialogB);
    EXPECT_EQ(taskView->dialog(docC), dialogC);

    // Also cover a deactivate callback that closes the target document itself.
    const std::string docBName = docB->getName();
    const std::string docCName = docC->getName();
    Gui::Control().closeDialog(docB);
    Gui::Control().closeDialog(docC);
    app.closeDocument(docBName.c_str());
    app.closeDocument(docCName.c_str());

    App::Document* docD = createDocument("TaskViewReviewDeactivateD", true);
    ASSERT_NE(docD, nullptr);
    App::Document* docE = createDocument("TaskViewReviewDeactivateE", false);
    ASSERT_NE(docE, nullptr);
    const std::string docEName = docE->getName();
    bool deactivateDCalled = false;
    auto* dialogD = new ReviewTaskDialog(nullptr, nullptr);
    QPointer<Gui::TaskView::TaskDialog> guardD(dialogD);
    dialogD->onDeactivate = [&, docEName](ReviewTaskDialog&) {
        deactivateDCalled = true;
        app.closeDocument(docEName.c_str());
    };
    Gui::Control().showDialog(dialogD, docD);
    ASSERT_EQ(Gui::Control().activeDialog(docD), dialogD);

    auto* dialogE = new ReviewTaskDialog(nullptr, nullptr);
    QPointer<Gui::TaskView::TaskDialog> guardE(dialogE);
    Gui::Control().showDialog(dialogE, docE);

    EXPECT_TRUE(deactivateDCalled);
    EXPECT_FALSE(guardD.isNull());
    EXPECT_TRUE(guardE.isNull());
    EXPECT_EQ(App::GetApplication().getDocument(docEName.c_str()), nullptr);
    EXPECT_EQ(taskView->dialog(docE), nullptr);
    EXPECT_EQ(taskView->dialog(docD), dialogD);
}

}  // namespace
