// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRep_Builder.hxx>
#include <TopoDS_Compound.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <gp_Pln.hxx>
#include <Base/Console.h>
#include <BRepBuilderAPI_NurbsConvert.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include "PartTestHelpers.h"
#include <Mod/Part/App/TopoShape.h>
#include <Mod/Part/App/TopoShapeOpCode.h>
#include "src/App/InitApplication.h"


namespace Part::Internal
{

class TopoShapeTestAccess
{
public:
    static void nullify(TopoShape& shape)
    {
        shape._Shape.Nullify();
    }
    static void orientation(TopoShape& shape, TopAbs_Orientation orient)
    {
        shape._Shape.Orientation(orient);
    }
    static void reverse(TopoShape& shape)
    {
        shape._Shape.Reverse();
    }
    static void complement(TopoShape& shape)
    {
        shape._Shape.Complement();
    }
    static void compose(TopoShape& shape, TopAbs_Orientation orient)
    {
        shape._Shape.Compose(orient);
    }
    static void emptyCopy(TopoShape& shape)
    {
        shape._Shape.EmptyCopy();
    }
    static void tShape(TopoShape& shape, const Handle(TopoDS_TShape)& tShape)
    {
        shape._Shape.TShape(tShape);
    }
    static void mapSubElementForShape(TopoShape& shape, const TopoShape& other, const char* op)
    {
        shape.mapSubElementForShape(other, op);
    }
};

}  // namespace Part::Internal


class TopoShapeTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        Base::Interpreter().runString("import Part");
        _docName = App::GetApplication().getUniqueDocumentName("test");
        App::GetApplication().newDocument(_docName.c_str(), "testUser");
        _hasher = Base::Reference<App::StringHasher>(new App::StringHasher);
        ASSERT_EQ(_hasher.getRefCount(), 1);
    }

    void TearDown() override
    {
        App::GetApplication().closeDocument(_docName.c_str());
    }


private:
    std::string _docName;
    Data::ElementIDRefs _sid;
    App::StringHasherRef _hasher;
};

TEST_F(TopoShapeTest, shellSewingReportsOnlyActualSewing)
{
    struct Log final: Base::ILogger
    {
        int sewingMessages = 0;
        void sendLog(const std::string&, const std::string& message, Base::LogStyle level,
                     Base::IntendedRecipient, Base::ContentType) override
        {
            if (level == Base::LogStyle::Log
                && message.find("Part: sewing an invalid shell") != std::string::npos) {
                ++sewingMessages;
            }
        }
        const char* name() override { return "ShellSewingTest"; }
    } log;
    Base::Console().attachObserver(&log);
    struct Detach
    {
        Base::ILogger* log;
        ~Detach() { Base::Console().detachObserver(log); }
    } detach {&log};

    const gp_Pln plane(gp_Pnt(0, 0, 0), gp_Dir(0, 0, 1));
    const std::vector<Part::TopoShape> faces {
        Part::TopoShape(BRepBuilderAPI_MakeFace(plane, 0, 10, 0, 10).Face()),
        Part::TopoShape(BRepBuilderAPI_MakeFace(plane, 10, 20, 0, 10).Face()),
    };
    Part::TopoShape sewn;
    sewn.makeElementShellFromFaces(faces);
    EXPECT_EQ(sewn.countSubShapes(TopAbs_EDGE), 7U);
    EXPECT_EQ(log.sewingMessages, 1);
    Part::TopoShape unsewn;
    unsewn.makeElementShellFromFaces(faces, nullptr, Part::ElementMapPolicy::Propagate, false);
    EXPECT_EQ(unsewn.countSubShapes(TopAbs_EDGE), 8U);
    EXPECT_EQ(log.sewingMessages, 1);

    BRep_Builder builder;
    TopoDS_Compound compound;
    builder.MakeCompound(compound);
    for (const auto& face : faces) {
        builder.Add(compound, face.getShape());
    }
    Part::TopoShape source(compound);
    Part::TopoShape legacy(source.makeShell(compound));
    EXPECT_EQ(legacy.countSubShapes(TopAbs_EDGE), 7U);
    EXPECT_EQ(log.sewingMessages, 2);
    Part::TopoShape mapped(compound);
    mapped.makeElementShell();
    EXPECT_EQ(mapped.countSubShapes(TopAbs_EDGE), 7U);
    EXPECT_EQ(log.sewingMessages, 3);
    Part::TopoShape opcode;
    opcode.makeElementBoolean(Part::OpCodes::Shell, faces);
    EXPECT_EQ(opcode.countSubShapes(TopAbs_EDGE), 7U);
    EXPECT_EQ(log.sewingMessages, 4);
    Part::TopoShape dropped;
    dropped.makeElementBoolean(
        Part::OpCodes::Shell, faces, nullptr, -1.0, Part::ElementMapPolicy::Drop);
    EXPECT_EQ(dropped.countSubShapes(TopAbs_EDGE), 7U);
    EXPECT_EQ(log.sewingMessages, 5);

    const auto box = BRepPrimAPI_MakeBox(10, 10, 10).Shape();
    std::vector<TopoDS_Shape> boxFaces;
    for (TopExp_Explorer it(box, TopAbs_FACE); it.More(); it.Next()) {
        boxFaces.push_back(it.Current());
    }
    ASSERT_GE(boxFaces.size(), 2U);
    TopTools_IndexedMapOfShape firstEdges;
    TopExp::MapShapes(boxFaces.front(), TopAbs_EDGE, firstEdges);
    const TopoDS_Shape* adjacent = nullptr;
    for (std::size_t i = 1; i < boxFaces.size() && !adjacent; ++i) {
        for (TopExp_Explorer it(boxFaces[i], TopAbs_EDGE); it.More(); it.Next()) {
            if (firstEdges.Contains(it.Current())) {
                adjacent = &boxFaces[i];
                break;
            }
        }
    }
    ASSERT_NE(adjacent, nullptr);
    Part::TopoShape shared;
    shared.makeElementShellFromFaces({Part::TopoShape(boxFaces.front()), Part::TopoShape(*adjacent)});
    EXPECT_EQ(shared.countSubShapes(TopAbs_EDGE), 7U);
    EXPECT_EQ(log.sewingMessages, 5);
}

// clang-format off
TEST_F(TopoShapeTest, TestElementTypeFace1)
{
    EXPECT_EQ(Part::TopoShape::getElementTypeAndIndex("Face1"),
              std::make_pair(std::string("Face"), 1UL));
}

TEST_F(TopoShapeTest, TestElementTypeEdge12)
{
    EXPECT_EQ(Part::TopoShape::getElementTypeAndIndex("Edge12"),
              std::make_pair(std::string("Edge"), 12UL));
}

TEST_F(TopoShapeTest, TestElementTypeVertex3)
{
    EXPECT_EQ(Part::TopoShape::getElementTypeAndIndex("Vertex3"),
              std::make_pair(std::string("Vertex"), 3UL));
}

TEST_F(TopoShapeTest, TestElementTypeFacer)
{
    EXPECT_EQ(Part::TopoShape::getElementTypeAndIndex("Facer"),
              std::make_pair(std::string(), 0UL));
}

TEST_F(TopoShapeTest, TestElementTypeVertex)
{
    EXPECT_EQ(Part::TopoShape::getElementTypeAndIndex("Vertex"),
              std::make_pair(std::string(), 0UL));
}

TEST_F(TopoShapeTest, TestElementTypeEmpty)
{
    EXPECT_EQ(Part::TopoShape::getElementTypeAndIndex(""),
              std::make_pair(std::string(), 0UL));
}

TEST_F(TopoShapeTest, TestElementTypeNull)
{
    EXPECT_EQ(Part::TopoShape::getElementTypeAndIndex(nullptr),
              std::make_pair(std::string(), 0UL));
}

TEST_F(TopoShapeTest, TestElementTypeWithHash)
{
    EXPECT_EQ(Part::TopoShape::getElementTypeAndIndex(";#7:1;:G0;XTR;:H11a6:8,F.Face3"),
              std::make_pair(std::string("Face"), 3UL));
}

TEST_F(TopoShapeTest, TestElementTypeWithSubelements)
{
    EXPECT_EQ(Part::TopoShape::getElementTypeAndIndex("Part.Body.Pad.Face3"),
              std::make_pair(std::string(), 0UL));
}

TEST_F(TopoShapeTest, TestElementTypeNonMatching)
{
    for (std::array elements = {"Face0", "Face01", "XFace3", "Face3extra"};
         const auto& element : elements) {
        EXPECT_EQ(Part::TopoShape::getElementTypeAndIndex(element),
                  std::make_pair(std::string(), 0UL));
    }
}

TEST_F(TopoShapeTest, TestTypeFace1)
{
    EXPECT_EQ(Part::TopoShape::getTypeAndIndex("Face1"),
              std::make_pair(std::string("Face"), 1UL));
}

TEST_F(TopoShapeTest, TestTypeEdge12)
{
    EXPECT_EQ(Part::TopoShape::getTypeAndIndex("Edge12"),
              std::make_pair(std::string("Edge"), 12UL));
}

TEST_F(TopoShapeTest, TestTypeVertex3)
{
    EXPECT_EQ(Part::TopoShape::getTypeAndIndex("Vertex3"),
              std::make_pair(std::string("Vertex"), 3UL));
}

TEST_F(TopoShapeTest, TestTypeFacer)
{
    EXPECT_EQ(Part::TopoShape::getTypeAndIndex("Facer"),
              std::make_pair(std::string("Facer"), 0UL));
}

TEST_F(TopoShapeTest, TestTypeVertex)
{
    EXPECT_EQ(Part::TopoShape::getTypeAndIndex("Vertex"),
              std::make_pair(std::string("Vertex"), 0UL));
}

TEST_F(TopoShapeTest, TestTypeEmpty)
{
    EXPECT_EQ(Part::TopoShape::getTypeAndIndex(""),
              std::make_pair(std::string(), 0UL));
}

TEST_F(TopoShapeTest, TestTypeNull)
{
    EXPECT_EQ(Part::TopoShape::getTypeAndIndex(nullptr),
              std::make_pair(std::string(), 0UL));
}

TEST_F(TopoShapeTest, TestGetSubshape)
{
    // Arrange
    auto [cube1, cube2] = PartTestHelpers::CreateTwoTopoShapeCubes();
    // Act
    auto face = cube1.getSubShape("Face2");
    auto vertex = cube2.getSubShape(TopAbs_VERTEX,2);
    auto silentFail = cube1.getSubShape("NotThere", true);
    // Assert
    EXPECT_EQ(face.ShapeType(), TopAbs_FACE);
    EXPECT_EQ(vertex.ShapeType(), TopAbs_VERTEX);
    EXPECT_TRUE(silentFail.IsNull());
    EXPECT_THROW(cube1.getSubShape("Face7"), Base::IndexError);          // Out of range
    EXPECT_THROW(cube1.getSubShape("WOOHOO", false), Base::ValueError);  // Invalid
}

TEST_F(TopoShapeTest, pythonOccConversionsResolveTopoDS)
{
    EXPECT_NO_THROW(Base::Interpreter().runString(R"PY(
def checkPythonOccImports():
    import sys
    from types import ModuleType
    from unittest.mock import patch
    import Part

    # Stand-ins exercise imports without requiring PythonOCC. SWIG can only
    # report an unregistered type after the correct module has been imported.
    conversions = ((Part.__toPythonOCC__, Part.Shape()),
                   (Part.__fromPythonOCC__, object()))
    package = ModuleType("OCC")
    package.__path__ = []
    core = ModuleType("OCC.Core")
    core.__path__ = []
    for name, parent in (("OCC.Core.TopoDS", core), ("OCC.TopoDS", core), ("OCC.TopoDS", None)):
        modules = {"OCC": package, "OCC.Core": parent, "OCC.Core.TopoDS": None, "OCC.TopoDS": None}
        modules[name] = ModuleType(name)
        with patch.dict(sys.modules, modules):
            for convert, arg in conversions:
                try:
                    convert(arg)
                except Part.OCCError as error:
                    assert "SWIG" in str(error) or "type information" in str(error), error
                else:
                    raise AssertionError("Expected an unregistered SWIG type")

    class BrokenDependency:
        def find_spec(self, fullname, path, target=None):
            if fullname == "OCC.Core.TopoDS":
                raise failure

    with patch.dict(sys.modules, {"OCC": package, "OCC.Core": core,
                                  "OCC.TopoDS": ModuleType("OCC.TopoDS")}):
        sys.modules.pop("OCC.Core.TopoDS", None)
        with patch.object(sys, "meta_path", [BrokenDependency(), *sys.meta_path]):
            for failure in (ModuleNotFoundError("missing dependency", name="dependency"),
                            ModuleNotFoundError("missing dependency"), ImportError("bad module")):
                for convert, arg in conversions:
                    try:
                        convert(arg)
                    except ImportError as error:
                        assert error is failure, error
                    else:
                        raise AssertionError("Import error was masked")
checkPythonOccImports()
)PY"));
}

TEST_F(TopoShapeTest, distToShapeReportsDistanceAndEverySolution)
{
    // Two unit cubes that are three apart along x: the facing faces are parallel,
    // so each of their four corners is a solution. The function frees the shapes when
    // it returns; as global variables they would stay until the process ends.
    EXPECT_NO_THROW(Base::Interpreter().runString(
        "def checkDistToShape():\n"
        "    import FreeCAD, Part\n"
        "    near = Part.makeBox(1, 1, 1)\n"
        "    far = Part.makeBox(1, 1, 1, FreeCAD.Vector(4, 0, 0))\n"
        "    distance, points, info = near.distToShape(far)\n"
        "    assert abs(distance - 3) < 1e-7, distance\n"
        "    assert len(points) == len(info) == 4, points\n"
        "    assert all(a.x == 1 and b.x == 4 for a, b in points), points\n"
        "checkDistToShape()\n"));
}

// clang-format on


TEST_F(TopoShapeTest, ShapeProtectorMutatorsRefreshCache)
{
    const TopoDS_Shape box = BRepPrimAPI_MakeBox(1.0, 1.0, 1.0).Shape();
    using Access = Part::Internal::TopoShapeTestAccess;

    Part::TopoShape nullShape;
    Access::nullify(nullShape);
    EXPECT_TRUE(nullShape.isNull());

    Part::TopoShape shape(box);
    shape.getSubTopoShapes(TopAbs_FACE);
    Access::nullify(shape);
    EXPECT_FALSE(shape.isNull());

    Part::TopoShape oriented(box);
    Access::orientation(oriented, TopAbs_REVERSED);
    EXPECT_EQ(oriented.getShape().Orientation(), TopAbs_REVERSED);

    Part::TopoShape reversed(box);
    reversed.getSubTopoShapes(TopAbs_FACE);
    Access::reverse(reversed);
    EXPECT_EQ(reversed.getShape().Orientation(), TopAbs_REVERSED);

    Part::TopoShape complemented(box);
    Access::complement(complemented);
    EXPECT_EQ(complemented.getShape().Orientation(), TopAbs_REVERSED);

    Part::TopoShape composed(box);
    Access::compose(composed, TopAbs_REVERSED);
    EXPECT_EQ(composed.getShape().Orientation(), TopAbs_REVERSED);

    Part::TopoShape empty(box);
    const Handle(TopoDS_TShape) originalTShape = empty.getShape().TShape();
    Access::emptyCopy(empty);
    EXPECT_FALSE(empty.isNull());
    EXPECT_NE(empty.getShape().TShape(), originalTShape);

    Part::TopoShape replaced(box);
    const Handle(TopoDS_TShape) replacement =
        BRepPrimAPI_MakeBox(2.0, 2.0, 2.0).Shape().TShape();
    Access::tShape(replaced, replacement);
    EXPECT_EQ(replaced.getShape().TShape(), replacement);
}

TEST_F(TopoShapeTest, mapSubElementForShapeRefreshesCache)
{
    const TopoDS_Shape box = BRepPrimAPI_MakeBox(1.0, 1.0, 1.0).Shape();
    Part::TopoShape target(box, 1L);
    Part::TopoShape other(box, 2L);

    Part::Internal::TopoShapeTestAccess::mapSubElementForShape(target, other, "Map");

    EXPECT_GT(target.getElementMap().size(), 0U);
}

TEST_F(TopoShapeTest, RationalCylinderCenterOfGravity)
{
    const TopoDS_Shape cylinder = BRepPrimAPI_MakeCylinder(10.0, 20.0).Shape();
    const Part::TopoShape analytic(cylinder);
    const Part::TopoShape nurbs(BRepBuilderAPI_NurbsConvert(cylinder).Shape());
    Base::Vector3d center;
    Base::Vector3d nurbsCenter;
    ASSERT_TRUE(analytic.getCenterOfGravity(center));
    ASSERT_TRUE(nurbs.getCenterOfGravity(nurbsCenter));
    EXPECT_LT((center - nurbsCenter).Length(), 1e-6);
}
