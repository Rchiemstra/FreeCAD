// SPDX-License-Identifier: LGPL-2.1-or-later

#include "gtest/gtest.h"
#include <src/App/InitApplication.h>
#include <Base/Interpreter.h>
#include <Mod/Mesh/App/MeshFeature.h>
#include <Mod/Mesh/App/MeshProperties.h>

class MeshFeatureTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {}

    void TearDown() override
    {}
};

// NOLINTBEGIN(cppcoreguidelines-*,readability-*)
TEST_F(MeshFeatureTest, getElementTypes)
{
    Mesh::Feature mf;
    std::vector<const char*> types = mf.getElementTypes();

    EXPECT_EQ(types.size(), 2);
    EXPECT_STREQ(types[0], "Mesh");
    EXPECT_STREQ(types[1], "Segment");
}

TEST_F(MeshFeatureTest, getComplexElementTypes)
{
    Mesh::MeshObject mf;
    std::vector<const char*> types = mf.getElementTypes();

    EXPECT_EQ(types.size(), 2);
    EXPECT_STREQ(types[0], "Mesh");
    EXPECT_STREQ(types[1], "Segment");
}
TEST_F(MeshFeatureTest, destroyingPropertyWithoutGilReleasesPythonObject)
{
    auto* prop = new Mesh::PropertyMeshKernel();
    {
        Base::PyGILStateLocker lock;
        PyObject* py = prop->getPyObject();
        // The property owns one reference and this caller owns the other.
        EXPECT_EQ(Py_REFCNT(py), 2);
        Py_DECREF(py);
    }

    {
        // A document is closed from a thread that has released the GIL. The property is
        // the last owner of the wrapper, so its destructor has to attach a thread state
        // itself before dropping that reference and deallocating the wrapper.
        Base::PyGILStateLocker lock;
        Base::PyGILStateRelease release;
        delete prop;
    }
}

// NOLINTEND(cppcoreguidelines-*,readability-*)
