// SPDX-License-Identifier: LGPL-2.1-or-later

#include <chrono>
#include <cmath>
#include <memory>
#include <thread>

#include <QAbstractTableModel>
#include <QColor>
#include <QCoreApplication>
#include <QDebug>
#include <QImage>
#include <QPainter>
#include <QLineEdit>
#include <QScopeGuard>
#include <QtTest/QTest>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentObject.h>
#include <App/PropertyGeo.h>
#include <App/PropertyStandard.h>
#include <App/PropertyUnits.h>
#include <Base/Matrix.h>
#include <Base/Placement.h>
#include <Base/Quantity.h>
#include <Base/Rotation.h>
#include <Base/Tools.h>
#include <Base/Vector3D.h>

#include "Gui/QuantitySpinBox.h"
#include "Gui/propertyeditor/PropertyItem.h"
#include "Gui/propertyeditor/PropertyItemDelegate.h"
#include "Gui/propertyeditor/PropertyModel.h"
#include <src/App/InitApplication.h>
#include <src/LocaleTestHelpers.h>

namespace
{
bool waitForDocumentLane(App::Document* doc)
{
    if (!doc || !doc->executionLane()) {
        return true;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!doc->executionLane()->isIdle() && std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return doc->executionLane()->isIdle();
}

struct PropertyItemDeleter
{
    void operator()(Gui::PropertyEditor::PropertyItem* ptr) const
    {
        delete ptr;
    }
};

template<typename T>
using PropertyItemPtr = std::unique_ptr<T, PropertyItemDeleter>;

template<typename T>
PropertyItemPtr<T> makePropertyItem()
{
    return PropertyItemPtr<T>(static_cast<T*>(T::create()));
}

void initPropertyItemTypes()
{
    Gui::PropertyEditor::PropertyItem::init();
    Gui::PropertyEditor::PropertySeparatorItem::init();
    Gui::PropertyEditor::PropertyFloatItem::init();
    Gui::PropertyEditor::PropertyUnitItem::init();
    Gui::PropertyEditor::PropertyIntegerConstraintItem::init();
    Gui::PropertyEditor::PropertyColorItem::init();
    Gui::PropertyEditor::PropertyVectorItem::init();
    Gui::PropertyEditor::PropertyVectorDistanceItem::init();
    Gui::PropertyEditor::PropertyPositionItem::init();
    Gui::PropertyEditor::PropertyDirectionItem::init();
    Gui::PropertyEditor::PropertyMatrixItem::init();
    Gui::PropertyEditor::PropertyRotationItem::init();
    Gui::PropertyEditor::PropertyPlacementItem::init();
    Gui::PropertyEditor::PropertyMaterialItem::init();
    Gui::PropertyEditor::PropertyMaterialListItem::init();
}
}  // namespace

// NOLINTBEGIN(readability-magic-numbers)

class MockPropertyItem final: public Gui::PropertyEditor::PropertyItem
{
public:
    MockPropertyItem() = default;

    void setTestValue(const QVariant& v)
    {
        testValue = v;
    }
    QVariant lastSetValue() const
    {
        return storedSetValue;
    }

protected:
    QVariant value(const App::Property* /*prop*/) const override
    {
        return testValue;
    }
    void setValue(const QVariant& v) override
    {
        storedSetValue = v;
    }

private:
    QVariant testValue;
    QVariant storedSetValue;
};

class TestPropertyUnitItem final: public Gui::PropertyEditor::PropertyUnitItem
{
public:
    TestPropertyUnitItem()
        : PropertyUnitItem()
    {}
};

// Count real ObjectIdentifier resolution, including healthy-expression painting.
class DiagnosticReadProbe: public App::DocumentObject
{
public:
    App::Property* getPropertyByName(const char* name) const override
    {
        ++reads;
        return App::DocumentObject::getPropertyByName(name);
    }
    mutable int reads = 0;
};

// Supply plain display/edit values so the paint assertion measures diagnostic
// presentation reads rather than the editor's unrelated live value conversion.
class DiagnosticPaintModel: public QAbstractTableModel
{
public:
    explicit DiagnosticPaintModel(Gui::PropertyEditor::PropertyItem& item)
        : item(item)
    {}
    int rowCount(const QModelIndex& = {}) const override { return 1; }
    int columnCount(const QModelIndex& = {}) const override { return 2; }
    QModelIndex index(int row, int column, const QModelIndex& = {}) const override
    {
        return createIndex(row, column, &item);
    }
    QVariant data(const QModelIndex& index, int role) const override
    {
        if (role == Qt::ForegroundRole || role == Qt::ToolTipRole) {
            return item.data(index.column(), role);
        }
        return role == Qt::DisplayRole ? QVariant(QStringLiteral("42")) : QVariant();
    }
private:
    Gui::PropertyEditor::PropertyItem& item;
};

class testPropertyItem: public QObject
{
    Q_OBJECT

public:
    testPropertyItem()
    {
        tests::initApplication();
        initPropertyItemTypes();
        item.reset(new MockPropertyItem());
    }

private Q_SLOTS:

    void init()
    {}

    void cleanup()
    {}

    void test_camelCaseSplitsTwoWords()  // NOLINT
    {
        item->setPropertyName(QLatin1String("CamelCase"));
        QCOMPARE(item->propertyName(), QLatin1String("CamelCase"));
        QCOMPARE(item->data(0, Qt::DisplayRole).toString(), QLatin1String("Camel Case"));
    }

    void test_camelCaseSplitsThreeWords()  // NOLINT
    {
        item->setPropertyName(QLatin1String("ThreeWordProperty"));
        QCOMPARE(item->data(0, Qt::DisplayRole).toString(), QLatin1String("Three Word Property"));
    }

    void test_digitBeforeUppercaseNotSplit()  // NOLINT
    {
        item->setPropertyName(QLatin1String("View3D"));
        QCOMPARE(item->data(0, Qt::DisplayRole).toString(), QLatin1String("View3D"));
    }

    void test_camelCaseSplitButNotDigit()  // NOLINT
    {
        item->setPropertyName(QLatin1String("MyView3D"));
        QCOMPARE(item->data(0, Qt::DisplayRole).toString(), QLatin1String("My View3D"));
    }

    void test_consecutiveUppercaseNotSplit()  // NOLINT
    {
        item->setPropertyName(QLatin1String("MyABC"));
        QCOMPARE(item->data(0, Qt::DisplayRole).toString(), QLatin1String("My ABC"));
    }

    void test_notCleverEnoughToSplitConsecutiveCaps()  // NOLINT
    {
        item->setPropertyName(QLatin1String("MyABCOfDoom"));
        QCOMPARE(item->data(0, Qt::DisplayRole).toString(), QLatin1String("My ABCOf Doom"));
    }

    void test_underscoresArentTheSameAsSpaces()  // NOLINT
    {
        item->setPropertyName(QLatin1String("Box_Length"));
        QCOMPARE(item->data(0, Qt::DisplayRole).toString(), QLatin1String("Box_Length"));
    }

    void test_diagnosticRolesDoNotResolveDocumentPaths()  // NOLINT
    {
        App::DocumentInitFlags flags;
        flags.createView = false;
        auto& app = App::GetApplication();
        auto* doc = app.newDocument("DiagnosticPaintReads", "testUser", flags);
        auto* object = new DiagnosticReadProbe;
        doc->addObject(object, "Values");
        auto* prop = object->addDynamicProperty("App::PropertyFloat", "Value");
        {
            std::unique_ptr<Gui::PropertyEditor::PropertyItem> row(
                static_cast<Gui::PropertyEditor::PropertyItem*>(
                    Gui::PropertyEditor::PropertyFloatItem::create()));
            row->setPropertyName(QStringLiteral("Value"));
            row->setPropertyData({prop});
            DiagnosticPaintModel model(*row);
            Gui::PropertyEditor::PropertyItemDelegate delegate(nullptr);
            QImage image(180, 32, QImage::Format_ARGB32);
            QPainter painter(&image);
            QStyleOptionViewItem option;
            option.rect = QRect(0, 0, 180, 32);
            object->reads = 0;
            for (int i = 0; i < 100; ++i) {
                delegate.paint(&painter, option, model.index(0, 1));
                row->data(1, Qt::ForegroundRole);
                row->data(1, Qt::ToolTipRole);
                row->data(0, Qt::ToolTipRole);
            }
            QCOMPARE(object->reads, 0);
        }
        app.closeDocument(doc->getName());
    }

    void test_quantityEditorSubmitsOnlyCompleteValues()  // NOLINT
    {
        TestPropertyUnitItem unitItem;
        QWidget parent;
        int edits = 0;
        auto* spinBox = qobject_cast<Gui::QuantitySpinBox*>(
            unitItem.createEditor(&parent, [&edits] { ++edits; })
        );
        QVERIFY(spinBox);
        unitItem.setEditorData(spinBox, QVariant::fromValue(Base::Quantity(22.0, "mm")));
        edits = 0;

        spinBox->selectAll();
        QTest::keyClicks(spinBox, "20");
        QCOMPARE(edits, 0);
        QCOMPARE(spinBox->rawValue(), 22.0);
        QTest::keyClick(spinBox, Qt::Key_Return);
        QCOMPARE(edits, 1);
        QCOMPARE(spinBox->rawValue(), 20.0);

        spinBox->selectAll();
        QTest::keyClicks(spinBox, "13");
        QTest::keyClick(spinBox, Qt::Key_Escape);
        QCOMPARE(edits, 1);
        QCOMPARE(spinBox->rawValue(), 20.0);

        QTest::keyClick(spinBox, Qt::Key_Up);
        QCOMPARE(edits, 2);
        QCOMPARE(spinBox->rawValue(), 21.0);
    }

    void test_quantityEditorUsesItsWidgetLocale()  // NOLINT
    {
        tests::ScopedLocaleEnvironment localeState {
            {.qtLocale = "da_DK", .formattingLocale = "de_DE", .icuLocale = "fr_FR"}
        };

        TestPropertyUnitItem unitItem;
        QWidget parent;
        auto* editor = unitItem.createEditor(&parent, [] {});
        auto* spinBox = qobject_cast<Gui::QuantitySpinBox*>(editor);
        QVERIFY(spinBox != nullptr);
        if (!spinBox) {
            return;
        }

        spinBox->setLocale(QLocale(QStringLiteral("en_US")));
        unitItem.setEditorData(spinBox, QVariant::fromValue<Base::Quantity>(Base::Quantity(10.0, "mm")));
        spinBox->show();
        spinBox->setFocus();

        auto* lineEdit = spinBox->findChild<QLineEdit*>();
        QVERIFY(lineEdit != nullptr);
        if (!lineEdit) {
            return;
        }
        lineEdit->setText(QStringLiteral("12,345.67 mm"));
        QTest::keyClick(spinBox, Qt::Key_Return);

        QCOMPARE(spinBox->rawValue(), 12345.67);
        QVERIFY(spinBox->hasValidInput());
    }

    /*
     * Regression test for quantities that are validated as expressions.
     * See https://github.com/FreeCAD/FreeCAD/issues/33388.
     *
     * PR https://github.com/FreeCAD/FreeCAD/pull/30139 introduced consolidated
     * place to verify quantities and expressions.  However, it verified
     * quantities as expressions which caused it to handle "10/2 mm" as inverse
     * length.
     */
    void test_quantityDivide()  // NOLINT
    {
        std::string docName = App::GetApplication().getUniqueDocumentName("test");
        App::Document* doc = App::GetApplication().newDocument(docName.c_str(), "testUser");
        App::DocumentObject* obj = doc->addObject("App::VarSet", "VarSet");
        const App::Property* prop = obj->addDynamicProperty("App::PropertyLength", "Length");

        const auto close = [&]() {
            App::GetApplication().closeDocument(docName.c_str());
        };

        TestPropertyUnitItem unitItem;
        QWidget parent;
        auto* editor = unitItem.createEditor(&parent, [] {});
        auto* spinBox = qobject_cast<Gui::QuantitySpinBox*>(editor);
        QVERIFY(spinBox != nullptr);
        if (!spinBox) {
            close();
            return;
        }
        spinBox->bind(*prop);

        spinBox->setLocale(QLocale(QStringLiteral("en_US")));
        unitItem.setEditorData(spinBox, QVariant::fromValue<Base::Quantity>(Base::Quantity(10.0, "mm")));
        spinBox->show();
        spinBox->setFocus();

        auto* lineEdit = spinBox->findChild<QLineEdit*>();
        QVERIFY(lineEdit != nullptr);
        if (!lineEdit) {
            close();
            return;
        }
        lineEdit->setText(QStringLiteral("10/2 mm"));
        QTest::keyClick(spinBox, Qt::Key_Return);

        QCOMPARE(spinBox->rawValue(), 5.00);
        QVERIFY(spinBox->hasValidInput());

        close();
    }

    void test_multiPlacementEditPreservesOtherFields()  // NOLINT
    {
        App::DocumentInitFlags flags;
        flags.createView = false;
        auto& app = App::GetApplication();
        auto* doc = app.newDocument("MultiPlacementEdit", "testUser", flags);
        const auto closeDoc = qScopeGuard([&] {
            waitForDocumentLane(doc);
            app.closeDocument(doc->getName());
        });

        auto* obj1 = doc->addObject("App::VarSet", "Obj1");
        auto* obj2 = doc->addObject("App::VarSet", "Obj2");
        auto* plm1 = static_cast<App::PropertyPlacement*>(
            obj1->addDynamicProperty("App::PropertyPlacement", "Placement"));
        auto* plm2 = static_cast<App::PropertyPlacement*>(
            obj2->addDynamicProperty("App::PropertyPlacement", "Placement"));
        QVERIFY(plm1 != nullptr);
        QVERIFY(plm2 != nullptr);

        const Base::Vector3d pos1(10.0, 20.0, 30.0);
        const Base::Vector3d pos2(100.0, 200.0, 300.0);
        const Base::Rotation rot1(Base::Vector3d(0.0, 0.0, 1.0), Base::toRadians(30.0));
        const Base::Rotation rot2(Base::Vector3d(0.0, 1.0, 0.0), Base::toRadians(45.0));
        plm1->setValue(Base::Placement(pos1, rot1));
        plm2->setValue(Base::Placement(pos2, rot2));

        auto placementItem = makePropertyItem<Gui::PropertyEditor::PropertyPlacementItem>();
        placementItem->setPropertyName(QStringLiteral("Placement"));
        placementItem->setPropertyData({plm1, plm2});

        // Editing Position updates both positions while preserving each object's own rotation.
        const Base::Vector3d newPos(50.0, 60.0, 70.0);
        placementItem->setPosition(newPos);
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(plm1->getValue().getPosition().IsEqual(newPos, 1e-6));
        QVERIFY(plm1->getValue().getRotation().isSame(rot1, 1e-6));
        QVERIFY(plm2->getValue().getPosition().IsEqual(newPos, 1e-6));
        QVERIFY(plm2->getValue().getRotation().isSame(rot2, 1e-6));

        // Restore distinct positions, then edit Angle: each keeps its own position and axis.
        plm1->setValue(Base::Placement(pos1, rot1));
        plm2->setValue(Base::Placement(pos2, rot2));
        placementItem->setAngle(Base::Quantity(60.0, Base::Unit::Angle));
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(plm1->getValue().getPosition().IsEqual(pos1, 1e-6));
        QVERIFY(plm1->getValue().getRotation().isSame(
            Base::Rotation(Base::Vector3d(0.0, 0.0, 1.0), Base::toRadians(60.0)), 1e-6));
        QVERIFY(plm2->getValue().getPosition().IsEqual(pos2, 1e-6));
        QVERIFY(plm2->getValue().getRotation().isSame(
            Base::Rotation(Base::Vector3d(0.0, 1.0, 0.0), Base::toRadians(60.0)), 1e-6));

        // Restore distinct angles, then edit Axis: each keeps its own position and angle.
        plm1->setValue(Base::Placement(pos1, rot1));
        plm2->setValue(Base::Placement(pos2, rot2));
        placementItem->setAxis(Base::Vector3d(1.0, 0.0, 0.0));
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(plm1->getValue().getPosition().IsEqual(pos1, 1e-6));
        QVERIFY(plm1->getValue().getRotation().isSame(
            Base::Rotation(Base::Vector3d(1.0, 0.0, 0.0), Base::toRadians(30.0)), 1e-6));
        QVERIFY(plm2->getValue().getPosition().IsEqual(pos2, 1e-6));
        QVERIFY(plm2->getValue().getRotation().isSame(
            Base::Rotation(Base::Vector3d(1.0, 0.0, 0.0), Base::toRadians(45.0)), 1e-6));

        // Verify single-selection behavior remains intact.
        auto singleItem = makePropertyItem<Gui::PropertyEditor::PropertyPlacementItem>();
        singleItem->setPropertyName(QStringLiteral("Placement"));
        singleItem->setPropertyData({plm1});
        singleItem->setPosition(Base::Vector3d(1.0, 2.0, 3.0));
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(plm1->getValue().getPosition().IsEqual(Base::Vector3d(1.0, 2.0, 3.0), 1e-6));
        QVERIFY(plm1->getValue().getRotation().isSame(
            Base::Rotation(Base::Vector3d(1.0, 0.0, 0.0), Base::toRadians(30.0)), 1e-6));
        singleItem->setAngle(Base::Quantity(90.0, Base::Unit::Angle));
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(plm1->getValue().getRotation().isSame(
            Base::Rotation(Base::Vector3d(1.0, 0.0, 0.0), Base::toRadians(90.0)), 1e-6));
        singleItem->setAxis(Base::Vector3d(0.0, 0.0, 1.0));
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(plm1->getValue().getRotation().isSame(
            Base::Rotation(Base::Vector3d(0.0, 0.0, 1.0), Base::toRadians(90.0)), 1e-6));
    }

    void test_multiPlacementChildEditsPreserveOtherFields()  // NOLINT
    {
        App::DocumentInitFlags flags;
        flags.createView = false;
        auto& app = App::GetApplication();
        auto* doc = app.newDocument("MultiPlacementChildEdit", "testUser", flags);
        const auto closeDoc = qScopeGuard([&] {
            waitForDocumentLane(doc);
            app.closeDocument(doc->getName());
        });

        auto* obj1 = doc->addObject("App::VarSet", "Obj1");
        auto* obj2 = doc->addObject("App::VarSet", "Obj2");
        auto* plm1 = static_cast<App::PropertyPlacement*>(
            obj1->addDynamicProperty("App::PropertyPlacement", "Placement"));
        auto* plm2 = static_cast<App::PropertyPlacement*>(
            obj2->addDynamicProperty("App::PropertyPlacement", "Placement"));
        QVERIFY(plm1 != nullptr);
        QVERIFY(plm2 != nullptr);

        const Base::Vector3d pos1(10.0, 20.0, 30.0);
        const Base::Vector3d pos2(100.0, 200.0, 300.0);
        const Base::Rotation rot1(Base::Vector3d(0.0, 0.0, 1.0), Base::toRadians(30.0));
        const Base::Rotation rot2(Base::Vector3d(0.0, 1.0, 0.0), Base::toRadians(45.0));
        plm1->setValue(Base::Placement(pos1, rot1));
        plm2->setValue(Base::Placement(pos2, rot2));

        Gui::PropertyEditor::PropertyModel model(nullptr);
        model.buildUp({{"Placement", {plm1, plm2}}});
        const QModelIndex groupIdx = model.index(0, 0);
        const QModelIndex plmIdx = model.index(0, 0, groupIdx);
        const QModelIndex angleIdx = model.index(0, 1, plmIdx);
        const QModelIndex axisIdx = model.index(1, 0, plmIdx);
        const QModelIndex axisXIdx = model.index(0, 1, axisIdx);
        const QModelIndex posIdx = model.index(2, 0, plmIdx);
        const QModelIndex posXIdx = model.index(0, 1, posIdx);
        const QModelIndex posYIdx = model.index(1, 1, posIdx);
        const QModelIndex posZIdx = model.index(2, 1, posIdx);

        // Editing Placement -> Position -> x/y/z preserves each object's other coordinates & rotation.
        QVERIFY(model.setData(posXIdx, QVariant::fromValue(Base::Quantity(55.0, Base::Unit::Length)), Qt::EditRole));
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(plm1->getValue().getPosition().IsEqual(Base::Vector3d(55.0, 20.0, 30.0), 1e-6));
        QVERIFY(plm1->getValue().getRotation().isSame(rot1, 1e-6));
        QVERIFY(plm2->getValue().getPosition().IsEqual(Base::Vector3d(55.0, 200.0, 300.0), 1e-6));
        QVERIFY(plm2->getValue().getRotation().isSame(rot2, 1e-6));

        QVERIFY(model.setData(posYIdx, QVariant::fromValue(Base::Quantity(65.0, Base::Unit::Length)), Qt::EditRole));
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(plm1->getValue().getPosition().IsEqual(Base::Vector3d(55.0, 65.0, 30.0), 1e-6));
        QVERIFY(plm1->getValue().getRotation().isSame(rot1, 1e-6));
        QVERIFY(plm2->getValue().getPosition().IsEqual(Base::Vector3d(55.0, 65.0, 300.0), 1e-6));
        QVERIFY(plm2->getValue().getRotation().isSame(rot2, 1e-6));

        QVERIFY(model.setData(posZIdx, QVariant::fromValue(Base::Quantity(75.0, Base::Unit::Length)), Qt::EditRole));
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(plm1->getValue().getPosition().IsEqual(Base::Vector3d(55.0, 65.0, 75.0), 1e-6));
        QVERIFY(plm1->getValue().getRotation().isSame(rot1, 1e-6));
        QVERIFY(plm2->getValue().getPosition().IsEqual(Base::Vector3d(55.0, 65.0, 75.0), 1e-6));
        QVERIFY(plm2->getValue().getRotation().isSame(rot2, 1e-6));

        // Model property updates for the second object must not corrupt RotationHelper for the first.
        plm1->setValue(Base::Placement(pos1, rot1));
        plm2->setValue(Base::Placement(pos2, rot2));
        model.updateProperty(*plm1);
        model.updateProperty(*plm2);
        QVERIFY(model.setData(angleIdx, QVariant::fromValue(Base::Quantity(75.0, Base::Unit::Angle)), Qt::EditRole));
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(plm1->getValue().getPosition().IsEqual(pos1, 1e-6));
        QVERIFY(plm1->getValue().getRotation().isSame(
            Base::Rotation(Base::Vector3d(0.0, 0.0, 1.0), Base::toRadians(75.0)), 1e-6));
        QVERIFY(plm2->getValue().getPosition().IsEqual(pos2, 1e-6));
        QVERIFY(plm2->getValue().getRotation().isSame(
            Base::Rotation(Base::Vector3d(0.0, 1.0, 0.0), Base::toRadians(75.0)), 1e-6));

        // Editing Placement -> Axis -> x preserves each object's own axis y/z, angle, and position.
        plm1->setValue(Base::Placement(pos1, rot1));
        plm2->setValue(Base::Placement(pos2, rot2));
        model.updateProperty(*plm1);
        model.updateProperty(*plm2);
        QVERIFY(model.setData(axisXIdx, QVariant(1.0), Qt::EditRole));
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(plm1->getValue().getPosition().IsEqual(pos1, 1e-6));
        QVERIFY(plm1->getValue().getRotation().isSame(
            Base::Rotation(Base::Vector3d(1.0, 0.0, 1.0), Base::toRadians(30.0)), 1e-6));
        QVERIFY(plm2->getValue().getPosition().IsEqual(pos2, 1e-6));
        QVERIFY(plm2->getValue().getRotation().isSame(
            Base::Rotation(Base::Vector3d(1.0, 1.0, 0.0), Base::toRadians(45.0)), 1e-6));

        // Single-selection child edit via PropertyModel still works.
        Gui::PropertyEditor::PropertyModel singleModel(nullptr);
        singleModel.buildUp({{"Placement", {plm1}}});
        const QModelIndex sPlm = singleModel.index(0, 0, singleModel.index(0, 0));
        const QModelIndex sPosX = singleModel.index(0, 1, singleModel.index(2, 0, sPlm));
        const QModelIndex sAxisY = singleModel.index(1, 1, singleModel.index(1, 0, sPlm));
        QVERIFY(singleModel.setData(sPosX, QVariant::fromValue(Base::Quantity(12.0, Base::Unit::Length)), Qt::EditRole));
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(plm1->getValue().getPosition().IsEqual(Base::Vector3d(12.0, 20.0, 30.0), 1e-6));
        QVERIFY(singleModel.setData(sAxisY, QVariant(2.0), Qt::EditRole));
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(plm1->getValue().getRotation().isSame(
            Base::Rotation(Base::Vector3d(1.0, 2.0, 1.0), Base::toRadians(30.0)), 1e-6));
    }

    void test_multiVectorDistanceEditPreservesOtherComponents()  // NOLINT
    {
        App::DocumentInitFlags flags;
        flags.createView = false;
        auto& app = App::GetApplication();
        auto* doc = app.newDocument("MultiVectorDistanceEdit", "testUser", flags);
        const auto closeDoc = qScopeGuard([&] {
            waitForDocumentLane(doc);
            app.closeDocument(doc->getName());
        });

        auto* obj1 = doc->addObject("App::VarSet", "Obj1");
        auto* obj2 = doc->addObject("App::VarSet", "Obj2");
        auto* vec1 = static_cast<App::PropertyVector*>(
            obj1->addDynamicProperty("App::PropertyVectorDistance", "Offset"));
        auto* vec2 = static_cast<App::PropertyVector*>(
            obj2->addDynamicProperty("App::PropertyVectorDistance", "Offset"));
        QVERIFY(vec1 != nullptr);
        QVERIFY(vec2 != nullptr);

        vec1->setValue(Base::Vector3d(1.0, 2.0, 3.0));
        vec2->setValue(Base::Vector3d(10.0, 20.0, 30.0));

        std::unique_ptr<Gui::PropertyEditor::PropertyVectorDistanceItem> vecItem(
            static_cast<Gui::PropertyEditor::PropertyVectorDistanceItem*>(
                Gui::PropertyEditor::PropertyVectorDistanceItem::create()));
        vecItem->setPropertyName(QStringLiteral("Offset"));
        vecItem->setPropertyData({vec1, vec2});

        vecItem->setX(Base::Quantity(50.0, Base::Unit::Length));
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(vec1->getValue().IsEqual(Base::Vector3d(50.0, 2.0, 3.0), 1e-6));
        QVERIFY(vec2->getValue().IsEqual(Base::Vector3d(50.0, 20.0, 30.0), 1e-6));

        vecItem->setY(Base::Quantity(60.0, Base::Unit::Length));
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(vec1->getValue().IsEqual(Base::Vector3d(50.0, 60.0, 3.0), 1e-6));
        QVERIFY(vec2->getValue().IsEqual(Base::Vector3d(50.0, 60.0, 30.0), 1e-6));

        vecItem->setZ(Base::Quantity(70.0, Base::Unit::Length));
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(vec1->getValue().IsEqual(Base::Vector3d(50.0, 60.0, 70.0), 1e-6));
        QVERIFY(vec2->getValue().IsEqual(Base::Vector3d(50.0, 60.0, 70.0), 1e-6));

        // Single-selection path remains intact.
        vec1->setValue(Base::Vector3d(4.0, 5.0, 6.0));
        std::unique_ptr<Gui::PropertyEditor::PropertyVectorDistanceItem> singleItem(
            static_cast<Gui::PropertyEditor::PropertyVectorDistanceItem*>(
                Gui::PropertyEditor::PropertyVectorDistanceItem::create()));
        singleItem->setPropertyName(QStringLiteral("Offset"));
        singleItem->setPropertyData({vec1});
        singleItem->setY(Base::Quantity(15.0, Base::Unit::Length));
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(vec1->getValue().IsEqual(Base::Vector3d(4.0, 15.0, 6.0), 1e-6));
    }

    void test_multiVectorEditPreservesOtherComponents()  // NOLINT
    {
        App::DocumentInitFlags flags;
        flags.createView = false;
        auto& app = App::GetApplication();
        auto* doc = app.newDocument("MultiVectorEdit", "testUser", flags);
        const auto closeDoc = qScopeGuard([&] {
            waitForDocumentLane(doc);
            app.closeDocument(doc->getName());
        });

        auto* obj1 = doc->addObject("App::VarSet", "Obj1");
        auto* obj2 = doc->addObject("App::VarSet", "Obj2");
        auto* vec1 = static_cast<App::PropertyVector*>(
            obj1->addDynamicProperty("App::PropertyVector", "Dir"));
        auto* vec2 = static_cast<App::PropertyVector*>(
            obj2->addDynamicProperty("App::PropertyVector", "Dir"));
        QVERIFY(vec1 != nullptr);
        QVERIFY(vec2 != nullptr);

        vec1->setValue(Base::Vector3d(1.0, 2.0, 3.0));
        vec2->setValue(Base::Vector3d(10.0, 20.0, 30.0));

        std::unique_ptr<Gui::PropertyEditor::PropertyVectorItem> vecItem(
            static_cast<Gui::PropertyEditor::PropertyVectorItem*>(
                Gui::PropertyEditor::PropertyVectorItem::create()));
        vecItem->setPropertyName(QStringLiteral("Dir"));
        vecItem->setPropertyData({vec1, vec2});

        vecItem->setX(5.0);
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(vec1->getValue().IsEqual(Base::Vector3d(5.0, 2.0, 3.0), 1e-6));
        QVERIFY(vec2->getValue().IsEqual(Base::Vector3d(5.0, 20.0, 30.0), 1e-6));

        vecItem->setY(6.0);
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(vec1->getValue().IsEqual(Base::Vector3d(5.0, 6.0, 3.0), 1e-6));
        QVERIFY(vec2->getValue().IsEqual(Base::Vector3d(5.0, 6.0, 30.0), 1e-6));

        vecItem->setZ(7.0);
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(vec1->getValue().IsEqual(Base::Vector3d(5.0, 6.0, 7.0), 1e-6));
        QVERIFY(vec2->getValue().IsEqual(Base::Vector3d(5.0, 6.0, 7.0), 1e-6));

        // Single-selection path remains intact.
        vec1->setValue(Base::Vector3d(8.0, 9.0, 10.0));
        std::unique_ptr<Gui::PropertyEditor::PropertyVectorItem> singleItem(
            static_cast<Gui::PropertyEditor::PropertyVectorItem*>(
                Gui::PropertyEditor::PropertyVectorItem::create()));
        singleItem->setPropertyName(QStringLiteral("Dir"));
        singleItem->setPropertyData({vec1});
        singleItem->setZ(11.0);
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(vec1->getValue().IsEqual(Base::Vector3d(8.0, 9.0, 11.0), 1e-6));
    }

    void test_multiRotationEditPreservesOtherFields()  // NOLINT
    {
        App::DocumentInitFlags flags;
        flags.createView = false;
        auto& app = App::GetApplication();
        auto* doc = app.newDocument("MultiRotationEdit", "testUser", flags);
        const auto closeDoc = qScopeGuard([&] {
            waitForDocumentLane(doc);
            app.closeDocument(doc->getName());
        });

        auto* obj1 = doc->addObject("App::VarSet", "Obj1");
        auto* obj2 = doc->addObject("App::VarSet", "Obj2");
        auto* rotProp1 = static_cast<App::PropertyRotation*>(
            obj1->addDynamicProperty("App::PropertyRotation", "Rot"));
        auto* rotProp2 = static_cast<App::PropertyRotation*>(
            obj2->addDynamicProperty("App::PropertyRotation", "Rot"));
        QVERIFY(rotProp1 != nullptr);
        QVERIFY(rotProp2 != nullptr);

        const Base::Rotation rot1(Base::Vector3d(0.0, 0.0, 1.0), Base::toRadians(30.0));
        const Base::Rotation rot2(Base::Vector3d(0.0, 1.0, 0.0), Base::toRadians(45.0));
        rotProp1->setValue(rot1);
        rotProp2->setValue(rot2);

        Gui::PropertyEditor::PropertyModel model(nullptr);
        model.buildUp({{"Rot", {rotProp1, rotProp2}}});
        const QModelIndex rotIdx = model.index(0, 0, model.index(0, 0));
        const QModelIndex angleIdx = model.index(0, 1, rotIdx);
        const QModelIndex axisXIdx = model.index(0, 1, model.index(1, 0, rotIdx));

        auto* rotItem = static_cast<Gui::PropertyEditor::PropertyRotationItem*>(
            rotIdx.internalPointer());
        QVERIFY(rotItem != nullptr);

        // Editing Angle preserves each property's own axis.
        QVERIFY(model.setData(angleIdx, QVariant::fromValue(Base::Quantity(60.0, Base::Unit::Angle)), Qt::EditRole));
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(rotProp1->getValue().isSame(
            Base::Rotation(Base::Vector3d(0.0, 0.0, 1.0), Base::toRadians(60.0)), 1e-6));
        QVERIFY(rotProp2->getValue().isSame(
            Base::Rotation(Base::Vector3d(0.0, 1.0, 0.0), Base::toRadians(60.0)), 1e-6));

        // Restore distinct angles, updateProperty for both, then edit Axis -> x.
        rotProp1->setValue(rot1);
        rotProp2->setValue(rot2);
        model.updateProperty(*rotProp1);
        model.updateProperty(*rotProp2);
        QVERIFY(model.setData(axisXIdx, QVariant(1.0), Qt::EditRole));
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(rotProp1->getValue().isSame(
            Base::Rotation(Base::Vector3d(1.0, 0.0, 1.0), Base::toRadians(30.0)), 1e-6));
        QVERIFY(rotProp2->getValue().isSame(
            Base::Rotation(Base::Vector3d(1.0, 1.0, 0.0), Base::toRadians(45.0)), 1e-6));

        // Direct setAxis preserves each property's own angle.
        rotProp1->setValue(rot1);
        rotProp2->setValue(rot2);
        model.updateProperty(*rotProp1);
        model.updateProperty(*rotProp2);
        rotItem->setAxis(Base::Vector3d(1.0, 0.0, 0.0));
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(rotProp1->getValue().isSame(
            Base::Rotation(Base::Vector3d(1.0, 0.0, 0.0), Base::toRadians(30.0)), 1e-6));
        QVERIFY(rotProp2->getValue().isSame(
            Base::Rotation(Base::Vector3d(1.0, 0.0, 0.0), Base::toRadians(45.0)), 1e-6));

        // Single-selection rotation edit (including Axis child) remains intact.
        Gui::PropertyEditor::PropertyModel singleModel(nullptr);
        singleModel.buildUp({{"Rot", {rotProp1}}});
        const QModelIndex sRot = singleModel.index(0, 0, singleModel.index(0, 0));
        const QModelIndex sAngle = singleModel.index(0, 1, sRot);
        const QModelIndex sAxisY = singleModel.index(1, 1, singleModel.index(1, 0, sRot));
        QVERIFY(singleModel.setData(sAngle, QVariant::fromValue(Base::Quantity(90.0, Base::Unit::Angle)), Qt::EditRole));
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(rotProp1->getValue().isSame(
            Base::Rotation(Base::Vector3d(1.0, 0.0, 0.0), Base::toRadians(90.0)), 1e-6));
        QVERIFY(singleModel.setData(sAxisY, QVariant(1.0), Qt::EditRole));
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(rotProp1->getValue().isSame(
            Base::Rotation(Base::Vector3d(1.0, 1.0, 0.0), Base::toRadians(90.0)), 1e-6));
        auto singleItem = makePropertyItem<Gui::PropertyEditor::PropertyRotationItem>();
        singleItem->setPropertyName(QStringLiteral("Rot"));
        singleItem->setPropertyData({rotProp1});
        singleItem->setAxis(Base::Vector3d(0.0, 0.0, 1.0));
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(rotProp1->getValue().isSame(
            Base::Rotation(Base::Vector3d(0.0, 0.0, 1.0), Base::toRadians(90.0)), 1e-6));
    }

    void test_multiMatrixEditPreservesOtherEntries()  // NOLINT
    {
        App::DocumentInitFlags flags;
        flags.createView = false;
        auto& app = App::GetApplication();
        auto* doc = app.newDocument("MultiMatrixEdit", "testUser", flags);
        const auto closeDoc = qScopeGuard([&] {
            waitForDocumentLane(doc);
            app.closeDocument(doc->getName());
        });

        auto* obj1 = doc->addObject("App::VarSet", "Obj1");
        auto* obj2 = doc->addObject("App::VarSet", "Obj2");
        auto* matProp1 = static_cast<App::PropertyMatrix*>(
            obj1->addDynamicProperty("App::PropertyMatrix", "Mat"));
        auto* matProp2 = static_cast<App::PropertyMatrix*>(
            obj2->addDynamicProperty("App::PropertyMatrix", "Mat"));
        QVERIFY(matProp1 != nullptr);
        QVERIFY(matProp2 != nullptr);

        Base::Matrix4D base1(
            1.0, 2.0, 3.0, 4.0,
            5.0, 6.0, 7.0, 8.0,
            9.0, 10.0, 11.0, 12.0,
            13.0, 14.0, 15.0, 16.0);
        Base::Matrix4D base2(
            101.0, 102.0, 103.0, 104.0,
            105.0, 106.0, 107.0, 108.0,
            109.0, 110.0, 111.0, 112.0,
            113.0, 114.0, 115.0, 116.0);
        matProp1->setValue(base1);
        matProp2->setValue(base2);

        std::unique_ptr<Gui::PropertyEditor::PropertyMatrixItem> matItem(
            static_cast<Gui::PropertyEditor::PropertyMatrixItem*>(
                Gui::PropertyEditor::PropertyMatrixItem::create()));
        matItem->setPropertyName(QStringLiteral("Mat"));
        matItem->setPropertyData({matProp1, matProp2});

        for (unsigned short row = 0; row < 4; ++row) {
            for (unsigned short col = 0; col < 4; ++col) {
                matProp1->setValue(base1);
                matProp2->setValue(base2);
                const QByteArray propName = QByteArray("A")
                    + QByteArray::number(row + 1) + QByteArray::number(col + 1);
                const double edited = 500.0 + row * 10.0 + col;
                QVERIFY(matItem->setProperty(propName.constData(), edited));
                QVERIFY(waitForDocumentLane(doc));

                Base::Matrix4D expected1 = base1;
                Base::Matrix4D expected2 = base2;
                expected1[row][col] = edited;
                expected2[row][col] = edited;
                for (unsigned short r = 0; r < 4; ++r) {
                    for (unsigned short c = 0; c < 4; ++c) {
                        QCOMPARE(matProp1->getValue()[r][c], expected1[r][c]);
                        QCOMPARE(matProp2->getValue()[r][c], expected2[r][c]);
                    }
                }
            }
        }

        // Single-selection matrix edit remains intact.
        matProp1->setValue(base1);
        std::unique_ptr<Gui::PropertyEditor::PropertyMatrixItem> singleItem(
            static_cast<Gui::PropertyEditor::PropertyMatrixItem*>(
                Gui::PropertyEditor::PropertyMatrixItem::create()));
        singleItem->setPropertyName(QStringLiteral("Mat"));
        singleItem->setPropertyData({matProp1});
        singleItem->setA14(99.0);
        QVERIFY(waitForDocumentLane(doc));
        QCOMPARE(matProp1->getValue()[0][3], 99.0);
        QCOMPARE(matProp1->getValue()[1][2], base1[1][2]);
    }

    void test_multiMaterialEditPreservesOtherFields()  // NOLINT
    {
        App::DocumentInitFlags flags;
        flags.createView = false;
        auto& app = App::GetApplication();
        auto* doc = app.newDocument("MultiMaterialEdit", "testUser", flags);
        const auto closeDoc = qScopeGuard([&] {
            waitForDocumentLane(doc);
            app.closeDocument(doc->getName());
        });

        auto* obj1 = doc->addObject("App::VarSet", "Obj1");
        auto* obj2 = doc->addObject("App::VarSet", "Obj2");
        auto* matProp1 = static_cast<App::PropertyMaterial*>(
            obj1->addDynamicProperty("App::PropertyMaterial", "Mat"));
        auto* matProp2 = static_cast<App::PropertyMaterial*>(
            obj2->addDynamicProperty("App::PropertyMaterial", "Mat"));
        QVERIFY(matProp1 != nullptr);
        QVERIFY(matProp2 != nullptr);

        auto makeMaterial = [](QColor diff, QColor amb, QColor spec, QColor emi, float shi, float tra) {
            App::Material m;
            m.diffuseColor.setValue<QColor>(diff);
            m.ambientColor.setValue<QColor>(amb);
            m.specularColor.setValue<QColor>(spec);
            m.emissiveColor.setValue<QColor>(emi);
            m.shininess = shi;
            m.transparency = tra;
            return m;
        };

        const App::Material base1 = makeMaterial(
            QColor(10, 20, 30), QColor(40, 50, 60), QColor(70, 80, 90), QColor(11, 22, 33), 0.2f, 0.1f);
        const App::Material base2 = makeMaterial(
            QColor(110, 120, 130), QColor(140, 150, 160), QColor(170, 180, 190), QColor(44, 55, 66), 0.8f, 0.5f);
        matProp1->setValue(base1);
        matProp2->setValue(base2);

        auto matItem = makePropertyItem<Gui::PropertyEditor::PropertyMaterialItem>();
        matItem->setPropertyName(QStringLiteral("Mat"));
        matItem->setPropertyData({matProp1, matProp2});

        const QColor newDiff(200, 10, 20);
        matItem->setDiffuseColor(newDiff);
        QVERIFY(waitForDocumentLane(doc));
        QCOMPARE(matProp1->getValue().diffuseColor.asValue<QColor>(), newDiff);
        QCOMPARE(matProp2->getValue().diffuseColor.asValue<QColor>(), newDiff);
        QCOMPARE(matProp2->getValue().ambientColor.asValue<QColor>(), QColor(140, 150, 160));
        QVERIFY(std::fabs(matProp2->getValue().transparency - 0.5f) < 1e-4f);

        const QColor newAmb(15, 25, 35);
        matItem->setAmbientColor(newAmb);
        QVERIFY(waitForDocumentLane(doc));
        QCOMPARE(matProp1->getValue().ambientColor.asValue<QColor>(), newAmb);
        QCOMPARE(matProp2->getValue().ambientColor.asValue<QColor>(), newAmb);
        QCOMPARE(matProp2->getValue().specularColor.asValue<QColor>(), QColor(170, 180, 190));

        const QColor newSpec(210, 220, 230);
        matItem->setSpecularColor(newSpec);
        QVERIFY(waitForDocumentLane(doc));
        QCOMPARE(matProp1->getValue().specularColor.asValue<QColor>(), newSpec);
        QCOMPARE(matProp2->getValue().specularColor.asValue<QColor>(), newSpec);
        QCOMPARE(matProp2->getValue().emissiveColor.asValue<QColor>(), QColor(44, 55, 66));

        const QColor newEmi(5, 15, 25);
        matItem->setEmissiveColor(newEmi);
        QVERIFY(waitForDocumentLane(doc));
        QCOMPARE(matProp1->getValue().emissiveColor.asValue<QColor>(), newEmi);
        QCOMPARE(matProp2->getValue().emissiveColor.asValue<QColor>(), newEmi);
        QVERIFY(std::fabs(matProp2->getValue().shininess - 0.8f) < 1e-4f);

        matItem->setShininess(65);
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(std::fabs(matProp1->getValue().shininess - 0.65f) < 1e-4f);
        QVERIFY(std::fabs(matProp2->getValue().shininess - 0.65f) < 1e-4f);
        QVERIFY(std::fabs(matProp1->getValue().transparency - 0.1f) < 1e-4f);
        QVERIFY(std::fabs(matProp2->getValue().transparency - 0.5f) < 1e-4f);

        matItem->setTransparency(35);
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(std::fabs(matProp1->getValue().transparency - 0.35f) < 1e-4f);
        QVERIFY(std::fabs(matProp2->getValue().transparency - 0.35f) < 1e-4f);

        // Single-selection material edit remains intact.
        matProp1->setValue(base1);
        auto singleItem = makePropertyItem<Gui::PropertyEditor::PropertyMaterialItem>();
        singleItem->setPropertyName(QStringLiteral("Mat"));
        singleItem->setPropertyData({matProp1});
        singleItem->setTransparency(25);
        QVERIFY(waitForDocumentLane(doc));
        QVERIFY(std::fabs(matProp1->getValue().transparency - 0.25f) < 1e-4f);
        QCOMPARE(matProp1->getValue().diffuseColor.asValue<QColor>(), QColor(10, 20, 30));
    }

private:
    std::unique_ptr<Gui::PropertyEditor::PropertyItem> item;
};

// NOLINTEND(readability-magic-numbers)

QTEST_MAIN(testPropertyItem)

#include "PropertyItem.moc"
