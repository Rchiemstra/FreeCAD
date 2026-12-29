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
#include <Gui/Control.h>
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

    CallbackTaskDialog(
        Callback onAccept,
        Callback onReject,
        bool* closedFlag = nullptr,
        bool* destroyedSignalFlag = nullptr,
        bool withContent = true
    )
        : acceptCallback(std::move(onAccept))
        , rejectCallback(std::move(onReject))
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

    void closed() override
    {
        if (closedCalled) {
            *closedCalled = true;
        }
    }

private:
    Callback acceptCallback;
    Callback rejectCallback;
    bool* closedCalled {nullptr};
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

}  // namespace
