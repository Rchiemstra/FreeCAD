// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QCheckBox>
#include <QComboBox>
#include <QPushButton>

#include <App/Application.h>
#include <App/ComplexGeoData.h>
#include <App/Document.h>
#include <App/GeoFeature.h>
#include <Base/Console.h>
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

#include <cmath>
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

class ConsoleMessageCapture final: public Base::ILogger
{
public:
    ConsoleMessageCapture()
    {
        Base::Console().attachObserver(this);
    }

    ~ConsoleMessageCapture() override
    {
        Base::Console().detachObserver(this);
    }

    void sendLog(
        const std::string&,
        const std::string& message,
        Base::LogStyle,
        Base::IntendedRecipient,
        Base::ContentType
    ) override
    {
        _messages += message;
    }

    const std::string& messages() const
    {
        return _messages;
    }

    void clear()
    {
        _messages.clear();
    }

private:
    std::string _messages;
};

struct PlacementDialogControls
{
    QCheckBox* centerOfMass {nullptr};
    QCheckBox* applyIncremental {nullptr};
    QPushButton* selectedVertex {nullptr};
    Gui::QuantitySpinBox* xCnt {nullptr};
    Gui::QuantitySpinBox* yCnt {nullptr};
    Gui::QuantitySpinBox* zCnt {nullptr};
    QComboBox* rotationInput {nullptr};
    Gui::QuantitySpinBox* xAxis {nullptr};
    Gui::QuantitySpinBox* yAxis {nullptr};
    Gui::QuantitySpinBox* zAxis {nullptr};
    Gui::QuantitySpinBox* angle {nullptr};

    static PlacementDialogControls from(Gui::Dialog::Placement& dialog)
    {
        PlacementDialogControls c;
        c.centerOfMass = dialog.findChild<QCheckBox*>(QStringLiteral("centerOfMass"));
        c.applyIncremental
            = dialog.findChild<QCheckBox*>(QStringLiteral("applyIncrementalPlacement"));
        c.selectedVertex = dialog.findChild<QPushButton*>(QStringLiteral("selectedVertex"));
        c.xCnt = dialog.findChild<Gui::QuantitySpinBox*>(QStringLiteral("xCnt"));
        c.yCnt = dialog.findChild<Gui::QuantitySpinBox*>(QStringLiteral("yCnt"));
        c.zCnt = dialog.findChild<Gui::QuantitySpinBox*>(QStringLiteral("zCnt"));
        c.rotationInput = dialog.findChild<QComboBox*>(QStringLiteral("rotationInput"));
        c.xAxis = dialog.findChild<Gui::QuantitySpinBox*>(QStringLiteral("xAxis"));
        c.yAxis = dialog.findChild<Gui::QuantitySpinBox*>(QStringLiteral("yAxis"));
        c.zAxis = dialog.findChild<Gui::QuantitySpinBox*>(QStringLiteral("zAxis"));
        c.angle = dialog.findChild<Gui::QuantitySpinBox*>(QStringLiteral("angle"));
        return c;
    }

    Base::Vector3d center() const
    {
        return Base::Vector3d(
            xCnt->value().getValue(),
            yCnt->value().getValue(),
            zCnt->value().getValue()
        );
    }

    void assertValid() const
    {
        ASSERT_NE(centerOfMass, nullptr);
        ASSERT_NE(applyIncremental, nullptr);
        ASSERT_NE(selectedVertex, nullptr);
        ASSERT_NE(xCnt, nullptr);
        ASSERT_NE(yCnt, nullptr);
        ASSERT_NE(zCnt, nullptr);
        ASSERT_NE(rotationInput, nullptr);
        ASSERT_NE(xAxis, nullptr);
        ASSERT_NE(yAxis, nullptr);
        ASSERT_NE(zAxis, nullptr);
        ASSERT_NE(angle, nullptr);
    }
};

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

TEST_F(PlacementTest, CenterOfMassUsesLocalInAbsoluteAndWorldInIncrementalMode)
{
    const Base::Placement translatedInit(Base::Vector3d(0.0, 30.0, 0.0), Base::Rotation());
    auto* translatedBox = addBox("TranslatedBox", translatedInit);
    ASSERT_NE(translatedBox, nullptr);

    const Base::Placement rotatedInit(
        Base::Vector3d(10.0, 20.0, 30.0),
        Base::Rotation(Base::Vector3d(0.0, 0.0, 1.0), Base::toRadians(90.0))
    );
    auto* rotatedBox = addBox("RotatedBox", rotatedInit);
    ASSERT_NE(rotatedBox, nullptr);

    auto* geoNoShape = _doc->addObject("App::Placement", "GeoNoGeometry");
    auto* emptyPart = _doc->addObject("Part::Feature", "EmptyPart");
    ASSERT_NE(geoNoShape, nullptr);
    ASSERT_NE(emptyPart, nullptr);
    _doc->recompute();

    // PlacementHandler::computeCenterOfMass() stays in world coordinates and skips geometry-less objects.
    Gui::Dialog::PlacementHandler handler;
    expectVectorNear(handler.computeCenterOfMass(), Base::Vector3d(0.0, 0.0, 0.0));

    ASSERT_TRUE(Gui::Selection().addSelection(_doc->getName(), geoNoShape->getNameInDocument()));
    ASSERT_TRUE(Gui::Selection().addSelection(_doc->getName(), emptyPart->getNameInDocument()));
    expectVectorNear(handler.computeCenterOfMass(), Base::Vector3d(0.0, 0.0, 0.0));

    ASSERT_TRUE(Gui::Selection().addSelection(_doc->getName(), translatedBox->getNameInDocument()));
    expectVectorNear(handler.computeCenterOfMass(), Base::Vector3d(5.0, 35.0, 5.0));

    // Absolute mode: center of mass is converted to local coordinates so rotating keeps world CoM fixed.
    Gui::Dialog::Placement absDialog;
    absDialog.setPlacement(translatedInit);
    auto abs = PlacementDialogControls::from(absDialog);
    abs.assertValid();

    abs.centerOfMass->setChecked(true);
    expectVectorNear(abs.center(), Base::Vector3d(5.0, 5.0, 5.0));

    abs.rotationInput->setCurrentIndex(0);
    abs.xAxis->setValue(0.0);
    abs.yAxis->setValue(0.0);
    abs.zAxis->setValue(1.0);
    abs.angle->setValue(Base::Quantity(90.0, Base::Unit::Angle));

    const Base::Placement absResult = absDialog.getPlacement();
    Base::Vector3d absWorldCenter;
    absResult.multVec(Base::Vector3d(5.0, 5.0, 5.0), absWorldCenter);
    expectVectorNear(absWorldCenter, Base::Vector3d(5.0, 35.0, 5.0));

    translatedBox->Placement.setValue(absResult);
    _doc->recompute();
    Base::Vector3d recomputedAbsCenter;
    ASSERT_TRUE(translatedBox->getPropertyOfGeometry()->getComplexData()->getCenterOfGravity(
        recomputedAbsCenter
    ));
    expectVectorNear(recomputedAbsCenter, Base::Vector3d(5.0, 35.0, 5.0));
    translatedBox->Placement.setValue(translatedInit);
    _doc->recompute();

    // Switching an absolute dialog with CoM checked into incremental mode updates center to world,
    // and switching back to absolute restores local center.
    abs.angle->setValue(Base::Quantity(0.0, Base::Unit::Angle));
    abs.applyIncremental->setChecked(true);
    expectVectorNear(abs.center(), Base::Vector3d(5.0, 35.0, 5.0));

    abs.xAxis->setValue(0.0);
    abs.yAxis->setValue(0.0);
    abs.zAxis->setValue(1.0);
    abs.angle->setValue(Base::Quantity(90.0, Base::Unit::Angle));
    const Base::Placement toggledIncResult = absDialog.getPlacement() * translatedInit;
    Base::Vector3d toggledIncWorldCenter;
    toggledIncResult.multVec(Base::Vector3d(5.0, 5.0, 5.0), toggledIncWorldCenter);
    expectVectorNear(toggledIncWorldCenter, Base::Vector3d(5.0, 35.0, 5.0));

    abs.angle->setValue(Base::Quantity(0.0, Base::Unit::Angle));
    abs.applyIncremental->setChecked(false);
    expectVectorNear(abs.center(), Base::Vector3d(5.0, 5.0, 5.0));

    // Incremental mode from scratch: center of mass must be in world coordinates so a moved box
    // rotates in place instead of swinging away.
    Gui::Selection().clearSelection();
    ASSERT_TRUE(Gui::Selection().addSelection(_doc->getName(), translatedBox->getNameInDocument()));
    Gui::Dialog::Placement incDialog;
    incDialog.setPlacement(translatedInit);
    auto inc = PlacementDialogControls::from(incDialog);
    inc.assertValid();

    inc.applyIncremental->setChecked(true);
    inc.centerOfMass->setChecked(true);
    expectVectorNear(inc.center(), Base::Vector3d(5.0, 35.0, 5.0));

    inc.rotationInput->setCurrentIndex(0);
    inc.xAxis->setValue(0.0);
    inc.yAxis->setValue(0.0);
    inc.zAxis->setValue(1.0);
    inc.angle->setValue(Base::Quantity(90.0, Base::Unit::Angle));

    const Base::Placement incResult = incDialog.getPlacement() * translatedInit;
    Base::Vector3d incWorldCenter;
    incResult.multVec(Base::Vector3d(5.0, 5.0, 5.0), incWorldCenter);
    expectVectorNear(incWorldCenter, Base::Vector3d(5.0, 35.0, 5.0));

    translatedBox->Placement.setValue(incResult);
    _doc->recompute();
    Base::Vector3d recomputedIncCenter;
    ASSERT_TRUE(translatedBox->getPropertyOfGeometry()->getComplexData()->getCenterOfGravity(
        recomputedIncCenter
    ));
    expectVectorNear(recomputedIncCenter, Base::Vector3d(5.0, 35.0, 5.0));

    // Rotated + translated box: local (5, 5, 5) in absolute mode, world (5, 25, 35) in incremental mode.
    Gui::Selection().clearSelection();
    ASSERT_TRUE(Gui::Selection().addSelection(_doc->getName(), rotatedBox->getNameInDocument()));
    expectVectorNear(handler.computeCenterOfMass(), Base::Vector3d(5.0, 25.0, 35.0));

    Gui::Dialog::Placement rotDialog;
    rotDialog.setPlacement(rotatedInit);
    rotDialog.setSelection({Gui::SelectionObject(rotatedBox)});
    auto rot = PlacementDialogControls::from(rotDialog);
    rot.assertValid();

    rot.centerOfMass->setChecked(true);
    expectVectorNear(rot.center(), Base::Vector3d(5.0, 5.0, 5.0));

    rot.applyIncremental->setChecked(true);
    expectVectorNear(rot.center(), Base::Vector3d(5.0, 25.0, 35.0));
    rot.rotationInput->setCurrentIndex(0);
    rot.xAxis->setValue(0.0);
    rot.yAxis->setValue(0.0);
    rot.zAxis->setValue(1.0);
    rot.angle->setValue(Base::Quantity(90.0, Base::Unit::Angle));
    const Base::Placement rotIncResult = rotDialog.getPlacement() * rotatedInit;
    Base::Vector3d rotIncWorldCenter;
    rotIncResult.multVec(Base::Vector3d(5.0, 5.0, 5.0), rotIncWorldCenter);
    expectVectorNear(rotIncWorldCenter, Base::Vector3d(5.0, 25.0, 35.0));
}

TEST_F(PlacementTest, SelectedPointsSinglePointUsesLocalInAbsoluteAndWorldInIncrementalMode)
{
    const Base::Placement boxPlacement(Base::Vector3d(0.0, 30.0, 0.0), Base::Rotation());
    auto* box = addBox("Box1", boxPlacement);
    ASSERT_NE(box, nullptr);

    auto* unplaced = _doc->addObject("App::DocumentObjectGroup", "Unplaced");
    ASSERT_NE(unplaced, nullptr);
    ASSERT_EQ(unplaced->getPlacementProperty(), nullptr);
    _doc->recompute();

    const Base::Vector3d localPt(10.0, 0.0, 0.0);
    Base::Vector3d worldPt;
    boxPlacement.multVec(localPt, worldPt);

    // Absolute mode: converts picked point to local frame of the object.
    ASSERT_TRUE(Gui::Selection().addSelection(
        _doc->getName(),
        box->getNameInDocument(),
        "Vertex1",
        static_cast<float>(worldPt.x),
        static_cast<float>(worldPt.y),
        static_cast<float>(worldPt.z)
    ));
    Gui::Dialog::Placement absDialog;
    absDialog.setPlacement(boxPlacement);
    auto abs = PlacementDialogControls::from(absDialog);
    abs.assertValid();
    abs.selectedVertex->click();
    expectVectorNear(abs.center(), localPt);

    abs.rotationInput->setCurrentIndex(0);
    abs.xAxis->setValue(0.0);
    abs.yAxis->setValue(0.0);
    abs.zAxis->setValue(1.0);
    abs.angle->setValue(Base::Quantity(90.0, Base::Unit::Angle));
    Base::Vector3d absRotatedPt;
    absDialog.getPlacement().multVec(localPt, absRotatedPt);
    expectVectorNear(absRotatedPt, worldPt);

    // Incremental mode: keeps picked point in world coordinates so the vertex stays fixed.
    Gui::Selection().clearSelection();
    ASSERT_TRUE(Gui::Selection().addSelection(
        _doc->getName(),
        box->getNameInDocument(),
        "Vertex1",
        static_cast<float>(worldPt.x),
        static_cast<float>(worldPt.y),
        static_cast<float>(worldPt.z)
    ));
    Gui::Dialog::Placement incDialog;
    incDialog.setPlacement(boxPlacement);
    auto inc = PlacementDialogControls::from(incDialog);
    inc.assertValid();
    inc.applyIncremental->setChecked(true);
    inc.selectedVertex->click();
    expectVectorNear(inc.center(), worldPt);

    inc.rotationInput->setCurrentIndex(0);
    inc.xAxis->setValue(0.0);
    inc.yAxis->setValue(0.0);
    inc.zAxis->setValue(1.0);
    inc.angle->setValue(Base::Quantity(90.0, Base::Unit::Angle));
    Base::Vector3d incRotatedPt;
    (incDialog.getPlacement() * boxPlacement).multVec(localPt, incRotatedPt);
    expectVectorNear(incRotatedPt, worldPt);

    // Unplaced object without a placement property keeps its picked point unchanged in absolute mode.
    const Base::Vector3d unplacedPt(7.0, 8.0, 9.0);
    Gui::Selection().clearSelection();
    ASSERT_TRUE(Gui::Selection().addSelection(
        _doc->getName(),
        unplaced->getNameInDocument(),
        "Vertex1",
        static_cast<float>(unplacedPt.x),
        static_cast<float>(unplacedPt.y),
        static_cast<float>(unplacedPt.z)
    ));
    Gui::Dialog::Placement unplacedDialog;
    auto unp = PlacementDialogControls::from(unplacedDialog);
    unp.assertValid();
    unp.selectedVertex->click();
    expectVectorNear(unp.center(), unplacedPt);
}

TEST_F(PlacementTest, SelectedPointsAcrossTwoObjectsMeasureInWorldForAbsoluteAndIncrementalModes)
{
    const Base::Placement box1Placement(Base::Vector3d(0.0, 30.0, 0.0), Base::Rotation());
    auto* box1 = addBox("Box1", box1Placement);
    ASSERT_NE(box1, nullptr);

    const Base::Placement box2Placement(
        Base::Vector3d(20.0, 50.0, 10.0),
        Base::Rotation(Base::Vector3d(0.0, 0.0, 1.0), Base::toRadians(90.0))
    );
    auto* box2 = addBox("Box2", box2Placement);
    ASSERT_NE(box2, nullptr);
    _doc->recompute();

    // Two points on two differently placed/rotated objects.
    const Base::Vector3d box1Local(10.0, 0.0, 0.0);
    const Base::Vector3d box2Local(0.0, 10.0, 0.0);
    Base::Vector3d p1World;
    Base::Vector3d p2World;
    box1Placement.multVec(box1Local, p1World);  // (10, 30, 0)
    box2Placement.multVec(box2Local, p2World);  // (10, 50, 10)

    const Base::Vector3d worldMid = (p1World + p2World) / 2.0;  // (10, 40, 5)
    const Base::Vector3d box1LocalMid(10.0, 10.0, 5.0);
    Base::Vector3d expectedAxis = p2World - p1World;            // (0, 20, 10)
    expectedAxis.Normalize();
    const std::string expectedDist2 = "Distance: 22.36067977";

    auto selectTwoAcrossObjects = [&]() {
        Gui::Selection().clearSelection();
        ASSERT_TRUE(Gui::Selection().addSelection(
            _doc->getName(),
            box1->getNameInDocument(),
            "Vertex1",
            static_cast<float>(p1World.x),
            static_cast<float>(p1World.y),
            static_cast<float>(p1World.z)
        ));
        ASSERT_TRUE(Gui::Selection().addSelection(
            _doc->getName(),
            box2->getNameInDocument(),
            "Vertex1",
            static_cast<float>(p2World.x),
            static_cast<float>(p2World.y),
            static_cast<float>(p2World.z)
        ));
    };

    // Handler keeps picked points in world coordinates without mixing object frames.
    selectTwoAcrossObjects();
    Gui::Dialog::PlacementHandler handler;
    const auto [firstSelected, picked] = handler.getSelectedPoints();
    expectVectorNear(firstSelected, p1World);
    ASSERT_EQ(picked.size(), 2U);
    expectVectorNear(picked[0], p2World);
    expectVectorNear(picked[1], p1World);

    // 2 points, absolute mode: distance & axis measured in world, center converted to box1 local.
    ConsoleMessageCapture capture;
    selectTwoAcrossObjects();
    Gui::Dialog::Placement abs2Dialog;
    abs2Dialog.setPlacement(box1Placement);
    abs2Dialog.setSelection({Gui::SelectionObject(box1)});
    auto abs2 = PlacementDialogControls::from(abs2Dialog);
    abs2.assertValid();

    abs2.selectedVertex->click();
    EXPECT_NE(capture.messages().find(expectedDist2), std::string::npos) << capture.messages();
    expectVectorNear(abs2Dialog.getDirection(), expectedAxis);
    expectVectorNear(abs2.center(), box1LocalMid);

    abs2.angle->setValue(Base::Quantity(90.0, Base::Unit::Angle));
    const Base::Placement abs2Result = abs2Dialog.getPlacement();
    Base::Vector3d abs2RotatedP1;
    abs2Result.multVec(box1Local, abs2RotatedP1);
    expectVectorNear(abs2RotatedP1, p1World);

    // 2 points, incremental mode: distance, axis, and center all in world; matches absolute result.
    capture.clear();
    selectTwoAcrossObjects();
    Gui::Dialog::Placement inc2Dialog;
    inc2Dialog.setPlacement(box1Placement);
    inc2Dialog.setSelection({Gui::SelectionObject(box1)});
    auto inc2 = PlacementDialogControls::from(inc2Dialog);
    inc2.assertValid();

    inc2.applyIncremental->setChecked(true);
    inc2.selectedVertex->click();
    EXPECT_NE(capture.messages().find(expectedDist2), std::string::npos) << capture.messages();
    expectVectorNear(inc2Dialog.getDirection(), expectedAxis);
    expectVectorNear(inc2.center(), worldMid);

    inc2.angle->setValue(Base::Quantity(90.0, Base::Unit::Angle));
    const Base::Placement inc2Result = inc2Dialog.getPlacement() * box1Placement;
    Base::Vector3d inc2RotatedP1;
    inc2Result.multVec(box1Local, inc2RotatedP1);
    expectVectorNear(inc2RotatedP1, p1World);
    expectVectorNear(inc2Result.getPosition(), abs2Result.getPosition());
    EXPECT_TRUE(inc2Result.getRotation().isSame(abs2Result.getRotation(), kTol));

    // 3 points across two objects: plane normal, distance, and target angle measured in world.
    const Base::Vector3d p3AWorld(10.0, 40.0, 0.0);  // on box1 (local 10, 10, 0)
    const Base::Vector3d p3CWorld(20.0, 30.0, 0.0);  // on box2
    const std::string expectedDist3 = "Distance: 14.14213562";
    const std::string expectedAngle3 = "Target angle: 90.00000000 degrees";

    auto selectThreeAcrossObjects = [&]() {
        Gui::Selection().clearSelection();
        ASSERT_TRUE(Gui::Selection().addSelection(
            _doc->getName(),
            box1->getNameInDocument(),
            "Vertex1",
            static_cast<float>(p1World.x),
            static_cast<float>(p1World.y),
            static_cast<float>(p1World.z)
        ));
        ASSERT_TRUE(Gui::Selection().addSelection(
            _doc->getName(),
            box1->getNameInDocument(),
            "Vertex2",
            static_cast<float>(p3AWorld.x),
            static_cast<float>(p3AWorld.y),
            static_cast<float>(p3AWorld.z)
        ));
        ASSERT_TRUE(Gui::Selection().addSelection(
            _doc->getName(),
            box2->getNameInDocument(),
            "Vertex1",
            static_cast<float>(p3CWorld.x),
            static_cast<float>(p3CWorld.y),
            static_cast<float>(p3CWorld.z)
        ));
    };

    capture.clear();
    selectThreeAcrossObjects();
    Gui::Dialog::Placement abs3Dialog;
    abs3Dialog.setPlacement(box1Placement);
    abs3Dialog.setSelection({Gui::SelectionObject(box1)});
    auto abs3 = PlacementDialogControls::from(abs3Dialog);
    abs3.assertValid();

    abs3.selectedVertex->click();
    EXPECT_NE(capture.messages().find(expectedDist3), std::string::npos) << capture.messages();
    EXPECT_NE(capture.messages().find(expectedAngle3), std::string::npos) << capture.messages();
    expectVectorNear(abs3Dialog.getDirection(), Base::Vector3d(0.0, 0.0, 1.0));
    expectVectorNear(abs3.center(), box1Local);

    capture.clear();
    selectThreeAcrossObjects();
    Gui::Dialog::Placement inc3Dialog;
    inc3Dialog.setPlacement(box1Placement);
    inc3Dialog.setSelection({Gui::SelectionObject(box1)});
    auto inc3 = PlacementDialogControls::from(inc3Dialog);
    inc3.assertValid();

    inc3.applyIncremental->setChecked(true);
    inc3.selectedVertex->click();
    EXPECT_NE(capture.messages().find(expectedDist3), std::string::npos) << capture.messages();
    EXPECT_NE(capture.messages().find(expectedAngle3), std::string::npos) << capture.messages();
    expectVectorNear(inc3Dialog.getDirection(), Base::Vector3d(0.0, 0.0, 1.0));
    expectVectorNear(inc3.center(), p1World);

    abs3.angle->setValue(Base::Quantity(90.0, Base::Unit::Angle));
    inc3.angle->setValue(Base::Quantity(90.0, Base::Unit::Angle));
    const Base::Placement abs3Result = abs3Dialog.getPlacement();
    const Base::Placement inc3Result = inc3Dialog.getPlacement() * box1Placement;
    Base::Vector3d inc3RotatedP1;
    inc3Result.multVec(box1Local, inc3RotatedP1);
    expectVectorNear(inc3RotatedP1, p1World);
    expectVectorNear(inc3Result.getPosition(), abs3Result.getPosition());
    EXPECT_TRUE(inc3Result.getRotation().isSame(abs3Result.getRotation(), kTol));
}

}  // namespace
