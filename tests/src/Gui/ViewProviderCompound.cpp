// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/Link.h>
#include <Base/Interpreter.h>
#include <Gui/Application.h>
#include <Gui/Document.h>
#include <Gui/ViewProvider.h>
#include <Mod/Part/App/FeatureCompound.h>

#include "CollaborationGuiTestHelpers.h"
#include "QtApplicationEnvironment.h"

namespace
{

class ViewProviderCompoundTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        Gui::Test::ensureGuiApplication();
        Base::Interpreter().runString("import Part; import PartGui");
    }

    void SetUp() override
    {
        App::DocumentInitFlags flags;
        flags.createView = false;
        document = App::GetApplication().newDocument("CompoundDrag", "Compound drag", flags);
        ASSERT_NE(document, nullptr);
        auto* guiDocument = Gui::Application::Instance->getDocument(document);
        ASSERT_NE(guiDocument, nullptr);

        box = document->addObject("Part::Box", "Box");
        link = freecad_cast<App::Link*>(document->addObject("App::Link", "Link"));
        compound = freecad_cast<Part::Compound*>(document->addObject("Part::Compound", "Compound"));
        ASSERT_NE(box, nullptr);
        ASSERT_NE(link, nullptr);
        ASSERT_NE(compound, nullptr);
        provider = guiDocument->getViewProvider(compound);
        ASSERT_NE(provider, nullptr);

        link->LinkedObject.setValue(box);
        compound->Links.setValues({link});
        Gui::Test::recomputeWithoutBlockingGui(*document);
        ASSERT_FALSE(compound->Shape.getValue().IsNull());
    }

    void TearDown() override
    {
        if (document) {
            App::GetApplication().closeDocument(document->getName());
        }
    }

    App::Document* document {};
    App::DocumentObject* box {};
    App::Link* link {};
    Part::Compound* compound {};
    Gui::ViewProvider* provider {};
};

TEST_F(ViewProviderCompoundTest, DragLink)
{
    ASSERT_TRUE(provider->canDragObject(link));
    provider->dragObject(link);
    EXPECT_TRUE(compound->Links.getValues().empty());
}

TEST_F(ViewProviderCompoundTest, DragBrokenLink)
{
    link->LinkedObject.setValue(nullptr);
    ASSERT_TRUE(provider->canDragObject(link));
    provider->dragObject(link);
    EXPECT_TRUE(compound->Links.getValues().empty());
}

TEST_F(ViewProviderCompoundTest, RejectNonMember)
{
    EXPECT_FALSE(provider->canDragObject(box));
}

TEST_F(ViewProviderCompoundTest, DragRepeatedLinkFromPython)
{
    Base::Interpreter().runString(
        "import FreeCAD as App\n"
        "doc = App.getDocument('CompoundDrag')\n"
        "doc.Compound.Links = [doc.Link, doc.Box, doc.Link]\n"
    );
    Gui::Test::recomputeWithoutBlockingGui(*document);
    Base::Interpreter().runString(
        "vp = doc.Compound.ViewObject\n"
        "if vp.canDragObject(doc.Link):\n"
        "    vp.dragObject(doc.Link)\n"
    );
    EXPECT_EQ(compound->Links.getValues(), std::vector<App::DocumentObject*>{box});
}

}  // namespace
