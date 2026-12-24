// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <QApplication>
#include <Inventor/SbVec2f.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/MutationClassification.h>
#include <Base/Exception.h>
#include <Base/Interpreter.h>
#include <Base/Matrix.h>
#include <Base/Tools.h>
#include <Base/ViewProj.h>
#include <Gui/Application.h>
#include <Gui/Document.h>
#include <Gui/MainWindow.h>
#include <Mod/Mesh/App/Core/Elements.h>
#include <Mod/Mesh/App/Mesh.h>
#include <Mod/Mesh/App/MeshFeature.h>
#include <Mod/Mesh/Gui/ViewProvider.h>
#include <src/App/InitApplication.h>

#include <array>
#include <string>

namespace
{

// These are ordinary view-provider editing operations invoked by the GUI tools.
struct ViewProviderMeshOperations : MeshGui::ViewProviderMesh
{
    static auto segment()
    {
        return &ViewProviderMeshOperations::segmentMesh;
    }

    static auto fillHoleMethod()
    {
        return &ViewProviderMeshOperations::fillHole;
    }
};

void addTriangle(
    Mesh::MeshObject& mesh,
    const Base::Vector3f& a,
    const Base::Vector3f& b,
    const Base::Vector3f& c
)
{
    mesh.addFacet(MeshCore::MeshGeomFacet(a, b, c));
}

Mesh::MeshObject separatedTriangles()
{
    Mesh::MeshObject mesh;
    addTriangle(mesh, Base::Vector3f(0, 0, 0), Base::Vector3f(1, 0, 0), Base::Vector3f(0, 1, 0));
    addTriangle(mesh, Base::Vector3f(3, 0, 0), Base::Vector3f(4, 0, 0), Base::Vector3f(3, 1, 0));
    return mesh;
}

Mesh::MeshObject selectionBox()
{
    const std::array<Base::Vector3f, 8> points {{
        Base::Vector3f(-1, -1, -1), Base::Vector3f(2, -1, -1),
        Base::Vector3f(2, 2, -1), Base::Vector3f(-1, 2, -1),
        Base::Vector3f(-1, -1, 1), Base::Vector3f(2, -1, 1),
        Base::Vector3f(2, 2, 1), Base::Vector3f(-1, 2, 1)
    }};
    const std::array<std::array<unsigned, 3>, 12> faces {{
        {0, 2, 1}, {0, 3, 2}, {4, 5, 6}, {4, 6, 7},
        {0, 1, 5}, {0, 5, 4}, {1, 2, 6}, {1, 6, 5},
        {2, 3, 7}, {2, 7, 6}, {3, 0, 4}, {3, 4, 7}
    }};
    Mesh::MeshObject mesh;
    for (const auto& face : faces) {
        addTriangle(mesh, points[face[0]], points[face[1]], points[face[2]]);
    }
    return mesh;
}

class MeshViewProviderEditTest : public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        if (!QApplication::instance()) {
            if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")
                && qEnvironmentVariableIsEmpty("DISPLAY")) {
                qputenv("QT_QPA_PLATFORM", "offscreen");
            }
            static int argc = 1;
            static char executable[] = "MeshGui_tests_run";
            static char* argv[] = {executable, nullptr};
            new QApplication(argc, argv);
        }
        tests::initApplication();
        if (!Gui::Application::Instance) {
            Gui::Application::initApplication();
            Gui::Application::initOpenInventor();
            new Gui::Application(true);
        }
        if (!Gui::MainWindow::getInstance()) {
            new Gui::MainWindow();
        }
        Base::Interpreter().runString("import Mesh, MeshGui");
    }

    void SetUp() override
    {
        _name = App::GetApplication().getUniqueDocumentName("MeshViewProviderEdit");
        _document = App::GetApplication().newDocument(_name.c_str());
        ASSERT_NE(_document, nullptr);
        auto* guiDocument = Gui::Application::Instance->getDocument(_document);
        ASSERT_NE(guiDocument, nullptr);
        Gui::Application::Instance->setActiveDocument(guiDocument);
        _feature = _document->addObject<Mesh::Feature>("Mesh");
        ASSERT_NE(_feature, nullptr);
        _provider = dynamic_cast<MeshGui::ViewProviderMesh*>(guiDocument->getViewProvider(_feature));
        ASSERT_NE(_provider, nullptr);
    }

    void TearDown() override
    {
        if (!_name.empty() && App::GetApplication().getDocument(_name.c_str())) {
            App::GetApplication().closeDocument(_name.c_str());
        }
    }

    const Mesh::MeshObject& mesh() const
    {
        return _feature->Mesh.getValue();
    }

    std::string _name;
    App::Document* _document {nullptr};
    Mesh::Feature* _feature {nullptr};
    MeshGui::ViewProviderMesh* _provider {nullptr};
};

TEST_F(MeshViewProviderEditTest, removesSelectedFacet)
{
    _feature->Mesh.setValue(separatedTriangles());
    unsigned int completedChanges = 0;
    auto connection = _feature->Mesh.signalChanged.connect([&](const App::Property&) {
        ++completedChanges;
        EXPECT_THROW({
            App::beginAtomicPresentationMutationTarget(*_document);
            App::endAtomicPresentationMutationTarget(*_document);
        }, Base::RuntimeError);
    });
    Base::ScopeGuard disconnect([&] { connection.disconnect(); });
    _provider->removeFacets({0});
    EXPECT_EQ(completedChanges, 1U);
    EXPECT_EQ(mesh().countFacets(), 1);
    EXPECT_GE(mesh().getBoundBox().MinX, 3.0);
}

TEST_F(MeshViewProviderEditTest, trimsInsideSelection)
{
    _feature->Mesh.setValue(separatedTriangles());
    const Base::ViewOrthoProjMatrix projection(Base::Matrix4D {});
    const std::vector<SbVec2f> polygon {
        {-0.5F, -0.5F}, {1.5F, -0.5F}, {1.5F, 1.5F}, {-0.5F, 1.5F}
    };
    _provider->trimMesh(polygon, projection, TRUE);
    EXPECT_EQ(mesh().countFacets(), 1);
    EXPECT_GE(mesh().getBoundBox().MinX, 3.0);
}

TEST_F(MeshViewProviderEditTest, createsSegmentInsideToolMesh)
{
    _feature->Mesh.setValue(separatedTriangles());
    const Mesh::MeshObject tool = selectionBox();
    (_provider->*ViewProviderMeshOperations::segment())(
        tool.getKernel(), Base::Vector3f(0, 0, 1), TRUE
    );
    EXPECT_EQ(mesh().countFacets(), 2);
    EXPECT_EQ(mesh().countSegments(), 1);
}

TEST_F(MeshViewProviderEditTest, fillsOpenTetrahedron)
{
    Mesh::MeshObject openMesh;
    const Base::Vector3f a(0, 0, 0), b(1, 0, 0), c(0, 1, 0), d(0, 0, 1);
    addTriangle(openMesh, a, b, d);
    addTriangle(openMesh, a, d, c);
    addTriangle(openMesh, b, c, d);
    _feature->Mesh.setValue(openMesh);

    (_provider->*ViewProviderMeshOperations::fillHoleMethod())(0);
    EXPECT_EQ(mesh().countFacets(), 4);
}

}  // namespace
