// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QTemporaryDir>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentObject.h>
#include <Base/Interpreter.h>
#include <Gui/Application.h>
#include <Gui/Document.h>
#include <Gui/ViewProviderDocumentObject.h>
#include "QtApplicationEnvironment.h"

#include <string>

namespace
{
class ViewProviderPythonRestoreTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        Gui::Test::ensureGuiApplication();
    }

    void TearDown() override
    {
        if (!documentName.empty() && App::GetApplication().getDocument(documentName.c_str())) {
            App::GetApplication().closeDocument(documentName.c_str());
        }
    }

    std::string documentName;
};

TEST_F(ViewProviderPythonRestoreTest, NoneProxyPreservesVisibilityAcrossSaveAndReopen)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = (directory.path() + QStringLiteral("/visibility.FCStd")).toUtf8();
    App::DocumentInitFlags flags;
    flags.createView = false;
    auto& application = App::GetApplication();
    documentName = application.getUniqueDocumentName("PythonVisibility");
    auto* document = application.newDocument(documentName.c_str(), "testUser", flags);
    ASSERT_NE(document, nullptr);
    auto* gui = Gui::Application::Instance->getDocument(document);
    ASSERT_NE(gui, nullptr);
    auto* hidden
        = document->addObject("App::FeaturePython", "Hidden", true, "Gui::ViewProviderFeaturePython");
    auto* visible
        = document->addObject("App::FeaturePython", "Visible", true, "Gui::ViewProviderFeaturePython");
    ASSERT_NE(hidden, nullptr);
    ASSERT_NE(visible, nullptr);
    auto* hiddenView = dynamic_cast<Gui::ViewProviderDocumentObject*>(gui->getViewProvider(hidden));
    auto* visibleView = dynamic_cast<Gui::ViewProviderDocumentObject*>(gui->getViewProvider(visible));
    ASSERT_NE(hiddenView, nullptr);
    ASSERT_NE(visibleView, nullptr);
    {
        Base::PyGILStateLocker lock;
        Base::Interpreter().runString(("import FreeCAD\n"
                                       "d = FreeCAD.getDocument('"
                                       + documentName
                                       + "')\n"
                                         "d.Hidden.ViewObject.Proxy = None\n"
                                         "d.Visible.ViewObject.Proxy = None\n"
                                         "assert d.Hidden.ViewObject.Proxy is None\n"
                                         "assert d.Visible.ViewObject.Proxy is None\n"
                                         "del d\n")
                                          .c_str());
    }
    hiddenView->hide();
    visibleView->show();
    ASSERT_FALSE(hiddenView->Visibility.getValue());
    ASSERT_TRUE(visibleView->Visibility.getValue());
    ASSERT_TRUE(document->saveAs(path.constData()));
    ASSERT_TRUE(application.closeDocument(documentName.c_str()));
    documentName.clear();

    // A second round trip also checks that the restored state is saved again.
    for (int round = 0; round < 2; ++round) {
        document = application.openDocument(path.constData(), flags);
        ASSERT_NE(document, nullptr);
        documentName = document->getName();
        gui = Gui::Application::Instance->getDocument(document);
        ASSERT_NE(gui, nullptr);
        hidden = document->getObject("Hidden");
        visible = document->getObject("Visible");
        ASSERT_NE(hidden, nullptr);
        ASSERT_NE(visible, nullptr);
        hiddenView = dynamic_cast<Gui::ViewProviderDocumentObject*>(gui->getViewProvider(hidden));
        visibleView = dynamic_cast<Gui::ViewProviderDocumentObject*>(gui->getViewProvider(visible));
        ASSERT_NE(hiddenView, nullptr);
        ASSERT_NE(visibleView, nullptr);
        EXPECT_FALSE(hiddenView->Visibility.getValue());
        EXPECT_TRUE(visibleView->Visibility.getValue());
        if (round == 0) {
            ASSERT_TRUE(document->save());
        }
        ASSERT_TRUE(application.closeDocument(documentName.c_str()));
        documentName.clear();
    }
}
}  // namespace
