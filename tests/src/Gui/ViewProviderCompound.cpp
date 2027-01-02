// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QDropEvent>
#include <QMimeData>
#include <QTreeWidgetItemIterator>

#include <App/Application.h>
#include <App/Document.h>
#include <App/Link.h>
#include <App/PropertyLinks.h>
#include <Base/Interpreter.h>
#include <Gui/Application.h>
#include <Gui/Document.h>
#include <Gui/Tree.h>
#include <Gui/TreeParams.h>
#include <Gui/ViewProvider.h>
#include <Gui/ViewProviderDocumentObject.h>
#include <Mod/Part/App/FeatureCompound.h>

#include <memory>

#include "CollaborationGuiTestHelpers.h"
#include "QtApplicationEnvironment.h"

namespace
{

class CompoundTreeWidget final: public Gui::TreeWidget
{
public:
    using Gui::TreeWidget::TreeWidget;

    void dropOn(QDropEvent* event)
    {
        dropEvent(event);
    }
};

void expectDragRemovesAllEntries(
    Gui::ViewProvider* view,
    App::PropertyLinkList* links,
    App::DocumentObject* target,
    App::DocumentObject* kept,
    App::DocumentObject* nonMember
)
{
    links->setValues({target, kept, target});
    ASSERT_TRUE(view->canDragObject(target));
    view->dragObject(nonMember);
    EXPECT_EQ(links->getValues(), (std::vector<App::DocumentObject*>{target, kept, target}));
    view->dragObject(target);
    EXPECT_EQ(links->getValues(), std::vector<App::DocumentObject*>{kept});
}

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
        tree = std::make_unique<CompoundTreeWidget>("CompoundDragTree");
        App::DocumentInitFlags flags;
        flags.createView = false;
        document = App::GetApplication().newDocument("CompoundDrag", "Compound drag", flags);
        ASSERT_NE(document, nullptr);
        guiDocument = Gui::Application::Instance->getDocument(document);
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
        tree.reset();
        if (document) {
            App::GetApplication().closeDocument(document->getName());
        }
    }

    App::Document* document {};
    Gui::Document* guiDocument {};
    App::DocumentObject* box {};
    App::Link* link {};
    Part::Compound* compound {};
    Gui::ViewProvider* provider {};
    std::unique_ptr<CompoundTreeWidget> tree;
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

TEST_F(ViewProviderCompoundTest, DragAppPart)
{
    auto* part = document->addObject("App::Part", "Part");
    ASSERT_NE(part, nullptr);
    compound->Links.setValues({part});
    Gui::Test::recomputeWithoutBlockingGui(*document);
    ASSERT_TRUE(provider->canDragObject(part));
    provider->dragObject(part);
    EXPECT_TRUE(compound->Links.getValues().empty());
}

TEST_F(ViewProviderCompoundTest, DragLinkOutThroughTree)
{
    Gui::TreeWidget::updateStatus(false);
    tree->resize(640, 480);
    tree->show();
    tree->expandAll();
    tree->doItemsLayout();

    auto* docItem = tree->getDocumentItem(guiDocument);
    ASSERT_NE(docItem, nullptr);
    Gui::DocumentObjectItem* linkItem = nullptr;
    for (QTreeWidgetItemIterator it(tree.get()); *it; ++it) {
        if ((*it)->type() != Gui::TreeWidget::ObjectType) {
            continue;
        }
        auto* item = static_cast<Gui::DocumentObjectItem*>(*it);
        if (item->object() && item->object()->getObject() == link) {
            linkItem = item;
            break;
        }
    }
    ASSERT_NE(linkItem, nullptr);
    ASSERT_EQ(linkItem->getParentItem()->object()->getObject(), compound);

    tree->clearSelection();
    linkItem->setSelected(true);
    tree->scrollToItem(docItem);
    tree->doItemsLayout();
    const QPoint dropPos = tree->visualItemRect(docItem).center();
    QMimeData mimeData;
    QDropEvent event(QPointF(dropPos), Qt::MoveAction, &mimeData, Qt::LeftButton, Qt::NoModifier);
    const bool recomputeOnDrop = Gui::TreeParams::getRecomputeOnDrop();
    Gui::TreeParams::setRecomputeOnDrop(false);
    tree->dropOn(&event);
    Gui::TreeParams::setRecomputeOnDrop(recomputeOnDrop);

    EXPECT_TRUE(compound->Links.getValues().empty());
    EXPECT_EQ(document->getObject("Link"), link);
}

TEST_F(ViewProviderCompoundTest, DragRepeatedLinkOutOfMultiFuse)
{
    auto* fuse = document->addObject("Part::MultiFuse", "Fuse");
    ASSERT_NE(fuse, nullptr);
    auto* links = dynamic_cast<App::PropertyLinkList*>(fuse->getPropertyByName("Shapes"));
    ASSERT_NE(links, nullptr);
    auto* view = guiDocument->getViewProvider(fuse);
    ASSERT_NE(view, nullptr);
    expectDragRemovesAllEntries(view, links, link, box, compound);
}

TEST_F(ViewProviderCompoundTest, DragRepeatedLinkOutOfMultiCommon)
{
    auto* common = document->addObject("Part::MultiCommon", "Common");
    ASSERT_NE(common, nullptr);
    auto* links = dynamic_cast<App::PropertyLinkList*>(common->getPropertyByName("Shapes"));
    ASSERT_NE(links, nullptr);
    auto* view = guiDocument->getViewProvider(common);
    ASSERT_NE(view, nullptr);
    expectDragRemovesAllEntries(view, links, link, box, compound);
}

TEST_F(ViewProviderCompoundTest, DragRepeatedLinkOutOfFace)
{
    auto* face = document->addObject("Part::Face", "Face");
    ASSERT_NE(face, nullptr);
    auto* links = dynamic_cast<App::PropertyLinkList*>(face->getPropertyByName("Sources"));
    ASSERT_NE(links, nullptr);
    auto* view = guiDocument->getViewProvider(face);
    ASSERT_NE(view, nullptr);
    expectDragRemovesAllEntries(view, links, link, box, compound);
}

}  // namespace
