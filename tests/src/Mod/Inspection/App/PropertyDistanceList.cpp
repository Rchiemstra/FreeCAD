// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <memory>
#include <vector>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentObject.h>
#include <App/MutationClassification.h>
#include <Base/Exception.h>
#include <Base/Interpreter.h>
#include <Base/Tools.h>
#include <Mod/Inspection/App/InspectionFeature.h>
#include "src/App/InitApplication.h"

PyMODINIT_FUNC PyInit_Inspection();

class InspectionPropertyTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite() { tests::initApplication(); }
};

TEST_F(InspectionPropertyTest, DistanceListSetCopyAndPaste)
{
    Inspection::PropertyDistanceList source;
    source.setValue(1.25F);
    ASSERT_EQ(source.getSize(), 1);
    EXPECT_FLOAT_EQ(source[0], 1.25F);
    source.setValues({2.5F, -0.75F, 4.0F});
    const std::vector<float> expected {2.5F, -0.75F, 4.0F};
    EXPECT_EQ(source.getValues(), expected);
    std::unique_ptr<App::Property> copy(source.Copy());
    Inspection::PropertyDistanceList target;
    target.Paste(*copy);
    EXPECT_EQ(target.getValues(), expected);
    target.setValue(8.0F);
    EXPECT_EQ(source.getValues(), expected);
    EXPECT_FLOAT_EQ(target[0], 8.0F);
}

TEST_F(InspectionPropertyTest, AttachedDistanceChangeKeepsAdmissionDuringNotification)
{
    Base::PyGILStateLocker lock;
    PyObject* modules = PyImport_GetModuleDict();
    if (!PyDict_GetItemString(modules, "Inspection")) {
        PyObject* module = PyInit_Inspection();
        ASSERT_NE(module, nullptr);
        EXPECT_EQ(PyDict_SetItemString(modules, "Inspection", module), 0);
        Py_DECREF(module);
    }
    App::Document* document = nullptr;
    ASSERT_NO_THROW(document = App::GetApplication().newDocument("InspectionNotificationScope"));
    ASSERT_NE(document, nullptr);
    const std::string name = document->getName();
    Base::ScopeGuard close([&] { App::GetApplication().closeDocument(name.c_str()); });
    App::DocumentObject* owner = nullptr;
    ASSERT_NO_THROW(owner = document->addObject<App::DocumentObject>("Owner"));
    ASSERT_NE(owner, nullptr);
    Inspection::PropertyDistanceList* property = nullptr;
    try {
        property = dynamic_cast<Inspection::PropertyDistanceList*>(
            owner->addDynamicProperty("Inspection::PropertyDistanceList", "Distances"));
    }
    catch (const Base::Exception& error) {
        FAIL() << error.what();
    }
    ASSERT_NE(property, nullptr);
    unsigned notifications = 0;
    auto connection = property->signalChanged.connect([&](const App::Property&) {
        ++notifications;
        EXPECT_THROW({
            App::beginAtomicPresentationMutationTarget(*document);
            App::endAtomicPresentationMutationTarget(*document);
        }, Base::RuntimeError);
    });
    Base::ScopeGuard disconnect([&] { connection.disconnect(); });

    ASSERT_NO_THROW(property->setValues({1.25F, 2.5F}));
    EXPECT_EQ(property->getValues(), (std::vector<float> {1.25F, 2.5F}));
    EXPECT_EQ(notifications, 1U);
    EXPECT_NO_THROW({
        App::beginAtomicPresentationMutationTarget(*document);
        App::endAtomicPresentationMutationTarget(*document);
    });
}
