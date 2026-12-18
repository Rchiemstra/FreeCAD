// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <Base/Exception.h>
#include <Base/Interpreter.h>
#include <Mod/Mesh/App/MeshFeature.h>
#include <src/App/InitApplication.h>

namespace
{
class ThrowingFeature: public Mesh::Feature
{
public:
    bool failOnChange {false};
    int changes {0};

    void onChanged(const App::Property* property) override
    {
        if (property == &Mesh) {
            ++changes;
            if (failOnChange) {
                throw Base::ValueError("mesh observer failure");
            }
        }
        Mesh::Feature::onChanged(property);
    }
};

class MeshFinalizeTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
        Base::Interpreter().runString("import Mesh");
    }

    void SetUp() override
    {
        Mesh::MeshObject mesh;
        mesh.addFacet(MeshCore::MeshGeomFacet(
            Base::Vector3f(0, 0, 0),
            Base::Vector3f(1, 0, 0),
            Base::Vector3f(0, 1, 0)
        ));
        feature.Mesh.setValue(mesh);
        feature.changes = 0;
        binding = feature.Mesh.getPyObject();
        ASSERT_NE(binding, nullptr);
    }
    void TearDown() override
    {
        feature.failOnChange = false;
        Py_XDECREF(binding);
        PyErr_Clear();
    }

    Base::PyGILStateLocker gil;
    ThrowingFeature feature;
    PyObject* binding {nullptr};
};
}  // namespace

TEST_F(MeshFinalizeTest, SuccessfulEditNotifiesOnce)
{
    PyObject* result = PyObject_CallMethod(binding, "flipNormals", nullptr);
    ASSERT_NE(result, nullptr);
    Py_DECREF(result);
    EXPECT_EQ(feature.changes, 1);
}

TEST_F(MeshFinalizeTest, HarmonizeNormalsNotifiesOnce)
{
    PyObject* result = PyObject_CallMethod(binding, "harmonizeNormals", nullptr);
    ASSERT_NE(result, nullptr);
    Py_DECREF(result);
    EXPECT_EQ(feature.changes, 1);
}

TEST_F(MeshFinalizeTest, FillupHolesNotifiesOnce)
{
    PyObject* result = PyObject_CallMethod(binding, "fillupHoles", "k", 0UL);
    ASSERT_NE(result, nullptr);
    Py_DECREF(result);
    EXPECT_EQ(feature.changes, 1);
}

TEST_F(MeshFinalizeTest, OptimizeTopologyNotifiesOnce)
{
    PyObject* result = PyObject_CallMethod(binding, "optimizeTopology", nullptr);
    ASSERT_NE(result, nullptr);
    Py_DECREF(result);
    EXPECT_EQ(feature.changes, 1);
}

TEST_F(MeshFinalizeTest, OptimizeEdgesNotifiesOnce)
{
    PyObject* result = PyObject_CallMethod(binding, "optimizeEdges", nullptr);
    ASSERT_NE(result, nullptr);
    Py_DECREF(result);
    EXPECT_EQ(feature.changes, 1);
}

TEST_F(MeshFinalizeTest, SmoothNotifiesOnce)
{
    PyObject* result = PyObject_CallMethod(binding, "smooth", nullptr);
    ASSERT_NE(result, nullptr);
    Py_DECREF(result);
    EXPECT_EQ(feature.changes, 1);
}

TEST_F(MeshFinalizeTest, NotificationFailureBecomesPythonException)
{
    feature.failOnChange = true;
    PyObject* result = PyObject_CallMethod(binding, "flipNormals", nullptr);
    EXPECT_EQ(result, nullptr);
    EXPECT_TRUE(PyErr_ExceptionMatches(PyExc_ValueError));
    EXPECT_EQ(feature.changes, 1);
}

TEST_F(MeshFinalizeTest, NotificationFailureDuringUnwindingKeepsEditError)
{
    feature.failOnChange = true;
    PyObject* result = PyObject_CallMethod(binding, "smooth", "s", "unknown");
    EXPECT_EQ(result, nullptr);
    EXPECT_TRUE(PyErr_ExceptionMatches(PyExc_ValueError));
    EXPECT_EQ(feature.changes, 1);
}
