// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentCommandHandle.h>
#include <App/DocumentObjectGroup.h>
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
#include <utility>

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
    const auto oldPlacement = target->Placement.getValue();
    const auto oldTransform = target->Shape.getTransform();
    auto placement = oldPlacement;
    placement.setPosition(oldPlacement.getPosition() + Base::Vector3d(3, 5, 7));
    withBusyDependent([&] {
        EXPECT_THROW(target->Shape.setValue(after), App::DocumentWouldBlock);
        EXPECT_TRUE(target->Shape.getShape().getShape().IsSame(before.getShape()));
        EXPECT_THROW(target->Placement.setValue(placement), App::DocumentWouldBlock);
        EXPECT_TRUE(target->Placement.getValue().isSame(oldPlacement));
        EXPECT_EQ(target->Shape.getTransform(), oldTransform);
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

    ASSERT_NO_THROW(target->Placement.setValue(placement));
    EXPECT_TRUE(target->Placement.getValue().isSame(placement));
    EXPECT_EQ(target->Shape.getTransform(), placement.toMatrix());
}

TEST_F(FeatureCompoundTest, StandaloneRemapKeepsReplacement)
{
    auto* target = _doc->addObject<Part::Feature>();
    auto* holder = _doc->addObject<Part::Feature>();
    _doc->recompute();
    const auto first = _boxes[0]->Shape.getShape();
    const auto second = _boxes[1]->Shape.getShape();
    const auto before = Part::TopoShape().makeElementCompound({first, second});
    const auto after = Part::TopoShape().makeElementCompound({second, first});
    const auto checkReplacement = [&]<class Link>(const char* type, const char* name) {
        SCOPED_TRACE(type);
        target->Shape.setValue(before);
        auto* link = static_cast<Link*>(holder->addDynamicProperty(type, name));
        ASSERT_NE(link, nullptr);
        link->setValue(target, std::vector<std::string> {"Face1"});
        ASSERT_TRUE(App::PropertyLinkBase::getElementReferences(target).contains(link));

        bool replaced = false;
        const std::vector<std::string> replacement {"Face2", "Face3", "Face4", "Face5"};
        fastsignals::scoped_connection beforeChange = holder->signalBeforeChange.connect(
            [&](const App::DocumentObject&, const App::Property& property) {
                if (&property == link && !std::exchange(replaced, true)) {
                    link->setValue(target, replacement);
                }
            }
        );
        ASSERT_NO_THROW(target->Shape.setValue(after));
        EXPECT_TRUE(replaced);
        EXPECT_EQ(link->getSubValues(), replacement);
        EXPECT_EQ(link->getSubValues(false), replacement);
        const auto& shadows = link->getShadowSubs();
        ASSERT_EQ(shadows.size(), replacement.size());
        for (std::size_t i = 0; i < replacement.size(); ++i) {
            ASSERT_FALSE(shadows[i].newName.empty());
            const auto mapped = target->Shape.getShape().getSubTopoShape(shadows[i].newName.c_str());
            const auto expected = after.getSubTopoShape(replacement[i].c_str());
            EXPECT_TRUE(mapped.getShape().IsSame(expected.getShape()));
        }

        beforeChange.disconnect();
        target->Shape.setValue(before);
        link->setValue(target, std::vector<std::string> {"Face1"});
        const auto originalFace = before.getSubTopoShape("Face1").getShape();
        bool restored = false;
        fastsignals::scoped_connection restoreShape = holder->signalBeforeChange.connect(
            [&](const App::DocumentObject&, const App::Property& property) {
                if (&property == link && !std::exchange(restored, true)) {
                    target->Shape.setValue(before);
                }
            }
        );
        ASSERT_NO_THROW(target->Shape.setValue(after));
        ASSERT_TRUE(restored);
        const auto names = link->getSubValues(false);
        ASSERT_EQ(names.size(), 1U);
        EXPECT_TRUE(
            target->Shape.getShape().getSubTopoShape(names.front().c_str()).getShape().IsSame(originalFace)
        );
    };
    checkReplacement.template operator()<App::PropertyLinkSub>("App::PropertyLinkSub", "Sub");
    checkReplacement.template operator()<App::PropertyLinkSubList>("App::PropertyLinkSubList", "SubList");
    checkReplacement.template operator()<App::PropertyXLink>("App::PropertyXLink", "XLink");
    checkReplacement.template operator()<App::PropertyXLinkSub>("App::PropertyXLinkSub", "XLinkSub");
}

TEST_F(FeatureCompoundTest, XLinkRemapProtectsActiveChild)
{
    auto* target = _doc->addObject<Part::Feature>();
    auto* holder = _doc->addObject<Part::Feature>();
    _doc->recompute();
    const auto first = _boxes[0]->Shape.getShape();
    const auto second = _boxes[1]->Shape.getShape();
    target->Shape.setValue(Part::TopoShape().makeElementCompound({first, second}));
    auto* list = static_cast<App::PropertyXLinkSubList*>(
        holder->addDynamicProperty("App::PropertyXLinkSubList", "FaceLinks")
    );
    ASSERT_NE(list, nullptr);
    list->addValue(target, {"Face1"});
    ASSERT_EQ(App::PropertyLinkBase::getElementReferences(target).size(), 1U);
    const auto originalFace = target->Shape.getShape().getSubTopoShape("Face1").getShape();

    bool attempted = false;
    fastsignals::scoped_connection beforeChange = holder->signalBeforeChange.connect(
        [&](const App::DocumentObject&, const App::Property& property) {
            if (&property == list && !std::exchange(attempted, true)) {
                EXPECT_THROW(list->setValue(nullptr, nullptr), App::DocumentWouldBlock);
            }
        }
    );
    ASSERT_NO_THROW(target->Shape.setValue(Part::TopoShape().makeElementCompound({second, first})));
    EXPECT_TRUE(attempted);
    const auto subs = list->getSubValues(target, false);
    ASSERT_EQ(subs.size(), 1U);
    EXPECT_TRUE(
        target->Shape.getShape().getSubTopoShape(subs.front().c_str()).getShape().IsSame(originalFace)
    );
    EXPECT_NO_THROW(list->setValue(nullptr, nullptr));
    EXPECT_EQ(list->getSize(), 0);
}

TEST_F(FeatureCompoundTest, CancelledClosePreservesExternalReferences)
{
    using namespace std::chrono_literals;
    auto* group = _doc->addObject<App::DocumentObjectGroup>("Group");
    auto* target = _doc->addObject<Part::Feature>("Target");
    group->addObject(target);
    _doc->recompute();
    const auto first = _boxes[0]->Shape.getShape();
    const auto second = _boxes[1]->Shape.getShape();
    const auto before = Part::TopoShape().makeElementCompound({first, second});
    const auto after = Part::TopoShape().makeElementCompound({second, first});
    target->Shape.setValue(before);
    ASSERT_TRUE(_doc->saveAs(App::Application::getTempFileName().c_str()));

    auto& app = App::GetApplication();
    const auto name = app.getUniqueDocumentName("ClosingReference");
    auto* dependent = app.newDocument(name.c_str());
    Base::ScopeGuard close([&] { app.closeDocument(name.c_str()); });
    ASSERT_TRUE(dependent->saveAs(App::Application::getTempFileName().c_str()));
    auto* holder = dependent->addObject<Part::Feature>();
    auto* link = static_cast<App::PropertyXLinkSub*>(
        holder->addDynamicProperty("App::PropertyXLinkSub", "ExternalFace")
    );
    ASSERT_NE(link, nullptr);
    link->setValue(group, "$Target.Face1");
    const auto originalFace = before.getSubTopoShape("Face1").getShape();
    ASSERT_FALSE(originalFace.IsNull());

    auto handle = dependent->executionHandle();
    auto* lane = dependent->executionLane();
    // Simulate a restore refresh with the shape already changed and the old
    // shadow still registered. Close is admitted but cannot run past the gate.
    link->unregisterElementReference();
    target->Shape.setValue(after);
    auto sub = std::string(link->getSubName());
    auto shadow = link->getShadowSubs().front();
    link->_registerElementReference(group, sub, shadow);
    ASSERT_TRUE(App::PropertyLinkBase::getElementReferences(target).contains(link));

    std::promise<App::DocumentCommandSubmitOutcome> entered;
    auto started = entered.get_future();
    std::promise<void> release;
    auto released = release.get_future();
    auto busy = lane->postToOwner([&] {
        App::DocumentCommand closeCommand;
        closeCommand.kind = App::DocumentCommandKind::Close;
        closeCommand.document = handle.identity();
        entered.set_value(handle.trySubmit(closeCommand));
        EXPECT_EQ(released.wait_for(5s), std::future_status::ready);
    });
    bool openedGate = false;
    Base::ScopeGuard join([&] {
        if (!openedGate) {
            release.set_value();
        }
        busy.wait();
    });
    ASSERT_EQ(started.wait_for(5s), std::future_status::ready);
    const auto outcome = started.get();
    ASSERT_TRUE(outcome.accepted());
    App::DocumentCommandHandle receipt(outcome.commandId, handle.identity());
    Base::ScopeGuard cancel([&] { (void)receipt.cancel("test close cancelled"); });

    auto refreshed = std::make_shared<std::promise<void>>();
    auto completed = refreshed->get_future();
    fastsignals::scoped_connection changed = holder->signalChanged.connect(
        [link, refreshed](const App::DocumentObject&, const App::Property& property) {
            if (&property == link) {
                refreshed->set_value();
            }
        }
    );
    EXPECT_THROW(target->Label.setValue("Renamed"), App::DocumentWouldBlock);
    EXPECT_THROW(target->Shape.setValue(before), App::DocumentWouldBlock);
    EXPECT_EQ(target->Label.getStrValue(), "Target");
    EXPECT_TRUE(target->Shape.getShape().getShape().IsSame(after.getShape()));
    App::PropertyLinkBase::updateAllElementReferences({App::DocumentT(_doc)});
    EXPECT_EQ(completed.wait_for(0s), std::future_status::timeout);

    ASSERT_TRUE(receipt.cancel("test close cancelled"));
    release.set_value();
    openedGate = true;
    ASSERT_EQ(completed.wait_for(5s), std::future_status::ready);
    const auto names = lane->dispatchToOwner([&] { return link->getSubValues(false); });
    changed.disconnect();
    EXPECT_EQ(receipt.status().state, App::DocumentCommandState::Cancelled);
    ASSERT_EQ(names.size(), 1U);
    EXPECT_EQ(group->getSubObject(names.front().c_str()), target);
    const auto dot = names.front().find('.');
    ASSERT_NE(dot, std::string::npos);
    EXPECT_TRUE(
        after.getSubTopoShape(names.front().substr(dot + 1).c_str()).getShape().IsSame(originalFace)
    );
    ASSERT_NO_THROW(target->Label.setValue("Renamed"));
    EXPECT_EQ(group->getSubObject(link->getSubName()), target);
}
