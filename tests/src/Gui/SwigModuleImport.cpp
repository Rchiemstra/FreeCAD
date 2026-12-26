// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QApplication>
#include <QEvent>
#include <QScopeGuard>

#include <Inventor/errors/SoDebugError.h>
#include <Inventor/nodes/SoSeparator.h>

#include <App/Application.h>
#include <App/Document.h>
#include <Base/Interpreter.h>
#include <Gui/Application.h>
#include <Gui/Document.h>
#include <Gui/View3DInventor.h>

#include "QtApplicationEnvironment.h"

#include <memory>
#include <string>

namespace
{

class SwigModuleImportTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        if (qgetenv("QT_QPA_PLATFORM").isEmpty()) {
            qputenv("QT_QPA_PLATFORM", "offscreen");
        }
        Gui::Test::ensureGuiApplication();
    }

    void SetUp() override
    {
        coinHandler = SoDebugError::getHandlerCallback();
        coinHandlerData = SoDebugError::getHandlerData();
        SoDebugError::setHandlerCallback(
            [](const SoError* error, void* data) {
                auto* test = static_cast<SwigModuleImportTest*>(data);
                const auto* debug = static_cast<const SoDebugError*>(error);
                if (debug->getSeverity() == SoDebugError::ERROR) {
                    ADD_FAILURE() << "Unexpected Coin error: "
                                  << error->getDebugString().getString();
                }
                if (test->coinHandler) {
                    test->coinHandler(error, test->coinHandlerData);
                }
            },
            this
        );
    }

    void TearDown() override
    {
        const auto restoreCoinHandler = qScopeGuard([this] {
            SoDebugError::setHandlerCallback(coinHandler, coinHandlerData);
        });
        if (!documentName.empty() && App::GetApplication().getDocument(documentName.c_str())) {
            App::GetApplication().closeDocument(documentName.c_str());
            documentName.clear();
        }
        QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QApplication::processEvents();
    }

    Gui::View3DInventor* createDocumentWithView(const char* prefix)
    {
        App::DocumentInitFlags flags;
        flags.createView = false;
        documentName = App::GetApplication().getUniqueDocumentName(prefix);
        auto* document = App::GetApplication().newDocument(documentName.c_str(), prefix, flags);
        if (!document) {
            return nullptr;
        }
        auto* guiDocument = Gui::Application::Instance->getDocument(document);
        if (!guiDocument) {
            return nullptr;
        }
        auto view = std::make_unique<Gui::View3DInventor>(guiDocument, nullptr);
        return view.release();
    }

    std::string documentName;

private:
    SoErrorCB* coinHandler {nullptr};
    void* coinHandlerData {nullptr};
};

void runPythonWithView(const std::string& documentName, Gui::View3DInventor* view, const char* script)
{
    Base::PyGILStateLocker lock;
    Py::Dict globals;
    globals.setItem("__builtins__", Py::Object(PyEval_GetBuiltins(), false));
    globals.setItem("DOC_NAME", Py::String(documentName));
    globals.setItem("VIEW", Py::Object(view->getPyObject(), true));

    PyObject* result = PyRun_String(script, Py_file_input, globals.ptr(), globals.ptr());
    if (!result) {
        Base::PyException exc;
        FAIL() << exc.getStackTrace() << exc.getErrorType() << ": " << exc.what();
    }
    Py_DECREF(result);
}

TEST_F(SwigModuleImportTest, nodeGettersWorkInFreshProcessWithoutPriorPivyImport)
{
    constexpr auto childMarker = "FREECAD_TEST_SWIG_FRESH_CHILD";
    if (qEnvironmentVariableIsEmpty(childMarker)) {
        Gui::Test::expectIsolatedGuiTest(
            QStringLiteral("SwigModuleImportTest.nodeGettersWorkInFreshProcessWithoutPriorPivyImport"),
            QString::fromLatin1(childMarker)
        );
        return;
    }

    auto* view = createDocumentWithView("SwigFreshProcess");
    ASSERT_NE(view, nullptr);

    runPythonWithView(
        documentName,
        view,
        R"PY(
import sys
import FreeCAD as App
import FreeCADGui as Gui

assert "pivy" not in sys.modules and "pivy.coin" not in sys.modules, (
    f"pivy was already imported before node getter access: {[k for k in sys.modules if 'pivy' in k]}"
)

doc = App.getDocument(DOC_NAME)
obj = doc.addObject("App::FeaturePython", "Obj")
link = doc.addObject("App::Link", "Link")
link.LinkedObject = obj
doc.recompute()

root = obj.ViewObject.RootNode
assert "pivy.coin" in sys.modules, "RootNode did not import pivy.coin"

switch_node = obj.ViewObject.SwitchNode
annotation = obj.ViewObject.Annotation
axis_origin = Gui.AxisOrigin()
axis_node = axis_origin.Node
link_root = link.ViewObject.LinkView.RootNode
view_scene = VIEW.getSceneGraph()
view_camera = VIEW.getCameraNode()
viewer = VIEW.getViewer()
viewer_scene = viewer.getSceneGraph()
render_mgr = viewer.getSoRenderManager()
event_mgr = viewer.getSoEventManager()
subgraph = Gui.subgraphFromObject(obj)

from pivy import coin
assert root.isOfType(coin.SoSeparator.getClassTypeId())
assert switch_node.isOfType(coin.SoSwitch.getClassTypeId())
assert annotation.isOfType(coin.SoSeparator.getClassTypeId())
assert axis_node.isOfType(coin.SoGroup.getClassTypeId())
assert link_root.isOfType(coin.SoSeparator.getClassTypeId())
assert view_scene.isOfType(coin.SoSeparator.getClassTypeId())
assert view_camera is None or view_camera.isOfType(coin.SoCamera.getClassTypeId())
assert viewer_scene.isOfType(coin.SoSeparator.getClassTypeId())
assert render_mgr is not None
assert event_mgr is not None
assert subgraph.isOfType(coin.SoNode.getClassTypeId())
)PY"
    );
}

TEST_F(SwigModuleImportTest, swigHelpersImportModuleAndPropagateErrors)
{
    Base::PyGILStateLocker lock;
    auto* sep = new SoSeparator();
    sep->ref();
    const auto unrefSep = qScopeGuard([sep] { sep->unref(); });

    // Round-trip create/convert/getType via the Module argument.
    PyObject* rawProxy = Base::Interpreter().createSWIGPointerObj(
        "pivy.coin",
        "_p_SoSeparator",
        static_cast<void*>(sep),
        0
    );
    ASSERT_NE(rawProxy, nullptr);
    Py::Object proxy(rawProxy, true);

    void* converted = nullptr;
    ASSERT_TRUE(Base::Interpreter().convertSWIGPointerObj(
        "pivy.coin",
        "_p_SoSeparator",
        proxy.ptr(),
        &converted,
        0
    ));
    EXPECT_EQ(converted, static_cast<void*>(sep));

    PyTypeObject* pyType = Base::Interpreter().getSWIGPointerTypeObj("pivy.coin", "_p_SoSeparator");
    EXPECT_NE(pyType, nullptr);

    // Null and empty Module names skip module import and reuse registered SWIG types.
    for (const char* emptyModule : {static_cast<const char*>(nullptr), ""}) {
        PyObject* proxyNoMod = Base::Interpreter().createSWIGPointerObj(
            emptyModule,
            "_p_SoSeparator",
            static_cast<void*>(sep),
            0
        );
        ASSERT_NE(proxyNoMod, nullptr);
        Py::Object guard(proxyNoMod, true);

        void* convertedNoMod = nullptr;
        ASSERT_TRUE(Base::Interpreter().convertSWIGPointerObj(
            emptyModule,
            "_p_SoSeparator",
            guard.ptr(),
            &convertedNoMod,
            0
        ));
        EXPECT_EQ(convertedNoMod, static_cast<void*>(sep));

        PyTypeObject* typeNoMod
            = Base::Interpreter().getSWIGPointerTypeObj(emptyModule, "_p_SoSeparator");
        EXPECT_NE(typeNoMod, nullptr);
    }

    // Missing module: every helper that accepts Module propagates Py::Exception (ImportError).
    auto expectImportError = [](const auto& action) {
        try {
            action();
            ADD_FAILURE() << "Expected Py::Exception for failing SWIG module import";
        }
        catch (const Py::Exception&) {
            EXPECT_NE(PyErr_Occurred(), nullptr);
            EXPECT_TRUE(PyErr_ExceptionMatches(PyExc_ImportError));
            PyErr_Clear();
        }
    };

    constexpr auto missingModule = "_freecad_nonexistent_swig_module_1281";
    expectImportError([&] {
        Base::Interpreter().createSWIGPointerObj(
            missingModule,
            "_p_SoSeparator",
            static_cast<void*>(sep),
            0
        );
    });
    expectImportError([&] {
        void* out = nullptr;
        Base::Interpreter().convertSWIGPointerObj(
            missingModule,
            "_p_SoSeparator",
            proxy.ptr(),
            &out,
            0
        );
    });
    expectImportError([&] {
        Base::Interpreter().getSWIGPointerTypeObj(missingModule, "_p_SoSeparator");
    });

    // Blocked module (sys.modules["pivy.coin"] = None) propagates ImportError even after
    // SWIG types are already registered in the process.
    PyObject* sysModules = PyImport_GetModuleDict();
    PyObject* savedCoin = PyDict_GetItemString(sysModules, "pivy.coin");
    Py_XINCREF(savedCoin);
    ASSERT_EQ(PyDict_SetItemString(sysModules, "pivy.coin", Py_None), 0);
    const auto restoreCoin = qScopeGuard([sysModules, savedCoin] {
        if (savedCoin) {
            PyDict_SetItemString(sysModules, "pivy.coin", savedCoin);
            Py_DECREF(savedCoin);
        }
        else {
            PyDict_DelItemString(sysModules, "pivy.coin");
            PyErr_Clear();
        }
    });

    expectImportError([&] {
        Base::Interpreter().createSWIGPointerObj(
            "pivy.coin",
            "_p_SoSeparator",
            static_cast<void*>(sep),
            0
        );
    });
    expectImportError([&] {
        void* out = nullptr;
        Base::Interpreter().convertSWIGPointerObj(
            "pivy.coin",
            "_p_SoSeparator",
            proxy.ptr(),
            &out,
            0
        );
    });
    expectImportError([&] {
        Base::Interpreter().getSWIGPointerTypeObj("pivy.coin", "_p_SoSeparator");
    });
}

TEST_F(SwigModuleImportTest, guiNodeGettersAndSubgraphHelpersPropagateImportError)
{
    auto* view = createDocumentWithView("SwigErrorPropagation");
    ASSERT_NE(view, nullptr);

    runPythonWithView(
        documentName,
        view,
        R"PY(
import io
import sys
from unittest.mock import patch
import FreeCAD as App
import FreeCADGui as Gui

doc = App.getDocument(DOC_NAME)
obj = doc.addObject("App::FeaturePython", "Obj")
link = doc.addObject("App::Link", "Link")
link.LinkedObject = obj
doc.recompute()

# Exercise normal subgraph creation and export first.
subgraph = Gui.subgraphFromObject(obj)
assert subgraph is not None
buf = io.BytesIO()
Gui.exportSubgraph(subgraph, buf, "IV")
assert buf.getvalue()

from pivy import coin
temp_sep = coin.SoSeparator()
temp_sep.ref()
axis_origin = Gui.AxisOrigin()
link_view = link.ViewObject.LinkView
viewer = VIEW.getViewer()

try:
    with patch.dict(sys.modules, {"pivy.coin": None}):
        checks = [
            ("ViewProvider.RootNode", lambda: obj.ViewObject.RootNode),
            ("ViewProvider.SwitchNode", lambda: obj.ViewObject.SwitchNode),
            ("ViewProvider.Annotation", lambda: obj.ViewObject.Annotation),
            ("ViewProvider.addDisplayMode", lambda: obj.ViewObject.addDisplayMode(temp_sep, "Tmp")),
            ("AxisOrigin.Node", lambda: axis_origin.Node),
            ("LinkView.RootNode", lambda: link_view.RootNode),
            ("View3D.getSceneGraph", lambda: VIEW.getSceneGraph()),
            ("View3D.getCameraNode", lambda: VIEW.getCameraNode()),
            ("View3D.dumpNode", lambda: VIEW.dumpNode(temp_sep)),
            ("Viewer.getSceneGraph", lambda: viewer.getSceneGraph()),
            ("Viewer.getSoRenderManager", lambda: viewer.getSoRenderManager()),
            ("Viewer.getSoEventManager", lambda: viewer.getSoEventManager()),
            ("Gui.subgraphFromObject", lambda: Gui.subgraphFromObject(obj)),
            ("Gui.exportSubgraph", lambda: Gui.exportSubgraph(temp_sep, io.BytesIO(), "IV")),
            ("Gui.coinRemoveAllChildren", lambda: Gui.coinRemoveAllChildren(temp_sep)),
            ("Gui.applyElementColorOverride", lambda: Gui.applyElementColorOverride(temp_sep, {})),
        ]
        for label, fn in checks:
            try:
                fn()
            except ImportError as exc:
                assert "pivy.coin" in str(exc), f"{label}: unexpected message: {exc}"
            else:
                raise AssertionError(f"{label}: expected ImportError when pivy.coin is blocked")
finally:
    temp_sep.unref()
)PY"
    );
}

}  // namespace
