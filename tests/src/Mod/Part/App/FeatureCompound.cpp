// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentObserver.h>
#include <App/DocumentWouldBlock.h>
#include <App/PropertyLinks.h>
#include <Base/Tools.h>
#include "Mod/Part/App/FeatureCompound.h"
#include <src/App/InitApplication.h>

#include "PartTestHelpers.h"

#include <chrono>
#include <future>

class FeatureCompoundTest: public ::testing::Test, public PartTestHelpers::PartTestHelperClass
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }


    void SetUp() override
    {
        createTestDoc();
        _compound = _doc->addObject<Part::Compound>();
    }

    void TearDown() override
    {}

    Part::Compound* _compound = nullptr;  // NOLINT Can't be private in a test framework
};

TEST_F(FeatureCompoundTest, testIntersecting)
{
    // Arrange
    _compound->Links.setValues({_boxes[0], _boxes[1]});
    // Act
    _compound->execute();
    Part::TopoShape ts = _compound->Shape.getValue();
    double volume = PartTestHelpers::getVolume(ts.getShape());
    Base::BoundBox3d bb = ts.getBoundBox();
    // Assert
    EXPECT_DOUBLE_EQ(volume, 12.0);
    EXPECT_TRUE(PartTestHelpers::boxesMatch(bb, Base::BoundBox3d(0.0, 0.0, 0.0, 1.0, 3.0, 3.0)));
    EXPECT_EQ(ts.countSubShapes(TopAbs_SHAPE), 2);
}

TEST_F(FeatureCompoundTest, testNonIntersecting)
{
    // Arrange
    _compound->Links.setValues({_boxes[0], _boxes[2]});
    // Act
    _compound->execute();
    Part::TopoShape ts = _compound->Shape.getValue();
    double volume = PartTestHelpers::getVolume(ts.getShape());
    Base::BoundBox3d bb = ts.getBoundBox();
    // Assert
    EXPECT_DOUBLE_EQ(volume, 12.0);
    EXPECT_TRUE(PartTestHelpers::boxesMatch(bb, Base::BoundBox3d(0.0, 0.0, 0.0, 1.0, 5.0, 3.0)));
    EXPECT_EQ(ts.countSubShapes(TopAbs_SHAPE), 2);
}

TEST_F(FeatureCompoundTest, xlinkFromOpenDocumentKeepsMappedNameWhenTargetReopens)
{
    // Arrange
    auto& app = App::GetApplication();
    auto compound = _doc->addObject<Part::Compound2>();
    compound->Links.setValues({_boxes[0]});
    _doc->recompute();
    _doc->saveAs(App::Application::getTempFileName().c_str());
    const std::string targetPath = _doc->getFileName();
    auto source = app.newDocument(app.getUniqueDocumentName("Source").c_str());
    source->saveAs(App::Application::getTempFileName().c_str());
    auto link = static_cast<App::PropertyXLinkSub*>(
        source->addObject<Part::Feature>()->addDynamicProperty("App::PropertyXLinkSub", "Ref")
    );
    link->setValue(compound, "Face6");
    app.closeDocument(_docName.c_str());

    // Act
    app.openDocument(targetPath.c_str());

    // Assert
    EXPECT_FALSE(link->getShadowSubs().front().newName.empty());
}

TEST_F(FeatureCompoundTest, xlinkKeepsMappedNameWhenOpenedWithTarget)
{
    // Arrange
    auto& app = App::GetApplication();
    auto compound = _doc->addObject<Part::Compound2>();
    compound->Links.setValues({_boxes[0]});
    _doc->recompute();
    _doc->saveAs(App::Application::getTempFileName().c_str());
    const std::string sourceName = app.getUniqueDocumentName("Source");
    auto source = app.newDocument(sourceName.c_str());
    source->saveAs(App::Application::getTempFileName().c_str());
    auto holder = source->addObject<Part::Feature>();
    auto link = static_cast<App::PropertyXLinkSub*>(
        holder->addDynamicProperty("App::PropertyXLinkSub", "Ref")
    );
    link->setValue(compound, "Face6");
    source->saveAs(App::Application::getTempFileName().c_str());
    const std::string sourcePath = source->getFileName();
    const std::string holderName = holder->getNameInDocument();
    app.closeDocument(sourceName.c_str());
    app.closeDocument(_docName.c_str());

    // Act
    auto reopened = app.openDocument(sourcePath.c_str());

    // Assert
    auto reopenedLink = static_cast<App::PropertyXLinkSub*>(
        reopened->getObject(holderName.c_str())->getPropertyByName("Ref")
    );
    EXPECT_FALSE(reopenedLink->getShadowSubs().front().newName.empty());
}

TEST_F(FeatureCompoundTest, shapeChangeWithBusyExternalReferenceCanBeRetried)
{
    using namespace std::chrono_literals;
    auto& app = App::GetApplication();
    auto* target = _doc->addObject<Part::Feature>();
    _doc->recompute();
    const auto first = _boxes[0]->Shape.getShape();
    const auto second = _boxes[1]->Shape.getShape();
    const auto before = Part::TopoShape().makeElementCompound({first, second});
    const auto after = Part::TopoShape().makeElementCompound({second, first});
    target->Shape.setValue(before);
    ASSERT_TRUE(_doc->saveAs(App::Application::getTempFileName().c_str()));

    const auto name = app.getUniqueDocumentName("BusyReference");
    auto* dependent = app.newDocument(name.c_str());
    const std::string dependentName = dependent->getName();
    Base::ScopeGuard close([&] { app.closeDocument(dependentName.c_str()); });
    ASSERT_TRUE(dependent->saveAs(App::Application::getTempFileName().c_str()));
    auto* holder = dependent->addObject<Part::Feature>();
    auto* link = static_cast<App::PropertyXLinkSub*>(
        holder->addDynamicProperty("App::PropertyXLinkSub", "ExternalFace")
    );
    ASSERT_NE(link, nullptr);
    link->setValue(target, "Face1");
    const auto originalFace = target->Shape.getShape().getSubTopoShape("Face1").getShape();
    ASSERT_FALSE(originalFace.IsNull());
    ASSERT_TRUE(after.getSubTopoShape("Face7").getShape().IsSame(originalFace));

    auto withBusyDependent = [&](const auto& operation) {
        std::promise<void> entered;
        auto started = entered.get_future();
        std::promise<void> release;
        auto released = release.get_future();
        auto busy = dependent->executionLane()->postToOwner([&] {
            entered.set_value();
            EXPECT_EQ(released.wait_for(5s), std::future_status::ready);
        });
        Base::ScopeGuard join([&] {
            release.set_value();
            busy.wait();
        });
        ASSERT_EQ(started.wait_for(5s), std::future_status::ready);
        operation();
    };
    withBusyDependent([&] {
        EXPECT_THROW(target->Shape.setValue(after), App::DocumentWouldBlock);
        EXPECT_TRUE(target->Shape.getShape().getShape().IsSame(before.getShape()));
    });

    ASSERT_NO_THROW(target->Shape.setValue(after));
    const auto names = link->getSubValues(false);
    ASSERT_EQ(names.size(), 1U);
    EXPECT_TRUE(
        target->Shape.getShape().getSubTopoShape(names.front().c_str()).getShape().IsSame(originalFace)
    );

    // Simulate the restore scan with a registration whose shadow still names
    // the face in the previous shape order.
    link->unregisterElementReference();
    target->Shape.setValue(before);
    auto sub = names.front();
    auto shadow = link->getShadowSubs().front();
    link->_registerElementReference(target, sub, shadow);
    auto refreshed = std::make_shared<std::promise<void>>();
    auto completed = refreshed->get_future();
    fastsignals::scoped_connection changed = holder->signalChanged.connect(
        [link, refreshed](const App::DocumentObject&, const App::Property& property) {
            if (&property == link) {
                refreshed->set_value();
            }
        }
    );
    withBusyDependent([&] {
        App::PropertyLinkBase::updateAllElementReferences({App::DocumentT(_doc)});
        EXPECT_EQ(completed.wait_for(0s), std::future_status::timeout);
    });
    ASSERT_EQ(completed.wait_for(5s), std::future_status::ready);
    const auto restoredNames = dependent->executionLane()->dispatchToOwner([&] {
        return link->getSubValues(false);
    });
    ASSERT_EQ(restoredNames.size(), 1U);
    EXPECT_TRUE(
        target->Shape.getShape().getSubTopoShape(restoredNames.front().c_str()).getShape().IsSame(originalFace)
    );
}
