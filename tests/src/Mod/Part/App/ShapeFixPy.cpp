// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <Base/Interpreter.h>
#include <src/App/InitApplication.h>

class ShapeFixPy : public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
        Base::Interpreter().runString("import FreeCAD\nimport Part");
    }

    void expectUnloaded(const std::string& call, const char* message, const std::string& setup = "")
    {
        const std::string script = setup + "\ntry:\n    " + call
            + "\nexcept ValueError as error:\n    assert str(error) == '" + message
            + "'\nelse:\n    raise AssertionError('Expected ValueError')";
        EXPECT_NO_THROW(Base::Interpreter().runString(script.c_str()));
    }
};

TEST_F(ShapeFixPy, ShapePerform)
{
    expectUnloaded("Part.ShapeFix.Shape().perform()", "No shape is loaded");
}

TEST_F(ShapeFixPy, ShapePerformAfterEmptyInit)
{
    expectUnloaded(
        "tool.perform()",
        "No shape is loaded",
        "tool = Part.ShapeFix.Shape()\ntool.init(Part.Shape())"
    );
}

TEST_F(ShapeFixPy, WireVertexWire)
{
    expectUnloaded("Part.ShapeFix.WireVertex().wire()", "No wire is loaded");
}

TEST_F(ShapeFixPy, WireVertexWireAfterEmptyInit)
{
    expectUnloaded(
        "tool.wire()",
        "No wire is loaded",
        "tool = Part.ShapeFix.WireVertex()\ntool.init(Part.Wire(), 1e-7)"
    );
}

TEST_F(ShapeFixPy, FixSmallFacePerform)
{
    expectUnloaded("Part.ShapeFix.FixSmallFace().perform()", "No shape is loaded");
}

TEST_F(ShapeFixPy, FixSmallFacePerformAfterEmptyInit)
{
    expectUnloaded(
        "tool.perform()",
        "No shape is loaded",
        "tool = Part.ShapeFix.FixSmallFace()\ntool.init(Part.Shape())"
    );
}

TEST_F(ShapeFixPy, FixSmallFaceFixSpotFace)
{
    expectUnloaded("Part.ShapeFix.FixSmallFace().fixSpotFace()", "No shape is loaded");
}

TEST_F(ShapeFixPy, FixSmallFaceFixSpotFaceAfterEmptyInit)
{
    expectUnloaded(
        "tool.fixSpotFace()",
        "No shape is loaded",
        "tool = Part.ShapeFix.FixSmallFace()\ntool.init(Part.Shape())"
    );
}

TEST_F(ShapeFixPy, SplitCommonVertexPerform)
{
    expectUnloaded("Part.ShapeFix.SplitCommonVertex().perform()", "No shape is loaded");
}

TEST_F(ShapeFixPy, SplitCommonVertexPerformAfterEmptyInit)
{
    expectUnloaded(
        "tool.perform()",
        "No shape is loaded",
        "tool = Part.ShapeFix.SplitCommonVertex()\ntool.init(Part.Shape())"
    );
}

TEST_F(ShapeFixPy, ShellPerform)
{
    expectUnloaded("Part.ShapeFix.Shell().perform()", "No shape is loaded");
}

TEST_F(ShapeFixPy, SolidPerform)
{
    expectUnloaded("Part.ShapeFix.Solid().perform()", "No shape is loaded");
}

TEST_F(ShapeFixPy, FixSmallFaceStrip)
{
    expectUnloaded("Part.ShapeFix.FixSmallFace().fixStripFace()", "No shape is loaded");
}

TEST_F(ShapeFixPy, FixSmallFaceShape)
{
    expectUnloaded("Part.ShapeFix.FixSmallFace().fixShape()", "No shape is loaded");
}

TEST_F(ShapeFixPy, WireVertexFixSame)
{
    expectUnloaded("Part.ShapeFix.WireVertex().fixSame()", "No wire is loaded");
}

TEST_F(ShapeFixPy, WireVertexFix)
{
    expectUnloaded("Part.ShapeFix.WireVertex().fix()", "No wire is loaded");
}

TEST_F(ShapeFixPy, WireGap2d)
{
    expectUnloaded("Part.ShapeFix.Wire().fixGap2d(1, False)", "No wire is loaded");
}

TEST_F(ShapeFixPy, WireSeam)
{
    expectUnloaded("Part.ShapeFix.Wire().fixSeam(1)", "No wire is loaded");
}

TEST_F(ShapeFixPy, WireReorder)
{
    expectUnloaded("Part.ShapeFix.Wire().fixReorder()", "No wire is loaded");
}

TEST_F(ShapeFixPy, WireClosed)
{
    expectUnloaded("Part.ShapeFix.Wire().fixClosed()", "No wire is loaded");
}

TEST_F(ShapeFixPy, WireDegenerated)
{
    expectUnloaded("Part.ShapeFix.Wire().fixDegenerated(1)", "No wire is loaded");
}

TEST_F(ShapeFixPy, WireframeGaps)
{
    expectUnloaded("Part.ShapeFix.Wireframe().fixWireGaps()", "No shape is loaded");
}

TEST_F(ShapeFixPy, WireframeSmallEdges)
{
    expectUnloaded("Part.ShapeFix.Wireframe().fixSmallEdges()", "No shape is loaded");
}

TEST_F(ShapeFixPy, WireVertexFixAfterEmptyReload)
{
    expectUnloaded(
        "tool.fix()",
        "No wire is loaded",
        "import FreeCAD\ntool = Part.ShapeFix.WireVertex()\n"
        "tool.init(Part.makePolygon([FreeCAD.Vector(), FreeCAD.Vector(1, 0, 0)]), 1e-7)\n"
        "tool.init(Part.Wire(), 1e-7)"
    );
}

TEST_F(ShapeFixPy, FixSmallFaceReplaceVerticesInCaseOfSpot)
{
    expectUnloaded(
        "Part.ShapeFix.FixSmallFace().replaceVerticesInCaseOfSpot(Part.makePlane(1, 1))",
        "No shape is loaded"
    );
    expectUnloaded(
        "tool.replaceVerticesInCaseOfSpot(Part.makePlane(1, 1))",
        "No shape is loaded",
        "tool = Part.ShapeFix.FixSmallFace()\ntool.init(Part.Shape())"
    );
}

TEST_F(ShapeFixPy, FixSmallFaceRemoveFacesInCaseOfSpot)
{
    expectUnloaded(
        "Part.ShapeFix.FixSmallFace().removeFacesInCaseOfSpot(Part.makePlane(1, 1))",
        "No shape is loaded"
    );
    expectUnloaded(
        "tool.removeFacesInCaseOfSpot(Part.makePlane(1, 1))",
        "No shape is loaded",
        "tool = Part.ShapeFix.FixSmallFace()\ntool.init(Part.Shape())"
    );
}

TEST_F(ShapeFixPy, FixSmallFaceRemoveFacesInCaseOfStrip)
{
    expectUnloaded(
        "Part.ShapeFix.FixSmallFace().removeFacesInCaseOfStrip(Part.makePlane(1, 1))",
        "No shape is loaded"
    );
    expectUnloaded(
        "tool.removeFacesInCaseOfStrip(Part.makePlane(1, 1))",
        "No shape is loaded",
        "tool = Part.ShapeFix.FixSmallFace()\ntool.init(Part.Shape())"
    );
}

TEST_F(ShapeFixPy, EdgeFixRemovePCurve)
{
    expectUnloaded(
        "Part.ShapeFix.Edge().fixRemovePCurve(Part.Edge(), Part.Face())",
        "No shape is loaded"
    );
    expectUnloaded(
        "Part.ShapeFix.Edge().fixRemovePCurve("
        "Part.makePlane(1, 1).Edges[0], Part.Face())",
        "No shape is loaded"
    );
    expectUnloaded(
        "Part.ShapeFix.Edge().fixRemovePCurve("
        "Part.Edge(), Part.Plane(), FreeCAD.Placement())",
        "No shape is loaded"
    );
}

TEST_F(ShapeFixPy, EdgeFixRemoveCurve3d)
{
    expectUnloaded(
        "Part.ShapeFix.Edge().fixRemoveCurve3d(Part.Edge())",
        "No shape is loaded"
    );
}

TEST_F(ShapeFixPy, EdgeFixAddPCurve)
{
    expectUnloaded(
        "Part.ShapeFix.Edge().fixAddPCurve(Part.Edge(), Part.Face(), False, 1e-7)",
        "No shape is loaded"
    );
    expectUnloaded(
        "Part.ShapeFix.Edge().fixAddPCurve("
        "Part.makePlane(1, 1).Edges[0], Part.Face(), False, 1e-7)",
        "No shape is loaded"
    );
    expectUnloaded(
        "Part.ShapeFix.Edge().fixAddPCurve("
        "Part.Edge(), Part.Plane(), FreeCAD.Placement(), False, 1e-7)",
        "No shape is loaded"
    );
}

TEST_F(ShapeFixPy, EdgeFixAddCurve3d)
{
    expectUnloaded(
        "Part.ShapeFix.Edge().fixAddCurve3d(Part.Edge())",
        "No shape is loaded"
    );
}

TEST_F(ShapeFixPy, EdgeFixReversed2d)
{
    expectUnloaded(
        "Part.ShapeFix.Edge().fixReversed2d(Part.Edge(), Part.Face())",
        "No shape is loaded"
    );
    expectUnloaded(
        "Part.ShapeFix.Edge().fixReversed2d("
        "Part.makePlane(1, 1).Edges[0], Part.Face())",
        "No shape is loaded"
    );
    EXPECT_NO_THROW(Base::Interpreter().runString(
        "Part.ShapeFix.Edge().fixReversed2d("
        "Part.Edge(), Part.makePlane(1, 1))\n"
        "Part.ShapeFix.Edge().fixReversed2d("
        "Part.Edge(), Part.Plane(), FreeCAD.Placement())"
    ));
}

TEST_F(ShapeFixPy, EdgeFixSameParameter)
{
    expectUnloaded(
        "Part.ShapeFix.Edge().fixSameParameter(Part.Edge())",
        "No shape is loaded"
    );
    expectUnloaded(
        "Part.ShapeFix.Edge().fixSameParameter(Part.Edge(), Part.Face())",
        "No shape is loaded"
    );
    EXPECT_NO_THROW(Base::Interpreter().runString(
        "Part.ShapeFix.Edge().fixSameParameter("
        "Part.makePlane(1, 1).Edges[0], Part.Face())"
    ));
}

TEST_F(ShapeFixPy, FixSmallFaceFixFace)
{
    expectUnloaded(
        "Part.ShapeFix.FixSmallFace().fixFace(Part.Face())",
        "No shape is loaded"
    );
    expectUnloaded(
        "tool.fixFace(Part.Face())",
        "No shape is loaded",
        "tool = Part.ShapeFix.FixSmallFace()\n"
        "tool.init(Part.makePlane(1, 1))"
    );
}

TEST_F(ShapeFixPy, ShellFixFaceOrientation)
{
    expectUnloaded(
        "Part.ShapeFix.Shell().fixFaceOrientation(Part.Shell())",
        "No shape is loaded"
    );
}

TEST_F(ShapeFixPy, SolidSolidFromShell)
{
    expectUnloaded(
        "Part.ShapeFix.Solid().solidFromShell(Part.Shell())",
        "No shape is loaded"
    );
}

TEST_F(ShapeFixPy, SplitToolSplitEdge)
{
    const std::string setup = "tool = Part.ShapeFix.SplitTool.__new__(Part.ShapeFix.SplitTool)";
    expectUnloaded(
        "tool.splitEdge(Part.Edge(), 0.5, Part.Vertex(), Part.Face(), 1e-7, 1e-7)",
        "No shape is loaded",
        setup
    );
    expectUnloaded(
        "tool.splitEdge("
        "Part.makePlane(1, 1).Edges[0], 0.5, Part.Vertex(), Part.Face(), 1e-7, 1e-7)",
        "No shape is loaded",
        setup
    );
    expectUnloaded(
        "tool.splitEdge("
        "Part.makePlane(1, 1).Edges[0], 0.5, Part.Vertex(0, 0, 0), Part.Face(), 1e-7, 1e-7)",
        "No shape is loaded",
        setup
    );
    expectUnloaded(
        "tool.splitEdge(Part.Edge(), 0.4, 0.6, Part.Vertex(), Part.Face(), 1e-7, 1e-7)",
        "No shape is loaded",
        setup
    );
    expectUnloaded(
        "tool.splitEdge("
        "Part.makePlane(1, 1).Edges[0], 0.4, 0.6, Part.Vertex(), Part.Face(), 1e-7, 1e-7)",
        "No shape is loaded",
        setup
    );
    expectUnloaded(
        "tool.splitEdge("
        "Part.makePlane(1, 1).Edges[0], 0.4, 0.6, Part.Vertex(0, 0, 0), Part.Face(), 1e-7, 1e-7)",
        "No shape is loaded",
        setup
    );
}

TEST_F(ShapeFixPy, SplitToolCutEdge)
{
    const std::string setup = "tool = Part.ShapeFix.SplitTool.__new__(Part.ShapeFix.SplitTool)";
    expectUnloaded(
        "tool.cutEdge(Part.Edge(), 0.4, 0.6, Part.Face())",
        "No shape is loaded",
        setup
    );
    expectUnloaded(
        "tool.cutEdge(Part.Edge(), 0.4, 0.6, Part.makePlane(1, 1))",
        "No shape is loaded",
        setup
    );
    EXPECT_NO_THROW(Base::Interpreter().runString(
        "tool = Part.ShapeFix.SplitTool.__new__(Part.ShapeFix.SplitTool)\n"
        "tool.cutEdge(Part.makePlane(1, 1).Edges[0], 0.4, 0.6, Part.Face())"
    ));
}

TEST_F(ShapeFixPy, LoadedToolsStillWork)
{
    expectUnloaded("Part.ShapeFix.Shape().perform()", "No shape is loaded");
    const char* script = R"PY(
import FreeCAD
plane = Part.makePlane(1, 1)
shell = Part.makeShell([plane])
box = Part.makeBox(1, 1, 1)

Part.ShapeFix.Shape(plane).perform()
Part.ShapeFix.Shell(shell).perform()
tool = Part.ShapeFix.Solid()
tool.init(box)
tool.perform()
Part.ShapeFix.SplitCommonVertex(box).perform()

for name in ("perform", "fixSpotFace", "fixStripFace", "fixShape"):
    tool = Part.ShapeFix.FixSmallFace()
    tool.init(plane)
    getattr(tool, name)()
for name in ("replaceVerticesInCaseOfSpot", "removeFacesInCaseOfSpot", "removeFacesInCaseOfStrip"):
    tool = Part.ShapeFix.FixSmallFace()
    tool.init(plane)
    getattr(tool, name)(plane)

for name, args in (
    ("fixReorder", ()),
    ("fixDegenerated", ()),
    ("fixClosed", ()),
    ("fixGap2d", (1, False)),
    ("fixSeam", (1,)),
):
    tool = Part.ShapeFix.Wire(plane.OuterWire, plane, 1e-7)
    getattr(tool, name)(*args)

for name in ("fixWireGaps", "fixSmallEdges"):
    getattr(Part.ShapeFix.Wireframe(plane), name)()

for name in ("wire", "fixSame", "fix"):
    tool = Part.ShapeFix.WireVertex()
    tool.init(box.Wires[0], 1e-7)
    getattr(tool, name)()

edge_tool = Part.ShapeFix.Edge()
edge_tool.fixRemovePCurve(plane.Edges[0], plane)
edge_tool.fixRemovePCurve(plane.Edges[0], plane.Surface, FreeCAD.Placement())
edge_tool.fixRemoveCurve3d(plane.Edges[0])
edge_tool.fixAddPCurve(plane.Edges[0], plane, False, 1e-7)
edge_tool.fixAddPCurve(plane.Edges[0], plane.Surface, FreeCAD.Placement(), False, 1e-7)
edge_tool.fixAddCurve3d(plane.Edges[0])
edge_tool.fixReversed2d(plane.Edges[0], plane)
edge_tool.fixSameParameter(plane.Edges[0])
edge_tool.fixSameParameter(plane.Edges[0], plane)

Part.ShapeFix.FixSmallFace().fixFace(plane)
Part.ShapeFix.Shell().fixFaceOrientation(shell)
Part.ShapeFix.Solid().solidFromShell(shell)

split_tool = Part.ShapeFix.SplitTool.__new__(Part.ShapeFix.SplitTool)
split_tool.splitEdge(plane.Edges[0], 0.5, plane.Vertexes[0], plane, 1e-7, 1e-7)
split_tool.splitEdge(plane.Edges[0], 0.4, 0.6, plane.Vertexes[0], plane, 1e-7, 1e-7)
split_tool.cutEdge(plane.Edges[0], 0.4, 0.6, plane)
)PY";
    EXPECT_NO_THROW(Base::Interpreter().runString(script));
}
