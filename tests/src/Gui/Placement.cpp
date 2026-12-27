// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QCheckBox>
#include <QComboBox>

#include <App/Application.h>
#include <App/ComplexGeoData.h>
#include <App/Document.h>
#include <App/GeoFeature.h>
#include <Base/Interpreter.h>
#include <Base/Placement.h>
#include <Base/Quantity.h>
#include <Base/Rotation.h>
#include <Base/Tools.h>
#include <Base/Unit.h>
#include <Base/Vector3D.h>
#include <Gui/Application.h>
#include <Gui/Document.h>
#include <Gui/Placement.h>
#include <Gui/QuantitySpinBox.h>
#include <Gui/Selection/Selection.h>

#include "QtApplicationEnvironment.h"

#include <string>

namespace
{

constexpr double kTol = 1e-5;

void expectVectorNear(const Base::Vector3d& actual, const Base::Vector3d& expected)
{
    EXPECT_NEAR(actual.x, expected.x, kTol);
    EXPECT_NEAR(actual.y, expected.y, kTol);
    EXPECT_NEAR(actual.z, expected.z, kTol);
}

class PlacementTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        Gui::Test::ensureGuiApplication(true);
        Base::Interpreter().runString("import Part");
        Base::Interpreter().runString("import PartGui");
    }

    void SetUp() override
    {
        Gui::Selection().clearSelection();
        _docName = App::GetApplication().getUniqueDocumentName("PlacementDialogTest");
        _doc = App::GetApplication().newDocument(_docName.c_str());
        ASSERT_NE(_doc, nullptr);
        auto* guiDoc = Gui::Application::Instance->getDocument(_doc);
        ASSERT_NE(guiDoc, nullptr);
        Gui::Application::Instance->setActiveDocument(guiDoc);
        App::GetApplication().setActiveDocument(_doc->getName());
    }

    void TearDown() override
    {
        Gui::Selection().clearSelection();
        if (!_docName.empty() && App::GetApplication().getDocument(_docName.c_str())) {
            App::GetApplication().closeDocument(_docName.c_str());
        }
    }

    App::GeoFeature* addBox(const char* name, const Base::Placement& placement)
    {
        auto* obj = _doc->addObject("Part::Box", name);
        auto* geo = freecad_cast<App::GeoFeature*>(obj);
        if (geo) {
            geo->Placement.setValue(placement);
        }
        return geo;
    }

    std::string _docName;
    App::Document* _doc {nullptr};
};

TEST_F(PlacementTest, ComputeCenterOfMassReturnsLocalCoordinatesAndKeepsGlobalCenterOnRotation)
{
    const Base::Vector3d pos(0.0, 30.0, 0.0);
    auto* box = addBox("Box", Base::Placement(pos, Base::Rotation()));
    ASSERT_NE(box, nullptr);
    _doc->recompute();

    const App::PropertyComplexGeoData* propGeo = box->getPropertyOfGeometry();
    ASSERT_NE(propGeo, nullptr);
    const Data::ComplexGeoData* geoData = propGeo->getComplexData();
    ASSERT_NE(geoData, nullptr);

    Base::Vector3d shapeCenterOfMass;
    ASSERT_TRUE(geoData->getCenterOfGravity(shapeCenterOfMass));
    expectVectorNear(shapeCenterOfMass, Base::Vector3d(5.0, 35.0, 5.0));

    ASSERT_TRUE(Gui::Selection().addSelection(_doc->getName(), box->getNameInDocument()));

    Gui::Dialog::PlacementHandler handler;
    const Base::Vector3d localCenter = handler.computeCenterOfMass();
    expectVectorNear(localCenter, Base::Vector3d(5.0, 5.0, 5.0));

    const Base::Placement rotated(
        pos,
        Base::Rotation(Base::Vector3d(0.0, 0.0, 1.0), Base::toRadians(90.0)),
        localCenter
    );
    Base::Vector3d rotatedGlobalCenter;
    rotated.multVec(localCenter, rotatedGlobalCenter);
    expectVectorNear(rotatedGlobalCenter, Base::Vector3d(5.0, 35.0, 5.0));

    box->Placement.setValue(rotated);
    _doc->recompute();
    Base::Vector3d recomputedGlobalCenter;
    ASSERT_TRUE(box->getPropertyOfGeometry()->getComplexData()->getCenterOfGravity(
        recomputedGlobalCenter
    ));
    expectVectorNear(recomputedGlobalCenter, Base::Vector3d(5.0, 35.0, 5.0));
}

TEST_F(PlacementTest, ComputeCenterOfMassAndDialogUseLocalCenterForRotatedAndTranslatedBoxes)
{
    const Base::Placement initialPlacement(
        Base::Vector3d(10.0, 20.0, 30.0),
        Base::Rotation(Base::Vector3d(0.0, 0.0, 1.0), Base::toRadians(90.0))
    );
    auto* rotatedBox = addBox("RotatedBox", initialPlacement);
    ASSERT_NE(rotatedBox, nullptr);

    const Base::Vector3d translatedPos(0.0, 30.0, 0.0);
    auto* translatedBox = addBox("TranslatedBox", Base::Placement(translatedPos, Base::Rotation()));
    ASSERT_NE(translatedBox, nullptr);
    _doc->recompute();

    ASSERT_TRUE(Gui::Selection().addSelection(_doc->getName(), rotatedBox->getNameInDocument()));
    Gui::Dialog::PlacementHandler handler;
    expectVectorNear(handler.computeCenterOfMass(), Base::Vector3d(5.0, 5.0, 5.0));

    Gui::Selection().clearSelection();
    ASSERT_TRUE(Gui::Selection().addSelection(_doc->getName(), translatedBox->getNameInDocument()));

    Gui::Dialog::Placement dialog;
    dialog.setPlacement(translatedBox->Placement.getValue());

    auto* centerOfMassCheck = dialog.findChild<QCheckBox*>(QStringLiteral("centerOfMass"));
    auto* xCnt = dialog.findChild<Gui::QuantitySpinBox*>(QStringLiteral("xCnt"));
    auto* yCnt = dialog.findChild<Gui::QuantitySpinBox*>(QStringLiteral("yCnt"));
    auto* zCnt = dialog.findChild<Gui::QuantitySpinBox*>(QStringLiteral("zCnt"));
    auto* rotationInput = dialog.findChild<QComboBox*>(QStringLiteral("rotationInput"));
    auto* xAxis = dialog.findChild<Gui::QuantitySpinBox*>(QStringLiteral("xAxis"));
    auto* yAxis = dialog.findChild<Gui::QuantitySpinBox*>(QStringLiteral("yAxis"));
    auto* zAxis = dialog.findChild<Gui::QuantitySpinBox*>(QStringLiteral("zAxis"));
    auto* angle = dialog.findChild<Gui::QuantitySpinBox*>(QStringLiteral("angle"));
    ASSERT_NE(centerOfMassCheck, nullptr);
    ASSERT_NE(xCnt, nullptr);
    ASSERT_NE(yCnt, nullptr);
    ASSERT_NE(zCnt, nullptr);
    ASSERT_NE(rotationInput, nullptr);
    ASSERT_NE(xAxis, nullptr);
    ASSERT_NE(yAxis, nullptr);
    ASSERT_NE(zAxis, nullptr);
    ASSERT_NE(angle, nullptr);

    centerOfMassCheck->setChecked(true);
    expectVectorNear(
        Base::Vector3d(
            xCnt->value().getValue(),
            yCnt->value().getValue(),
            zCnt->value().getValue()
        ),
        Base::Vector3d(5.0, 5.0, 5.0)
    );

    rotationInput->setCurrentIndex(0);
    xAxis->setValue(0.0);
    yAxis->setValue(0.0);
    zAxis->setValue(1.0);
    angle->setValue(Base::Quantity(90.0, Base::Unit::Angle));

    const Base::Placement dialogPlacement = dialog.getPlacement();
    Base::Vector3d rotatedCenter;
    dialogPlacement.multVec(Base::Vector3d(5.0, 5.0, 5.0), rotatedCenter);
    expectVectorNear(rotatedCenter, Base::Vector3d(5.0, 35.0, 5.0));
}

TEST_F(PlacementTest, GetSelectedPointsReturnsLocalCoordinatesPerObjectAndPreservesUnplacedObjects)
{
    const Base::Placement box1Placement(Base::Vector3d(0.0, 30.0, 0.0), Base::Rotation());
    auto* box1 = addBox("Box1", box1Placement);
    ASSERT_NE(box1, nullptr);

    const Base::Placement box2Placement(
        Base::Vector3d(10.0, 20.0, 30.0),
        Base::Rotation(Base::Vector3d(0.0, 0.0, 1.0), Base::toRadians(90.0))
    );
    auto* box2 = addBox("Box2", box2Placement);
    ASSERT_NE(box2, nullptr);

    auto* boxNoSub = addBox("BoxNoSub", Base::Placement(Base::Vector3d(50.0, 0.0, 0.0), Base::Rotation()));
    ASSERT_NE(boxNoSub, nullptr);

    auto* unplaced = _doc->addObject("App::DocumentObjectGroup", "Unplaced");
    ASSERT_NE(unplaced, nullptr);
    ASSERT_EQ(unplaced->getPlacementProperty(), nullptr);
    _doc->recompute();

    const Base::Vector3d box1Local1(10.0, 0.0, 0.0);
    const Base::Vector3d box1Local2(10.0, 10.0, 0.0);
    const Base::Vector3d box2Local(2.0, 4.0, 6.0);
    Base::Vector3d box1World1;
    Base::Vector3d box1World2;
    Base::Vector3d box2World;
    box1Placement.multVec(box1Local1, box1World1);
    box1Placement.multVec(box1Local2, box1World2);
    box2Placement.multVec(box2Local, box2World);

    const Base::Vector3d unplacedPoint(7.0, 8.0, 9.0);

    ASSERT_TRUE(Gui::Selection().addSelection(
        _doc->getName(),
        box1->getNameInDocument(),
        "Vertex1",
        static_cast<float>(box1World1.x),
        static_cast<float>(box1World1.y),
        static_cast<float>(box1World1.z)
    ));
    ASSERT_TRUE(Gui::Selection().addSelection(
        _doc->getName(),
        box1->getNameInDocument(),
        "Vertex2",
        static_cast<float>(box1World2.x),
        static_cast<float>(box1World2.y),
        static_cast<float>(box1World2.z)
    ));
    ASSERT_TRUE(Gui::Selection().addSelection(
        _doc->getName(),
        box2->getNameInDocument(),
        "Vertex1",
        static_cast<float>(box2World.x),
        static_cast<float>(box2World.y),
        static_cast<float>(box2World.z)
    ));
    ASSERT_TRUE(Gui::Selection().addSelection(_doc->getName(), boxNoSub->getNameInDocument()));
    ASSERT_TRUE(Gui::Selection().addSelection(
        _doc->getName(),
        unplaced->getNameInDocument(),
        "Vertex1",
        static_cast<float>(unplacedPoint.x),
        static_cast<float>(unplacedPoint.y),
        static_cast<float>(unplacedPoint.z)
    ));

    Gui::Dialog::PlacementHandler handler;
    const auto [firstSelected, picked] = handler.getSelectedPoints();

    expectVectorNear(firstSelected, box1Local1);
    ASSERT_EQ(picked.size(), 4U);
    expectVectorNear(picked[0], unplacedPoint);
    expectVectorNear(picked[1], box2Local);
    expectVectorNear(picked[2], box1Local1);
    expectVectorNear(picked[3], box1Local2);

    const Base::Placement rotatedAroundPicked(
        box1Placement.getPosition(),
        Base::Rotation(Base::Vector3d(0.0, 0.0, 1.0), Base::toRadians(90.0)),
        firstSelected
    );
    Base::Vector3d rotatedWorldPoint;
    rotatedAroundPicked.multVec(firstSelected, rotatedWorldPoint);
    expectVectorNear(rotatedWorldPoint, box1World1);
}

}  // namespace
