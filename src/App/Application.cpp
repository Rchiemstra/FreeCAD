// SPDX-License-Identifier: LGPL-2.1-or-later

/***************************************************************************
 *   Copyright (c) 2002 Jürgen Riegel <juergen.riegel@web.de>              *
 *                                                                         *
 *   This file is part of the FreeCAD CAx development system.              *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU Library General Public License (LGPL)   *
 *   as published by the Free Software Foundation; either version 2 of     *
 *   the License, or (at your option) any later version.                   *
 *   for detail see the LICENCE text file.                                 *
 *                                                                         *
 *   FreeCAD is distributed in the hope that it will be useful,            *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU Library General Public License for more details.                  *
 *                                                                         *
 *   You should have received a copy of the GNU Library General Public     *
 *   License along with FreeCAD; if not, write to the Free Software        *
 *   Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  *
 *   USA                                                                   *
 *                                                                         *
 ***************************************************************************/

#include <FCConfig.h>

# if defined(FC_OS_LINUX) || defined(FC_OS_MACOSX) || defined(FC_OS_BSD)
#  include <unistd.h>
#  include <pwd.h>
#  include <sys/types.h>
# elif defined(__MINGW32__)
#  undef WINVER
#  define WINVER 0x502 // needed for SetDllDirectory
#  include <Windows.h>
# endif

# include <boost/algorithm/string.hpp>
# include <boost/program_options.hpp>
# include <boost/date_time/posix_time/posix_time.hpp>
# include <boost/scope_exit.hpp>
# include <chrono>
#include <format>
#include <limits>
# include <optional>
# include <memory>
# include <utility>
# include <set>
# include <string>
# include <string_view>
# include <list>
# include <algorithm>
# include <iostream>
# include <map>
# include <tuple>
# include <vector>

#ifdef FC_OS_WIN32
# include <Shlobj.h>
# include <codecvt>
#endif

#if defined(FC_OS_BSD)
#include <sys/param.h>
#include <sys/sysctl.h>
#endif

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QProcessEnvironment>
#include <QSettings>
#include <QStandardPaths>
#include <LibraryVersions.h>

#include <App/MaterialPy.h>
#include <App/MetadataPy.h>
// FreeCAD Base headers
#include <Base/AxisPy.h>
#include <Base/BaseClass.h>
#include <Base/BoundBoxPy.h>
#include <Base/CrashReporter/Manager.h>
#include <Base/CrashReporter/Writer.h>
#include <Base/ConsoleObserver.h>
#include <Base/ServiceProvider.h>
#include <Base/CoordinateSystemPy.h>
#include <Base/Exception.h>
#include <Base/ExceptionFactory.h>
#include <Base/FileInfo.h>
#include <Base/GeometryPyCXX.h>
#include <Base/CrashReporter/CrashFramePy.h>
#include <Base/CrashReporter/CrashReportPy.h>
#include <Base/Interpreter.h>
#include <Base/MatrixPy.h>
#include <Base/NumericFormatting.h>
#include <Base/QuantityPy.h>
#include <Base/ParameterPy.h>
#include <Base/Persistence.h>
#include <Base/PlacementPy.h>
#include <Base/PrecisionPy.h>
#include <Base/ProgressIndicatorPy.h>
#include <Base/RotationPy.h>
#include <Base/ConsoleModulePy.h>
#include <Base/UniqueNameManager.h>
#include <Base/TimeInfo.h>
#include <Base/SystemHandler.h>
#include <Base/Tools.h>
#include <Base/Translate.h>
#include <Base/Type.h>
#include <Base/TypePy.h>
#include <Base/UnitPy.h>
#include <Base/UnitsApi.h>
#include <Base/UnitsModulePy.h>
#include <Base/VectorPy.h>

#include "Annotation.h"
#include "Application.h"
#include "ApplicationDirectories.h"
#include "ApplicationDirectoriesPy.h"
#include "ApplicationPy.h"
#include "CleanupProcess.h"
#include "CollaborationRegistry.h"
#include "FreeCADModulePy.h"
#include "ComplexGeoData.h"
#include "ConsoleQtBridge.h"
#include "TranslationQtBridge.h"
#include "Services.h"
#include "Document.h"
#include "private/DocumentP.h"
#include "private/LinkSearchReads.h"
#include "private/RecomputeBacklinkTarget.h"
#include "DocumentExecutionLane.h"
#include "DocumentRevisionIndex.h"
#include "DocumentObjectFileIncluded.h"
#include "DocumentObjectGroup.h"
#include "DocumentObjectGroupPy.h"
#include "DocumentObserver.h"
#include "DocumentPy.h"
#include "DocumentSettingsPy.h"
#include "DocumentCollaborationService.h"
#include "DocumentLifetimeSnapshot.h"
#include "MutationClassification.h"
#include "ExpressionParser.h"
#include "FeatureTest.h"
#include "RecoverySnapshot.h"
#include "RecomputeHandlePy.h"
#include "FeaturePython.h"
#include "GeoFeature.h"
#include "GeoFeatureGroupExtension.h"
#include "ImagePlane.h"
#include "InventorObject.h"
#include "Link.h"
#include "LinkBaseExtensionPy.h"
#include "VarSet.h"
#include "MaterialObject.h"
#include "MeasureManagerPy.h"
#include "Origin.h"
#include "Datums.h"
#include "OriginGroupExtension.h"
#include "OriginGroupExtensionPy.h"
#include "ProgramInformation.h"
#include "SuppressibleExtension.h"
#include "Part.h"
#include "GeoFeaturePy.h"
#include "GeometryJobManager.h"
#include "GeometryProcessBackend.h"
#include "GeometryWorkerMain.h"
#include "Placement.h"
#include "ProgramOptionsUtilities.h"
#include "Property.h"
#include "PropertyContainer.h"
#include "PropertyExpressionEngine.h"
#include "PropertyFile.h"
#include "PropertyLinks.h"
#include "PropertyPythonObject.h"
#include "PreparedEditExecutor.h"
#include "StringHasherPy.h"
#include "StringIDPy.h"
#include "TextDocument.h"
#include "Transactions.h"
#include "VRMLObject.h"

#include <Base/Version.h>
#include "Branding.h"


// scriptings (scripts are built-in but can be overridden by command line option)
#include <App/InitScript.h>
#include <App/TestScript.h>
#include <App/DiffScript.h>
#include <App/CMakeScript.h>

#include "SafeMode.h"

#ifdef FC_OS_WIN32
#include <windows.h>
#endif

std::optional<std::string> getenvUTF8(const char* name) {
#ifdef FC_OS_WIN32
    int wideLength = MultiByteToWideChar(CP_UTF8, 0, name, -1, nullptr, 0);
    std::wstring wideName(wideLength ? wideLength - 1 : 0, L'\0');
    if (wideLength) {
        MultiByteToWideChar(CP_UTF8, 0, name, -1, wideName.data(), wideLength);
    }

    DWORD needed = GetEnvironmentVariableW(wideName.c_str(), nullptr, 0);
    if (needed == 0) {
        return std::nullopt;
    }

    std::wstring wideValue(needed, L'\0');
    DWORD written = GetEnvironmentVariableW(wideName.c_str(), wideValue.data(), needed);
    if (written == 0) {
        return std::nullopt;
    }
    wideValue.resize(written);
    return Base::Tools::wstringToString(wideValue);
#else
    if (const char* v = std::getenv(name)) {
        return std::string(v);
    }
    return std::nullopt;
#endif
}

FC_LOG_LEVEL_INIT("App", true, true)

using namespace App;
namespace sp = std::placeholders;
namespace fs = std::filesystem;

namespace
{


void reportIrrevocableCloseFailure(const char* phase, const char* detail) noexcept
{
    try {
        Base::Console().error(
            "Document close {} failed after the Closing boundary: {}\n", phase, detail);
    }
    catch (...) {
        // Closing is irrevocable. Diagnostics must never become a second
        // failure that interrupts destruction or gate cleanup.
    }
}

template<class Callable>
void runIrrevocableCloseStep(const char* phase, Callable&& callable) noexcept
{
    try {
        std::forward<Callable>(callable)();
    }
    catch (const Base::Exception& exception) {
        reportIrrevocableCloseFailure(phase, exception.what());
    }
    catch (const std::exception& exception) {
        reportIrrevocableCloseFailure(phase, exception.what());
    }
    catch (...) {
        reportIrrevocableCloseFailure(phase, "unknown exception");
    }
}

Py::Object canonicalPythonPath(const Py::Module& osPath, const Py::Object& path)
{
    Py::Tuple realArgs(1);
    realArgs.setItem(0, path);
    Py::Tuple normArgs(1);
    normArgs.setItem(0, osPath.callMemberFunction("realpath", realArgs));
    return osPath.callMemberFunction("normcase", normArgs);
}

bool tryLoadPythonStartupModule(const std::string& moduleName, const std::string& filePath)
{
    Base::PyGILStateLocker locker;
    try {
        Py::Module importlibUtil(PyImport_ImportModule("importlib.util"), true);
        Py::Module osPath(PyImport_ImportModule("os.path"), true);

        Py::Tuple specArgs(2);
        specArgs.setItem(0, Py::String(moduleName));
        specArgs.setItem(1, Py::String(filePath));
        Py::Object spec = importlibUtil.callMemberFunction("spec_from_file_location", specArgs);
        if (spec.isNone()) {
            return false;
        }

        Py::Dict modules(PyImport_GetModuleDict(), false);
        Py::String pyName(moduleName);
        const bool hadExisting = modules.hasKey(pyName);
        if (hadExisting) {
            Py::Object existing = modules.getItem(pyName);
            if (existing.hasAttr("__file__")) {
                Py::Object existingFile = existing.getAttr("__file__");
                if (existingFile.isString()) {
                    Py::Object origin = spec.getAttr("origin");
                    Py::Object existingCanonical = canonicalPythonPath(osPath, existingFile);
                    Py::Object targetCanonical = canonicalPythonPath(osPath, origin);
                    if (existingCanonical == targetCanonical) {
                        return true;
                    }
                }
            }
        }

        Py::Tuple modArgs(1);
        modArgs.setItem(0, spec);
        Py::Object module = importlibUtil.callMemberFunction("module_from_spec", modArgs);
        Py::Object loader = spec.getAttr("loader");
        Py::Tuple execArgs(1);
        execArgs.setItem(0, module);

        if (!hadExisting) {
            modules.setItem(pyName, module);
            try {
                loader.callMemberFunction("exec_module", execArgs);
            }
            catch (...) {
                PyObject* ptype = nullptr;
                PyObject* pvalue = nullptr;
                PyObject* ptraceback = nullptr;
                PyErr_Fetch(&ptype, &pvalue, &ptraceback);
                PyDict_DelItem(modules.ptr(), pyName.ptr());
                PyErr_Clear();
                PyErr_Restore(ptype, pvalue, ptraceback);
                throw;
            }
        }
        else {
            loader.callMemberFunction("exec_module", execArgs);
        }
        return true;
    }
    catch (Py::BaseException&) {
        if (PyErr_ExceptionMatches(PyExc_SystemExit)) {
            throw Base::SystemExitException();
        }
        throw Base::PyException();
    }
}

}  // namespace

//==========================================================================
// Application
//==========================================================================

Base::Reference<ParameterManager> Application::_pcSysParamMngr;
Base::Reference<ParameterManager> Application::_pcUserParamMngr;
Base::ConsoleObserverStd  *Application::_pConsoleObserverStd = nullptr;
Base::ConsoleObserverFile *Application::_pConsoleObserverFile = nullptr;

AppExport std::map<std::string, std::string> Application::mConfig;
std::unique_ptr<ApplicationDirectories> Application::_appDirs;

//**************************************************************************
// Construction and destruction

// clang-format off
PyDoc_STRVAR(Base_doc,
    "The Base module contains the classes for the geometric basics\n"
    "like vector, matrix, bounding box, placement, rotation, axis, ...\n"
    );

// This is called via the PyImport_AppendInittab mechanism called
// during initialization, to make the built-in __FreeCADBase__
// module known to Python.
PyMODINIT_FUNC
init_freecad_base_module(void)
{
    static struct PyModuleDef BaseModuleDef = {
        PyModuleDef_HEAD_INIT,
        "__FreeCADBase__", Base_doc, -1,
        nullptr, nullptr, nullptr, nullptr, nullptr
    };
    return PyModule_Create(&BaseModuleDef);
}

PyMODINIT_FUNC
init_freecad_module(void)
{
    static struct PyModuleDef FreeCADModuleDef = {
        PyModuleDef_HEAD_INIT,
        "FreeCAD", App::FreeCADModulePy::moduleDocumentation(), -1,
        nullptr,
        nullptr, nullptr, nullptr, nullptr
    };
    PyObject* module = PyModule_Create(&FreeCADModuleDef);
    App::FreeCADModulePy::addModuleMethods(module);
    return module;
}

PyMODINIT_FUNC
init_image_module()
{
    static struct PyModuleDef ImageModuleDef = {
        PyModuleDef_HEAD_INIT,
        "Image", "", -1,
        nullptr,
        nullptr, nullptr, nullptr, nullptr
    };
    return PyModule_Create(&ImageModuleDef);
}
// clang-format on

Application::Application(std::map<std::string,std::string> &mConfig)
  : _mConfig(mConfig)
  , _collaborationRegistry(std::make_unique<CollaborationRegistry>())
{
    mpcPramManager["System parameter"] = _pcSysParamMngr;
    mpcPramManager["User parameter"] = _pcUserParamMngr;

    _preparedEditExecutor = std::make_unique<PreparedEditExecutor>();
    _geometryJobManager = std::make_unique<GeometryJobManager>();
    if (!Internal::geometryWorkerRequested()) {
        _geometryJobManager->startProcessBackend(
            Internal::applicationGeometryProcessBackendOptions());
    }
    setupPythonTypes();
}

Application::~Application()
{
    _geometryJobManager.reset();
    _preparedEditExecutor.reset();
}

void Application::setupPythonTypes()
{
    // setting up Python binding
    Base::PyGILStateLocker lock;
    PyObject* modules = PyImport_GetModuleDict();

    PyObject* pAppModule = PyImport_ImportModule ("FreeCAD");
    if (!pAppModule) {
        PyErr_Clear();
        pAppModule = init_freecad_module();
        PyDict_SetItemString(modules, "FreeCAD", pAppModule);
    }
    Py::Module(pAppModule).setAttr(std::string("ActiveDocument"),Py::None());

    // clang-format off
    static struct PyModuleDef ConsoleModuleDef = {
        PyModuleDef_HEAD_INIT,
        "__FreeCADConsole__", Base::ConsoleModulePy::moduleDocumentation(), -1,
        nullptr,
        nullptr, nullptr, nullptr, nullptr
    };
    PyObject* pConsoleModule = PyModule_Create(&ConsoleModuleDef);
    Base::ConsoleModulePy::addModuleMethods(pConsoleModule);

    // fake Image module
    PyObject* imageModule = init_image_module();
    PyDict_SetItemString(modules, "Image", imageModule);

    // introducing additional classes

    // NOTE: To finish the initialization of our own type objects we must
    // call PyType_Ready, otherwise we run into a segmentation fault, later on.
    // This function is responsible for adding inherited slots from a type's base class.
    Base::InterpreterSingleton::addType(&Base::VectorPy::Type, pAppModule, "Vector");
    Base::InterpreterSingleton::addType(&Base::MatrixPy::Type, pAppModule, "Matrix");
    Base::InterpreterSingleton::addType(&Base::BoundBoxPy::Type, pAppModule, "BoundBox");
    Base::InterpreterSingleton::addType(&Base::PlacementPy::Type, pAppModule, "Placement");
    Base::InterpreterSingleton::addType(&Base::RotationPy::Type, pAppModule, "Rotation");
    Base::InterpreterSingleton::addType(&Base::AxisPy::Type, pAppModule, "Axis");
    Base::InterpreterSingleton::addType(&Base::CrashReportPy::Type, pAppModule, "CrashReport");
    Base::InterpreterSingleton::addType(&Base::CrashFramePy::Type, pAppModule, "CrashFrame");

    // Note: Create an own module 'Base' which should provide the python
    // binding classes from the base module. At a later stage we should
    // remove these types from the FreeCAD module.

    PyObject* pBaseModule = PyImport_ImportModule ("__FreeCADBase__");
    if (!pBaseModule) {
        PyErr_Clear();
        pBaseModule = init_freecad_base_module();
        PyDict_SetItemString(modules, "__FreeCADBase__", pBaseModule);
    }

    setupPythonException(pBaseModule);


    // Python types
    Base::InterpreterSingleton::addType(&Base::VectorPy          ::Type,pBaseModule,"Vector");
    Base::InterpreterSingleton::addType(&Base::MatrixPy          ::Type,pBaseModule,"Matrix");
    Base::InterpreterSingleton::addType(&Base::BoundBoxPy        ::Type,pBaseModule,"BoundBox");
    Base::InterpreterSingleton::addType(&Base::PlacementPy       ::Type,pBaseModule,"Placement");
    Base::InterpreterSingleton::addType(&Base::RotationPy        ::Type,pBaseModule,"Rotation");
    Base::InterpreterSingleton::addType(&Base::AxisPy            ::Type,pBaseModule,"Axis");
    Base::InterpreterSingleton::addType(&Base::CoordinateSystemPy::Type,pBaseModule,"CoordinateSystem");
    Base::InterpreterSingleton::addType(&Base::TypePy            ::Type,pBaseModule,"TypeId");
    Base::InterpreterSingleton::addType(&Base::PrecisionPy       ::Type,pBaseModule,"Precision");

    Base::InterpreterSingleton::addType(&ApplicationDirectoriesPy::Type, pAppModule, "ApplicationDirectories");
    Base::InterpreterSingleton::addType(&MaterialPy::Type, pAppModule, "Material");
    Base::InterpreterSingleton::addType(&MetadataPy::Type, pAppModule, "Metadata");

    Base::InterpreterSingleton::addType(&MeasureManagerPy::Type, pAppModule, "MeasureManager");

    Base::InterpreterSingleton::addType(&StringHasherPy::Type, pAppModule, "StringHasher");
    Base::InterpreterSingleton::addType(&StringIDPy::Type, pAppModule, "StringID");

    // Add document types
    Base::InterpreterSingleton::addType(&PropertyContainerPy::Type, pAppModule, "PropertyContainer");
    Base::InterpreterSingleton::addType(&ExtensionContainerPy::Type, pAppModule, "ExtensionContainer");
    Base::InterpreterSingleton::addType(&DocumentPy::Type, pAppModule, "Document");
    Base::InterpreterSingleton::addType(&DocumentSettingsPy::Type, pAppModule, "DocumentSettings");
    Base::InterpreterSingleton::addType(&RecomputeHandlePy::Type, pAppModule, "RecomputeHandle");
    Base::InterpreterSingleton::addType(&DocumentObjectPy::Type, pAppModule, "DocumentObject");
    Base::InterpreterSingleton::addType(&DocumentObjectGroupPy::Type, pAppModule, "DocumentObjectGroup");
    Base::InterpreterSingleton::addType(&GeoFeaturePy::Type, pAppModule, "GeoFeature");

    // Add extension types
    Base::InterpreterSingleton::addType(&ExtensionPy::Type, pAppModule, "Extension");
    Base::InterpreterSingleton::addType(&DocumentObjectExtensionPy::Type, pAppModule, "DocumentObjectExtension");
    Base::InterpreterSingleton::addType(&GroupExtensionPy::Type, pAppModule, "GroupExtension");
    Base::InterpreterSingleton::addType(&GeoFeatureGroupExtensionPy::Type, pAppModule, "GeoFeatureGroupExtension");
    Base::InterpreterSingleton::addType(&OriginGroupExtensionPy::Type, pAppModule, "OriginGroupExtension");
    Base::InterpreterSingleton::addType(&LinkBaseExtensionPy::Type, pAppModule, "LinkBaseExtension");

    Base::ParameterGrpPy::init_type();
    Base::InterpreterSingleton::addType(Base::ParameterGrpPy::type_object(),
        pAppModule, "ParameterGrp");

    //insert Base and Console
    Py_INCREF(pBaseModule);
    PyModule_AddObject(pAppModule, "Base", pBaseModule);
    Py_INCREF(pConsoleModule);
    PyModule_AddObject(pAppModule, "Console", pConsoleModule);

    // Translate module
    PyObject* pTranslateModule = Base::Interpreter().addModule(new Base::Translate);
    Py_INCREF(pTranslateModule);
    PyModule_AddObject(pAppModule, "Qt", pTranslateModule);

    //insert Units module
    static struct PyModuleDef UnitsModuleDef = {
        PyModuleDef_HEAD_INIT,
        "Units", Base::UnitsModulePy::moduleDocumentation(), -1,
        nullptr,
        nullptr, nullptr, nullptr, nullptr
    };
    PyObject* pUnitsModule = PyModule_Create(&UnitsModuleDef);
    Base::UnitsModulePy::addModuleMethods(pUnitsModule);
    Base::InterpreterSingleton::addType(&Base::QuantityPy  ::Type,pUnitsModule,"Quantity");
    // make sure to set the 'nb_true_divide' slot
    Base::InterpreterSingleton::addType(&Base::UnitPy      ::Type,pUnitsModule,"Unit");

    Py_INCREF(pUnitsModule);
    PyModule_AddObject(pAppModule, "Units", pUnitsModule);

    Base::ProgressIndicatorPy::init_type();
    Base::InterpreterSingleton::addType(Base::ProgressIndicatorPy::type_object(),
        pBaseModule,"ProgressIndicator");

    Base::Vector2dPy::init_type();
    Base::InterpreterSingleton::addType(Base::Vector2dPy::type_object(),
        pBaseModule,"Vector2d");

    // clang-format on
}

/*
 * Define custom Python exception types
 */
void Application::setupPythonException(PyObject* module)
{
    auto setup = [&module, str {"Base."}](const std::string& ename, auto pyExcType) {
        auto exception = PyErr_NewException((str + ename).c_str(), pyExcType, nullptr);
        Py_INCREF(exception);
        PyModule_AddObject(module, ename.c_str(), exception);
        return exception;
    };

    Base::PyExc_FC_GeneralError = setup("FreeCADError", PyExc_RuntimeError);
    Base::PyExc_FC_FreeCADAbort = setup("FreeCADAbort", PyExc_BaseException);
    Base::PyExc_FC_XMLBaseException = setup("XMLBaseException", PyExc_Exception);
    Base::PyExc_FC_XMLParseException = setup("XMLParseException", Base::PyExc_FC_XMLBaseException);
    Base::PyExc_FC_XMLAttributeError = setup("XMLAttributeError", Base::PyExc_FC_XMLBaseException);
    Base::PyExc_FC_UnknownProgramOption = setup("UnknownProgramOption", PyExc_BaseException);
    Base::PyExc_FC_BadFormatError = setup("BadFormatError", Base::PyExc_FC_GeneralError);
    Base::PyExc_FC_BadGraphError = setup("BadGraphError", Base::PyExc_FC_GeneralError);
    Base::PyExc_FC_ExpressionError = setup("ExpressionError", Base::PyExc_FC_GeneralError);
    Base::PyExc_FC_ParserError = setup("ParserError", Base::PyExc_FC_GeneralError);
    Base::PyExc_FC_CADKernelError = setup("CADKernelError", Base::PyExc_FC_GeneralError);
    Base::PyExc_FC_PropertyError = setup("PropertyError", PyExc_AttributeError);
    Base::PyExc_FC_AbortIOException = setup("AbortIOException", PyExc_BaseException);
}

//**************************************************************************
// Interface

#ifdef FREECAD_DOCUMENTFILEWRITER_TEST_API
namespace
{
std::atomic<void (*)()> documentPathCacheTestHook {nullptr};
}
namespace App::Internal
{
AppExport void setDocumentPathCacheTestHook(void (*hook)()) noexcept
{
    documentPathCacheTestHook.store(hook);
}
}  // namespace App::Internal

std::size_t Internal::documentConstructionLifetimeCountForTesting()
{
    auto& app = GetApplication();
    std::lock_guard lock(app._collaborationServiceLifetimeMutex);
    return app._collaborationServiceLifetimeGates.size();
}
std::size_t Internal::documentConstructionActiveLifetimeCountForTesting()
{
    auto& app = GetApplication();
    std::lock_guard lock(app._collaborationServiceLifetimeMutex);
    return app._activeCollaborationServiceLifetimeGates.size();
}
std::shared_ptr<Internal::CollaborationServiceLifetimeGate>
Internal::documentConstructionGateForTesting(Document& doc)
{
    return GetApplication().collaborationServiceLifetimeGate(doc.collaborationService());
}
bool Internal::documentConstructionRegisteredForTesting(const DocumentCollaborationService* service)
{
    auto& app = GetApplication();
    std::lock_guard lock(app._collaborationServiceLifetimeMutex);
    return app._collaborationServiceLifetimeGates.contains(service);
}
#endif

namespace
{
struct ActiveDocumentCreationReservation
{
    explicit ActiveDocumentCreationReservation(
        std::shared_ptr<Internal::CollaborationServiceLifetimeGate> lifetimeGate)
        : gate(std::move(lifetimeGate))
    {
        std::lock_guard lock(gate->mutex);
        ++gate->creationReservations;
    }

    ~ActiveDocumentCreationReservation()
    {
        std::lock_guard lock(gate->mutex);
        --gate->creationReservations;
    }

    std::shared_ptr<Internal::CollaborationServiceLifetimeGate> gate;
};

std::map<std::string, Document*>::const_iterator findDocumentEntryLocked(
    const std::map<std::string, Document*>& docMap,
    std::string_view name
)
{
    // Callers reject empty names before calling; Base::Tools::getIdentifier("") is "_".
    const std::string key(name);
    if (const auto pos = docMap.find(key); pos != docMap.end()) {
        return pos;
    }
    const std::string cleanName = Base::Tools::getIdentifier(name);
    if (cleanName == key) {
        return docMap.end();
    }
    return docMap.find(cleanName);
}
}  // namespace

Document* Application::newDocument(const char * proposedName, const char * proposedLabel, DocumentInitFlags CreateFlags)
{
    enforceCollaborationLifecycleMutationAllowed();

    bool isUsingDefaultName = Base::Tools::isNullOrEmpty(proposedName);
    // get a valid name anyway!
    if (isUsingDefaultName) {
        proposedName = "Unnamed";
    }
    std::string name(getUniqueDocumentName(proposedName, CreateFlags.temporary));

    // return the temporary document if it exists
    if (CreateFlags.temporary) {
        std::lock_guard lock(_collaborationServiceLifetimeMutex);
        auto it = DocMap.find(name);
        if (it != DocMap.end() && it->second->testStatus(Document::TempDoc)) {
            return it->second;
        }
    }

    if (isClosingAll()) {
        throw Base::RuntimeError("Cannot create a document while closing all documents");
    }

    // Determine the document's Label
    std::string label;
    if (!Base::Tools::isNullOrEmpty(proposedLabel)) {
        // If a label is supplied it is used even if not unique
        label = proposedLabel;
    }
    else {
        label = isUsingDefaultName ? QObject::tr("Unnamed").toStdString() : proposedName;

        bool hasDocuments;
        {
            std::lock_guard lock(_collaborationServiceLifetimeMutex);
            hasDocuments = !DocMap.empty();
        }
        if (hasDocuments) {
            Base::UniqueNameManager names;
            for (const auto& handle : Internal::DocumentLifetimeHandle::snapshot(*this)) {
                if (auto admission = handle.admit()) {
                    names.addExactName(admission->document()->Label.getValue());
                }
            }
            label = names.makeUniqueName(label);
        }
    }
    // create the FreeCAD document
    // Observers may schedule owner-thread work as soon as the document is published.
    // Install the bootstrap label as constructor state before exposing the document.
    auto deleteUnpublishedDocument = [](Document* value) { delete value; };
    std::unique_ptr<Document, decltype(deleteUnpublishedDocument)> ownedDocument(
        new Document(name.c_str(), label.c_str()), deleteUnpublishedDocument);
    auto* doc = ownedDocument.get();

    std::shared_ptr<ActiveDocumentCreationReservation> creationReservation;
    DocumentIdentity collaborationIdentity;
    try {
        doc->setStatus(Document::TempDoc, CreateFlags.temporary);
        collaborationIdentity = _collaborationRegistry->registerDocument(*doc);
        doc->collaborationRevisions().bindDocumentIdentity(collaborationIdentity.instanceId,
                                                           collaborationIdentity.lifecycleEpoch);
        doc->startExecutionLane(
            {collaborationIdentity.instanceId, collaborationIdentity.lifecycleEpoch});
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
        Internal::invokeDocumentRegistrationTestHook(2);
#endif
        //NOLINTBEGIN
        // clang-format off
        // Wire the document signals before publication so a document that
        // becomes visible to other threads is already fully connected.
        doc->signalBeforeChange.connect(std::bind(&Application::slotBeforeChangeDocument, this, sp::_1, sp::_2));
        doc->signalChanged.connect(std::bind(&Application::slotChangedDocument, this, sp::_1, sp::_2));
        doc->signalNewObject.connect(std::bind(&Application::slotNewObject, this, sp::_1));
        doc->signalDeletedObject.connect(std::bind(&Application::slotDeletedObject, this, sp::_1));
        doc->signalBeforeChangeObject.connect(std::bind(&Application::slotBeforeChangeObject, this, sp::_1, sp::_2));
        doc->signalChangedObject.connect(std::bind(&Application::slotChangedObject, this, sp::_1, sp::_2));
        doc->signalRelabelObject.connect(std::bind(&Application::slotRelabelObject, this, sp::_1));
        doc->signalActivatedObject.connect(std::bind(&Application::slotActivatedObject, this, sp::_1));
        doc->signalUndo.connect(std::bind(&Application::slotUndoDocument, this, sp::_1));
        doc->signalRedo.connect(std::bind(&Application::slotRedoDocument, this, sp::_1));
        doc->signalRecomputedObject.connect(std::bind(&Application::slotRecomputedObject, this, sp::_1));
        doc->signalRecomputed.connect(std::bind(&Application::slotRecomputed, this, sp::_1));
        doc->signalBecameStable.connect(std::bind(&Application::slotBecameStableDocument, this, sp::_1));
        doc->signalBeforeRecompute.connect(std::bind(&Application::slotBeforeRecompute, this, sp::_1));
        doc->signalOpenTransaction.connect(std::bind(&Application::slotOpenTransaction, this, sp::_1, sp::_2));
        doc->signalCommitTransaction.connect(std::bind(&Application::slotCommitTransaction, this, sp::_1));
        doc->signalAbortTransaction.connect(std::bind(&Application::slotAbortTransaction, this, sp::_1));
        doc->signalStartSave.connect(std::bind(&Application::slotStartSaveDocument, this, sp::_1, sp::_2));
        doc->signalFinishSave.connect(std::bind(&Application::slotFinishSaveDocument, this, sp::_1, sp::_2));
        doc->signalChangePropertyEditor.connect(std::bind(&Application::slotChangePropertyEditor, this, sp::_1, sp::_2));
        // clang-format on
        //NOLINTEND
        doc->setCollaborationRevisionPublicationSuppressed(false);
        auto* service = &doc->collaborationService();
        creationReservation = std::make_shared<ActiveDocumentCreationReservation>(
            collaborationServiceLifetimeGate(*service));
        activateCollaborationServiceLifetime(*service, name, *doc);
    }
    catch (...) {
        creationReservation.reset();
        auto* service = &doc->collaborationService();
        auto gate = collaborationServiceLifetimeGate(*service);
        if (gate) {
            std::lock_guard lock(gate->mutex);
            gate->sealed = true;
        }
        _collaborationRegistry->discardUnpublishedDocument(*doc);
        ownedDocument.reset();
        if (gate) {
            std::lock_guard lock(gate->mutex);
            gate->document = nullptr;
        }
        unregisterCollaborationServiceLifetime(service);
        throw;
    }
    ownedDocument.release();

    std::optional<Internal::DocumentLifetimeHandle> previousActive;
    std::optional<DocumentIdentity> previousActiveIdentity;
    if (CreateFlags.temporary) {
        previousActive = Internal::DocumentLifetimeHandle::active(*this);
        if (previousActive) {
            if (auto admission = previousActive->admit()) {
                previousActiveIdentity = admission->identity();
            }
        }
    }

    // (temporarily) make this the active document for the upcoming notifications.
    // Signal NewDocument rather than ActiveDocument (which is what setActiveDocument would do)
    selectCreatedDocumentActive(*doc, collaborationIdentity, creationReservation->gate);
    // Gui observers create Qt documents/views; marshal onto the GUI thread the
    // same way notifyDocumentPreDelete does for teardown.
    if (MainThreadSignalConfig::hasHooks() && !MainThreadSignalConfig::isMainThread()) {
        MainThreadSignalConfig::invoke(
            [this, doc, createView = CreateFlags.createView]() {
                signalNewDocument(*doc, createView);
            },
            true);
    }
    else {
        signalNewDocument(*doc, CreateFlags.createView);
    }

    // Restore the previous active document only when the temporary document is
    // still selected and the previous document still has its captured identity.
    if (previousActiveIdentity) {
        restoreActiveDocumentSelection(*previousActive, *previousActiveIdentity, *doc);
    }
    creationReservation.reset();
    return doc;
}

void Application::notifyDocumentPreDelete(const Document& doc)
{
    if (MainThreadSignalConfig::hasHooks() && !MainThreadSignalConfig::isMainThread()) {
        MainThreadSignalConfig::invoke([this, &doc]() { signalDeleteDocument(doc); }, true);
        return;
    }
    signalDeleteDocument(doc);
}

bool Application::closeDocument(const Document* doc)
{
    return closeDocument(doc->getName());
}

struct Application::DocumentCloseAdmission
{
    DocumentCloseAdmission(Application& app, Document& document)
        : document(document)
        , service(&document.collaborationService())
        , gate(app.collaborationServiceLifetimeGate(*service))
    {
        if (!gate) {
            throw Base::RuntimeError(
                "Document collaboration lifetime gate is missing during close");
        }
    }

    ~DocumentCloseAdmission()
    {
        // Unseal before cancelApplicationClose() wakes the owner thread.
        if (unsealOnRefusal) {
            std::lock_guard lock(gate->mutex);
            gate->sealed = false;
            gate->changed.notify_all();
        }
        if (cancelLaneOnRefusal) {
            lane->cancelApplicationClose();
        }
    }

    static bool isTransientlyBlocked(const Document& document)
    {
        return document.collaborationStableNotificationActive();
    }

    static bool isBlocked(const Document& document)
    {
        return document.collaborationStableNotificationActive()
            || document.collaborationPendingRemovalProcessing()
            || document.propertyMutationFrameActive() || document.isTransactionLocked()
            || document.isCloseExcluded();
    }

    bool tryClaim(bool onGuiThread, bool* retryWhenStable)
    {
        const auto refuseRetryWhenStable = [&] {
            if (retryWhenStable) {
                *retryWhenStable = true;
            }
            return false;
        };
        // A recursive close cannot drain its own lifetime admission, and a
        // creating document keeps its gate reserved until delivery finishes.
        if (isBlockedByAdmission()) {
            return false;
        }
        serialized = std::unique_lock(document.collaborationCommitMutex(), std::try_to_lock);
        if (!serialized || isBlocked(document)) {
            return false;
        }

        lane = document.executionLane();
        if (lane) {
            if (!lane->tryBeginApplicationClose()) {
                return false;
            }
            cancelLaneOnRefusal = true;
        }

        // Headless close can drain admitted calls after publishing Closing.
        // On the GUI thread they may need the event loop we are running in.
        if (onGuiThread) {
            std::lock_guard lock(gate->mutex);
            if (gate->activeAccesses != 0) {
                return refuseRetryWhenStable();
            }
            gate->sealed = true;
            unsealOnRefusal = true;
        }

        if (document.propertyMutationFrameActive()) {
            return false;
        }
        if (!documentCloseAllowedByAtomicPresentationAdmission(document)) {
            return refuseRetryWhenStable();
        }
        return true;
    }

    void publishClosing(
        const CollaborationRegistry::PreparedDocumentClose& prepared,
        bool notifyBeforeSealing = true)
    {
        // The registry has already published Closing. Rollback ends here.
        cancelLaneOnRefusal = false;
        document.setCollaborationRevisionPublicationSuppressed(true);
        const auto& identity = prepared.closingIdentity;
        runIrrevocableCloseStep("Closing revision binding", [&] {
            document.collaborationRevisions().bindDocumentIdentity(
                identity.instanceId,
                identity.lifecycleEpoch);
        });
        if (notifyBeforeSealing) {
            notifyClosingTestHook();
        }
        if (!unsealOnRefusal) {
            std::lock_guard lock(gate->mutex);
            gate->sealed = true;
        }
        unsealOnRefusal = false;
    }

    static void notifyClosingTestHook()
    {
        if (const auto hook = _postMarkCollaborationClosingTestHook.load(
                std::memory_order_acquire)) {
            runIrrevocableCloseStep("post-Closing hook", hook);
        }
    }

    void releaseSerialization()
    {
        serialized.unlock();
    }

    void commitLane() const
    {
        // Drop queued dispatch outside any document serialization lock.
        // Their captures can need Python or hold a lifetime admission.
        if (lane) {
            lane->commitApplicationClose();
        }
    }

    void drainAccess() const
    {
        {
            std::unique_lock lock(gate->mutex);
            if (gate->activeAccesses != 0 && Py_IsInitialized() != 0
                && PyGILState_Check() != 0) {
                // Admitted calls may need Python before they can release
                // their pins. Reacquire the GIL after dropping the gate lock.
                lock.unlock();
                Base::PyGILStateRelease releaseGil;
                std::unique_lock waitLock(gate->mutex);
                gate->changed.wait(waitLock, [&] { return gate->activeAccesses == 0; });
            }
            else {
                gate->changed.wait(lock, [&] { return gate->activeAccesses == 0; });
            }
        }
        if (const auto hook = _postCollaborationAccessDrainTestHook.load(
                std::memory_order_acquire)) {
            runIrrevocableCloseStep("post-drain hook", hook);
        }
    }

    Document& document;
    DocumentCollaborationService* const service;

private:
    bool isBlockedByAdmission() const
    {
        std::lock_guard lock(gate->mutex);
        return gate->accessOwners.contains(std::this_thread::get_id())
            || gate->creationReservations != 0;
    }

    const std::shared_ptr<Internal::CollaborationServiceLifetimeGate> gate;
    std::unique_lock<std::recursive_mutex> serialized;
    DocumentExecutionLane* lane {nullptr};
    bool cancelLaneOnRefusal {false};
    bool unsealOnRefusal {false};
};

bool Application::closeDocument(const char* name)
{
    return closeDocument(name, nullptr);
}

bool Application::closeDocument(const char* name, bool* retryWhenStable)
{
    if (retryWhenStable) {
        *retryWhenStable = false;
    }
    if (isClosingAll()) {
        return false;
    }
    if (Base::Tools::isNullOrEmpty(name)) {
        return false;
    }
    std::string resolvedName;
    {
        std::lock_guard lock(_collaborationServiceLifetimeMutex);
        const auto pos = findDocumentEntryLocked(DocMap, name);
        if (pos == DocMap.end()) {
            return false;
        }
        resolvedName = pos->first;
    }
    name = resolvedName.c_str();
    // Resolve through registered lifetime gates before dereferencing a document.
    std::unique_ptr<DocumentCollaborationService::LifecyclePin> provisionalPin;
    std::shared_ptr<Internal::CollaborationServiceLifetimeGate> targetGate;
    for (const auto& gate : activeCollaborationServiceLifetimeGates()) {
        // Metadata is installed before activation and its document name is immutable.
        if (!gate->fileNameState || gate->fileNameState->documentName != name) {
            continue;
        }
        auto candidate = std::make_unique<DocumentCollaborationService::LifecyclePin>(gate);
        if (*candidate) {
            provisionalPin = std::move(candidate);
            targetGate = gate;
            break;
        }
    }
    if (!provisionalPin) {
        return false;
    }
    auto* document = provisionalPin->document();
    if (getDocument(name) != document) {
        return false;
    }
    if (DocumentCloseAdmission::isBlocked(*document)) {
        if (retryWhenStable && DocumentCloseAdmission::isTransientlyBlocked(*document)) {
            *retryWhenStable = true;
        }
        return false;
    }
    const bool onGuiThread =
        MainThreadSignalConfig::hasHooks() && MainThreadSignalConfig::isMainThread();
    if (onGuiThread) {
        // Retire completed recovery pins before testing the lifetime gate.
        signalBeforeCloseDocumentLifecycleAdmission(*document);
    }

    DocumentCloseAdmission admission(*this, *document);
    {
        // Handoff the lookup pin under serialization, retaining it if a prior
        // close already published Closing and is draining admitted accesses.
        std::unique_lock serialized(admission.document.collaborationCommitMutex(), std::try_to_lock);
        if (!serialized) {
            return false;
        }
        {
            std::lock_guard lock(targetGate->mutex);
            if (targetGate->sealed) {
                return false;
            }
        }
        provisionalPin.reset();
        // The commit mutex is recursive; admission keeps its own lock after
        // this scoped handoff lock is released.
        if (!admission.tryClaim(onGuiThread, retryWhenStable)) {
            return false;
        }
    }
    if (const auto hook = _preCollaborationClosingTestHook.load(std::memory_order_acquire)) {
        hook();
    }
    if (admission.document.propertyMutationFrameActive()) {
        return false;
    }
    const auto preparedClose = _collaborationRegistry->prepareDocumentClose(admission.document);
    if (!preparedClose) {
        throw Base::RuntimeError("Document collaboration identity is missing during close");
    }
    admission.publishClosing(*preparedClose);
    admission.releaseSerialization();
    admission.commitLane();
    admission.drainAccess();

    Base::ConsoleRefreshDisabler disabler;
    finalizePreparedDocumentClose(name, *document, *preparedClose, admission.service);
    return true;
}

void Application::finalizePreparedDocumentClose(
    const std::string& documentName,
    Document& document,
    const CollaborationRegistry::PreparedDocumentClose& preparedClose,
    const DocumentCollaborationService* collaborationService
)
{
    // Trigger observers before removing the document from the internal map.
    // Some observers might rely on this document still being there.
    runIrrevocableCloseStep("pre-delete observer notification", [&] {
        notifyDocumentPreDelete(document);
    });

    runIrrevocableCloseStep("active-document reset", [&] {
        clearActiveDocumentSelectionIf(document);
    });
    // For exception-safety use a smart pointer
    std::unique_ptr<Document> delDoc(&document);
    {
        std::lock_guard lock(_collaborationServiceLifetimeMutex);
        // Close admission excludes another eraser, and publication cannot
        // replace this name while its entry remains present.
        DocMap.erase(documentName);
    }
    {
        std::lock_guard lock(_documentPathCacheMutex);
        std::erase_if(DocFileMap, [&document](const auto& entry) {
            return entry.second == &document;
        });
        ++_documentPathCacheGeneration;
    }
    std::optional<DocumentIdentity> closedIdentity;
    runIrrevocableCloseStep("Closed tombstone publication", [&] {
        closedIdentity = _collaborationRegistry->completePreparedDocumentClose(
            *delDoc, preparedClose);
    });
    if (!closedIdentity) {
        reportIrrevocableCloseFailure(
            "Closed tombstone publication",
            "document collaboration identity disappeared during close");
    }
    else {
        runIrrevocableCloseStep("Closed revision binding", [&] {
            delDoc->collaborationRevisions().bindDocumentIdentity(
                closedIdentity->instanceId,
                closedIdentity->lifecycleEpoch);
        });
    }


    // Trigger observers after removing the document from the internal map.
    runIrrevocableCloseStep(
        "post-delete observer notification", [&] { signalDeletedDocument(); });

    // Keep collaboration admission sealed until Document and its service have
    // actually been destroyed.
    delDoc.reset();
    runIrrevocableCloseStep("collaboration service unregister", [&] {
        unregisterCollaborationServiceLifetime(collaborationService);
    });
}

const CollaborationRegistry& Application::collaborationRegistry() const
{
    return *_collaborationRegistry;
}

DocumentIdentity Application::advanceDocumentCollaborationEpoch(
    Document& document,
    const RecoverySnapshotSaveOptions& recoveryOptions,
    std::string reason)
{
    if (!document.isCollaborationOwnerThread()) {
        if (auto* lane = document.executionLane()) {
            return lane->dispatchToOwner(
                [this, &document, &recoveryOptions, &reason]() {
                    return advanceDocumentCollaborationEpoch(
                        document, recoveryOptions, reason);
                },
                true,
                true);
        }
        throw Base::RuntimeError(
            "administrative collaboration recovery requires the document owner thread");
    }

    auto lifecycleAccess = document.collaborationService().pinDocumentAccess();
    if (!lifecycleAccess) {
        throw Base::RuntimeError(
            "administrative collaboration recovery cannot start while close is sealed");
    }

    if (getDocument(document.getName()) != &document) {
        throw Base::RuntimeError(
            "administrative collaboration recovery requires a live registered document");
    }

    std::vector<PreparedEditExecutionId> executionIds;
    DocumentIdentity advancedIdentity;
    bool lifecyclePinned = false;
    BOOST_SCOPE_EXIT_ALL(&) {
        if (lifecyclePinned) {
            document.finishCollaborationStableReadCapture();
        }
    };
    {
        std::lock_guard serialized(document.collaborationCommitMutex());
        const auto identity = _collaborationRegistry->identity(document);
        if (!identity || identity->state != DocumentLifecycleState::Live) {
            throw Base::RuntimeError(
                "administrative collaboration recovery targets a non-live document");
        }
        if (document.collaborationNotificationsReplaying()
            || document.collaborationStableReadBlocked()
            || document.collaborationLifecycleMutationBlocked()) {
            throw Base::RuntimeError(
                "administrative collaboration recovery requires a stable document boundary");
        }

        if (!writeRecoverySnapshotToTransientDir(document, recoveryOptions)) {
            throw Base::RuntimeError("failed to preserve administrative recovery snapshot");
        }

        // Reserve the only potentially-throwing lifecycle resource before
        // cancelling sessions. This prevents epoch exhaustion from leaving an
        // old live epoch with partially cancelled work.
        const auto reservedEpoch = _collaborationRegistry->reserveLifecycleEpoch();
        executionIds = document.collaborationService().cancelAllForLifecycle(
            std::move(reason));
        const auto advanced = _collaborationRegistry->advanceEpoch(document, reservedEpoch);
        if (!advanced) {
            throw Base::RuntimeError(
                "document collaboration epoch could not be advanced");
        }
        advancedIdentity = *advanced;
        document.collaborationRevisions().bindDocumentIdentity(
            advancedIdentity.instanceId,
            advancedIdentity.lifecycleEpoch);

        // Keep close/teardown excluded after releasing the serialization mutex
        // until executor jobs no longer retain results for the old epoch.
        document.beginCollaborationStableReadCapture();
        lifecyclePinned = true;
    }

    // Never acquire the executor queue while the document serialization
    // boundary is held. Old detached results are already stale by epoch.
    document.collaborationService().abandonLifecyclePreparations(executionIds);
    return advancedIdentity;
}

struct Internal::DocumentLifetimeHandle::Impl
{
    std::shared_ptr<Internal::CollaborationServiceLifetimeGate> gate;
    std::string name;

    static void resolveEntryLocked(
        const Application& application,
        const std::pair<const std::string, Document*>& entry,
        std::shared_ptr<Internal::CollaborationServiceLifetimeGate>& gate,
        std::string& name)
    {
        const auto found = std::ranges::find_if(
            application._activeCollaborationServiceLifetimeGates,
            [expected = entry.second](const auto& active) {
                return active.second->document == expected;
            }
        );
        if (found != application._activeCollaborationServiceLifetimeGates.end()) {
            gate = found->second;
            name = entry.first;
        }
    }

    static std::optional<DocumentLifetimeHandle> makeHandle(
        std::shared_ptr<Internal::CollaborationServiceLifetimeGate> gate, std::string name)
    {
        if (!gate) {
            return std::nullopt;
        }
        auto value = std::make_shared<Impl>();
        value->gate = std::move(gate);
        value->name = std::move(name);
        return DocumentLifetimeHandle(std::move(value));
    }
};

struct Internal::DocumentLifetimeAdmission::Impl
{
    explicit Impl(std::shared_ptr<Internal::CollaborationServiceLifetimeGate> lifetimeGate)
        : gate(std::move(lifetimeGate)), pin(gate)
    {}
    std::shared_ptr<Internal::CollaborationServiceLifetimeGate> gate;
    DocumentCollaborationService::LifecyclePin pin;
    DocumentIdentity identity;
};

Internal::DocumentLifetimeHandle::DocumentLifetimeHandle(std::shared_ptr<Impl> value)
    : impl(std::move(value))
{}

const std::string& Internal::DocumentLifetimeHandle::name() const noexcept
{
    return impl->name;
}

std::unique_ptr<Internal::DocumentLifetimeAdmission> Internal::DocumentLifetimeHandle::admit(
    std::optional<DocumentIdentity> expected) const
{
    auto access = std::make_unique<DocumentLifetimeAdmission::Impl>(impl->gate);
    auto* document = access->pin.document();
    if (!document) {
        return {};
    }
    const auto identity = GetApplication().collaborationRegistry().identity(*document);
    if (!identity || identity->state != DocumentLifecycleState::Live
        || (expected && *identity != *expected)) {
        return {};
    }
    access->identity = *identity;
    return std::unique_ptr<DocumentLifetimeAdmission>(
        new DocumentLifetimeAdmission(std::move(access)));
}

Internal::DocumentLifetimeAdmission::DocumentLifetimeAdmission(std::unique_ptr<Impl> value)
    : impl(std::move(value))
{}

Internal::DocumentLifetimeAdmission::~DocumentLifetimeAdmission() = default;

Document* Internal::DocumentLifetimeAdmission::document() const noexcept
{
    return impl->pin.document();
}

const DocumentIdentity& Internal::DocumentLifetimeAdmission::identity() const noexcept
{
    return impl->identity;
}

bool Internal::DocumentLifetimeAdmission::sealed() const
{
    std::lock_guard lock(impl->gate->mutex);
    return impl->gate->sealed;
}

std::vector<Internal::DocumentLifetimeHandle>
Internal::DocumentLifetimeHandle::snapshot(Application& application)
{
    auto gates = application.activeCollaborationServiceLifetimeGates();
    std::vector<DocumentLifetimeHandle> handles;
    handles.reserve(gates.size());
    for (auto& gate : gates) {
        auto value = std::make_shared<DocumentLifetimeHandle::Impl>();
        value->gate = std::move(gate);
        if (value->gate->fileNameState) {
            value->name = value->gate->fileNameState->documentName;
        }
        handles.push_back(DocumentLifetimeHandle(std::move(value)));
    }
    std::ranges::sort(handles, {}, &DocumentLifetimeHandle::name);
    return handles;
}

std::optional<Internal::DocumentLifetimeHandle>
Internal::DocumentLifetimeHandle::lookup(const Application& application, std::string_view name)
{
    if (name.empty()) {
        return std::nullopt;
    }
    std::shared_ptr<Internal::CollaborationServiceLifetimeGate> gate;
    std::string copiedName;
    {
        std::lock_guard lock(application._collaborationServiceLifetimeMutex);
        if (const auto document = findDocumentEntryLocked(application.DocMap, name);
            document != application.DocMap.end()) {
            Impl::resolveEntryLocked(application, *document, gate, copiedName);
        }
    }
    return Impl::makeHandle(std::move(gate), std::move(copiedName));
}

std::optional<Internal::DocumentLifetimeHandle>
Internal::DocumentLifetimeHandle::active(const Application& application)
{
    std::shared_ptr<Internal::CollaborationServiceLifetimeGate> gate;
    std::string copiedName;
    {
        std::lock_guard lock(application._collaborationServiceLifetimeMutex);
        if (Document* activeDocument = application._pActiveDoc) {
            const auto document = std::ranges::find_if(
                application.DocMap,
                [activeDocument](const auto& entry) { return entry.second == activeDocument; }
            );
            if (document != application.DocMap.end()) {
                Impl::resolveEntryLocked(application, *document, gate, copiedName);
            }
        }
    }
    return Impl::makeHandle(std::move(gate), std::move(copiedName));
}

void Application::selectCreatedDocumentActive(
    Document& document,
    const DocumentIdentity& identity,
    const std::shared_ptr<Internal::CollaborationServiceLifetimeGate>& gate)
{
    ActiveDocumentSelection selection;
    {
        std::lock_guard lock(_collaborationServiceLifetimeMutex);
        _pActiveDoc = &document;
        selection.generation = ++_activeDocumentSelectionGeneration;
        selection.gate = gate;
        selection.identity = identity;
    }
    publishActiveDocumentSelection(std::move(selection));
}

bool Application::restoreActiveDocumentSelection(
    const Internal::DocumentLifetimeHandle& previousHandle,
    const DocumentIdentity& previousIdentity,
    const Document& temporaryDocument)
{
    ActiveDocumentSelection selection;
    selection.notify = true;
    {
        auto admission = previousHandle.admit(previousIdentity);
        if (!admission) {
            return false;
        }
        std::lock_guard lock(_collaborationServiceLifetimeMutex);
        if (_pActiveDoc != &temporaryDocument) {
            return false;
        }
        _pActiveDoc = admission->document();
        selection.generation = ++_activeDocumentSelectionGeneration;
        selection.gate = previousHandle.impl->gate;
        selection.identity = admission->identity();
    }
    publishActiveDocumentSelection(std::move(selection));
    return true;
}

bool Application::closeAllDocuments()
{
    {
        std::lock_guard lock(_collaborationServiceLifetimeMutex);
        if (_isClosingAll) {
            return false;
        }
        _isClosingAll = true;
    }
    BOOST_SCOPE_EXIT_ALL(this) {
        std::lock_guard lock(_collaborationServiceLifetimeMutex);
        _isClosingAll = false;
    };
    const bool onGuiThread =
        MainThreadSignalConfig::hasHooks() && MainThreadSignalConfig::isMainThread();
    struct CloseEntry
    {
        std::string name;
        std::array<std::uint64_t, 6> fileChangeTokens;
        std::unique_ptr<DocumentCloseAdmission> admission;
        std::unique_ptr<Internal::DocumentLifetimeAdmission> pin;
    };
    std::vector<CloseEntry> entries;
    std::vector<CollaborationRegistry::DocumentCloseTarget> targets;
    auto handles = Internal::DocumentLifetimeHandle::snapshot(*this);
    entries.reserve(handles.size());
    targets.reserve(handles.size());

    // Admit the entire snapshot before inspecting the document map.
    for (const auto& handle : handles) {
        auto pin = handle.admit();
        if (handle.name().empty() || !pin) {
            return false;
        }
        entries.push_back({handle.name(), {}, {}, std::move(pin)});
    }
    {
        // The same mutex protects publication of a new gate and its map entry.
        std::lock_guard lock(_collaborationServiceLifetimeMutex);
        // Both the snapshot and DocMap are ordered by document name.
        const auto entryIdentity = [](const auto& entry) {
            return std::pair<std::string_view, Document*>{entry.name, entry.pin->document()};
        };
        const auto documentIdentity = [](const auto& document) {
            return std::pair<std::string_view, Document*>{document.first, document.second};
        };
        if (!std::ranges::equal(entries, DocMap, {}, entryIdentity, documentIdentity)) {
            return false;
        }
    }
    for (auto& entry : entries) {
        auto& document = *entry.pin->document();
        if (DocumentCloseAdmission::isBlocked(document)) {
            return false;
        }
        const auto identity = _collaborationRegistry->identity(document);
        if (!identity || identity->state != DocumentLifecycleState::Live) {
            return false;
        }
        entry.fileChangeTokens = document.getPersistentFileChangeTokens();
        targets.push_back({&document, *identity});
    }
    if (entries.empty()) {
        return true;
    }

    // Retire completed recovery work before taking any serialization locks.
    // The batch flag prevents callbacks from replacing documents in the set.
    if (onGuiThread) {
        for (const auto& entry : entries) {
            signalBeforeCloseDocumentLifecycleAdmission(*entry.pin->document());
        }
    }
    for (auto& entry : entries) {
        auto& document = *entry.pin->document();
        entry.admission = std::make_unique<DocumentCloseAdmission>(*this, document);
        // Transfer the provisional lookup pin under the same serialization
        // boundary used by a single-document close.
        std::unique_lock serialized(document.collaborationCommitMutex(), std::try_to_lock);
        if (!serialized) {
            return false;
        }
        if (entry.pin->sealed()) {
            return false;
        }
        entry.pin.reset();
        if (!entry.admission->tryClaim(onGuiThread, nullptr)
            || entry.fileChangeTokens != document.getPersistentFileChangeTokens()) {
            return false;
        }
    }

    for (const auto& entry : entries) {
        if (DocumentCloseAdmission::isBlocked(entry.admission->document)) {
            return false;
        }
    }

    // All admission work is reversible until the registry publishes Closing.
    // A refusal above leaves every lane and document available.
    const auto prepared = _collaborationRegistry->prepareDocumentCloses(targets);
    if (!prepared) {
        return false;
    }
    for (std::size_t i = 0; i < entries.size(); ++i) {
        entries[i].admission->publishClosing((*prepared)[i], false);
    }
    for (const auto& entry : entries) {
        entry.admission->releaseSerialization();
    }
    DocumentCloseAdmission::notifyClosingTestHook();
    for (const auto& entry : entries) {
        entry.admission->commitLane();
    }
    for (const auto& entry : entries) {
        entry.admission->drainAccess();
    }

    Base::ConsoleRefreshDisabler disabler;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto& entry = entries[i];
        finalizePreparedDocumentClose(
            entry.name,
            entry.admission->document,
            (*prepared)[i],
            entry.admission->service
        );
    }
    return true;
}

Document* Application::getDocument(const char *Name) const
{
    if (Base::Tools::isNullOrEmpty(Name)) {
        return nullptr;
    }
    std::lock_guard lock(_collaborationServiceLifetimeMutex);
    const auto pos = findDocumentEntryLocked(DocMap, Name);

    if (pos == DocMap.end())
        return nullptr;

    return pos->second;
}
Document* Application::getDocumentOrActive(const char *Name) const
{
    return !Base::Tools::isNullOrEmpty(Name) ? getDocument(Name) : getActiveDocument();
}

const char * Application::getDocumentName(const Document* doc) const
{
    std::lock_guard lock(_collaborationServiceLifetimeMutex);
    for (const auto & it : DocMap) {
        if (it.second == doc) {
            return it.first.c_str();
        }
    }

    return nullptr;
}

std::vector<Document*> Application::getDocuments() const
{
    std::lock_guard lock(_collaborationServiceLifetimeMutex);
    std::vector<Document*> docs;
    docs.reserve(DocMap.size());
    for (const auto & it : DocMap)
        docs.push_back(it.second);
    return docs;
}

std::string Application::getUniqueDocumentName(const char* Name, bool tempDoc) const
{
    if (!Name || *Name == '\0') {
        return {};
    }
    std::string CleanName = Base::Tools::getIdentifier(Name);

    std::lock_guard lock(_collaborationServiceLifetimeMutex);
    // name in use?
    auto pos = DocMap.find(CleanName);

    if (pos == DocMap.end() || (tempDoc && pos->second->testStatus(Document::TempDoc))) {
        // if not, name is OK
        return CleanName;
    }
    // The assumption here is that there are not many documents and
    // documents are rarely created so the cost
    // of building this manager each time is inconsequential
    Base::UniqueNameManager names;
    for (const auto& pos : DocMap) {
        if (!tempDoc || !pos.second->testStatus(Document::TempDoc)) {
            names.addExactName(pos.first);
        }
    }

    return names.makeUniqueName(CleanName);
}

int Application::addPendingDocument(const char *FileName, const char *objName, bool allowPartial)
{
    if(!_isRestoring)
        return 0;
    if(allowPartial && _allowPartial)
        return -1;
    assert(!Base::Tools::isNullOrEmpty(FileName));
    assert(!Base::Tools::isNullOrEmpty(objName));
    if(!_docReloadAttempts[FileName].emplace(objName).second)
        return -1;
    const auto ret = _pendingDocMap.emplace(FileName,std::vector<std::string>());
    ret.first->second.emplace_back(objName);
    if(ret.second) {
        _pendingDocs.emplace_back(ret.first->first.c_str());
        return 1;
    }
    return -1;
}

bool Application::isRestoring() const {
    return _isRestoring || Document::isAnyRestoring();
}

bool Application::isClosingAll() const {
    std::lock_guard lock(_collaborationServiceLifetimeMutex);
    return _isClosingAll;
}

bool Application::isFineGrainedRecomputeEnabled()
{
    static const ParameterGrp::handle hGrp = GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/General"
    );
    bool enableFineGrainedRecompute = hGrp->GetBool("FineGrainedRecompute", true);
    return enableFineGrainedRecompute;
}


PreparedEditExecutor& Application::preparedEditExecutor() noexcept
{
    return *_preparedEditExecutor;
}

GeometryJobManager& Application::geometryJobManager() noexcept
{
    return *_geometryJobManager;
}

const GeometryJobManager& Application::geometryJobManager() const noexcept
{
    return *_geometryJobManager;
}

void Application::registerCollaborationServiceLifetime(
    DocumentCollaborationService& service)
{
    std::lock_guard lock(_collaborationServiceLifetimeMutex);
    const auto [position, inserted] = _collaborationServiceLifetimeGates.emplace(
        &service, std::make_shared<Internal::CollaborationServiceLifetimeGate>());
    if (!inserted) {
        throw Base::RuntimeError("duplicate collaboration service lifetime registration");
    }
    position->second->document = &service.document();
}

void Application::activateCollaborationServiceLifetime(
    DocumentCollaborationService& service, const std::string& name, Document& document)
{
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
    Internal::invokeDocumentRegistrationTestHook(3);
#endif
    // Active gate snapshots share this mutex. Until the document map insertion
    // succeeds, no other lane can acquire the newly inserted active gate.
    std::lock_guard lock(_collaborationServiceLifetimeMutex);
    // A creation that passed its initial check must not join an active batch.
    if (_isClosingAll) {
        throw Base::RuntimeError("Cannot create a document while closing all documents");
    }
    // The newly constructed service has never been activated.
    const auto active = _activeCollaborationServiceLifetimeGates.emplace(
        &service, _collaborationServiceLifetimeGates.at(&service)).first;
    try {
        // The name was chosen before construction and creation does not invoke
        // application callbacks until after publication.
        if (!DocMap.emplace(name, &document).second) {
            throw Base::RuntimeError("Document name was claimed during creation");
        }
    }
    catch (...) {
        _activeCollaborationServiceLifetimeGates.erase(active);
        throw;
    }
}

std::shared_ptr<Internal::CollaborationServiceLifetimeGate>
Application::collaborationServiceLifetimeGate(
    const DocumentCollaborationService& service)
{
    std::lock_guard lock(_collaborationServiceLifetimeMutex);
    const auto found = _collaborationServiceLifetimeGates.find(&service);
    return found == _collaborationServiceLifetimeGates.end()
        ? nullptr
        : found->second;
}

std::vector<std::shared_ptr<Internal::CollaborationServiceLifetimeGate>>
Application::activeCollaborationServiceLifetimeGates() const
{
    std::vector<std::shared_ptr<Internal::CollaborationServiceLifetimeGate>> gates;
    std::lock_guard lock(_collaborationServiceLifetimeMutex);
    gates.reserve(_activeCollaborationServiceLifetimeGates.size());
    for (const auto& [service, gate] : _activeCollaborationServiceLifetimeGates) {
        static_cast<void>(service);
        gates.push_back(gate);
    }
    return gates;
}

void Application::unregisterCollaborationServiceLifetime(
    const DocumentCollaborationService* service)
{
    std::lock_guard lock(_collaborationServiceLifetimeMutex);
    _activeCollaborationServiceLifetimeGates.erase(service);
    _collaborationServiceLifetimeGates.erase(service);
}

struct DocTiming {
    std::chrono::duration<double> d1;
    std::chrono::duration<double> d2;
    DocTiming()
        : d1(std::chrono::duration<double>(0))
        , d2(std::chrono::duration<double>(0))
    {}
};

class DocOpenGuard {
public:
    bool &flag;
    fastsignals::signal<void ()> &signal;
    DocOpenGuard(bool &f, fastsignals::signal<void ()> &s)
        :flag(f),signal(s)
    {
        flag = true;
    }
    ~DocOpenGuard() {
        if(flag) {
            flag = false;
            try {
                signal();
            }
            catch (const boost::exception&) {
                // reported by code analyzers
                Base::Console().warning("~DocOpenGuard: Unexpected boost exception\n");
            }
        }
    }
};

Document* Application::openDocument(const char * FileName, DocumentInitFlags initFlags) {
    std::vector<std::string> filenames(1,FileName);
    auto docs = openDocuments(filenames, nullptr, nullptr, nullptr, initFlags);
    if(!docs.empty())
        return docs.front();
    return nullptr;
}

Document *Application::getDocumentByPath(const char *path, PathMatchMode checkCanonical) const {
    if(Base::Tools::isNullOrEmpty(path))
        return nullptr;
    std::vector<std::shared_ptr<Internal::CollaborationServiceLifetimeGate>> gates;
    bool gatesLoaded = false;
    const auto loadGates = [&] {
        if (!gatesLoaded) {
            gates = activeCollaborationServiceLifetimeGates();
            std::erase_if(gates, [](const auto& gate) { return !gate->fileNameState; });
            std::ranges::sort(gates, {}, [](const auto& gate) -> const std::string& {
                return gate->fileNameState->documentName;
            });
            gatesLoaded = true;
        }
    };
    const auto fileNameSnapshot = [](const Internal::DocumentFileNameState& state) {
        std::lock_guard lock(state.mutex);
        return state.fileName;
    };
    const auto absolutePath = Base::FileInfo(path).filePath();
    std::uint64_t generation;
    bool rebuild;
    {
        std::lock_guard lock(_documentPathCacheMutex);
        generation = _documentPathCacheGeneration;
        rebuild = DocFileMap.empty();
        if (!rebuild) {
            const auto found = DocFileMap.find(absolutePath);
            if (found != DocFileMap.end()) {
                return found->second;
            }
        }
    }
    std::vector<std::unique_ptr<DocumentCollaborationService::LifecyclePin>> cachePins;
    if (rebuild) {
        decltype(DocFileMap) snapshot;
        loadGates();
        bool allAdmitted = true;
        for (const auto& gate : gates) {
            auto pin = std::make_unique<DocumentCollaborationService::LifecyclePin>(gate);
            auto* document = pin->document();
            if (!document) {
                allAdmitted = false;
                continue;
            }
            const auto file = fileNameSnapshot(*gate->fileNameState);
            if (!file.empty()) {
                snapshot[Base::FileInfo(file.c_str()).filePath()] = document;
                cachePins.push_back(std::move(pin));
            }
        }
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
        if (const auto hook = documentPathCacheTestHook.load()) {
            hook();
        }
#endif
        const auto found = snapshot.find(absolutePath);
        Document* result = found == snapshot.end() ? nullptr : found->second;
        if (allAdmitted) {
            std::lock_guard lock(_documentPathCacheMutex);
            if (generation == _documentPathCacheGeneration) {
                DocFileMap = std::move(snapshot);
            }
        }
        if (result) {
            return result;
        }
    }
    cachePins.clear();

    if (checkCanonical == PathMatchMode::MatchAbsolute) {
        return nullptr;
    }

    const std::string filepath = Base::FileInfo(path).filePath();
    const QString canonicalPath = QFileInfo(QString::fromUtf8(path)).canonicalFilePath();
    loadGates();
    for (const auto& gate : gates) {
        DocumentCollaborationService::LifecyclePin pin(gate);
        auto* document = pin.document();
        if (!document) {
            continue;
        }
        const auto documentFileName = fileNameSnapshot(*gate->fileNameState);
        QFileInfo fi(QString::fromUtf8(documentFileName.c_str()));
        if (canonicalPath == fi.canonicalFilePath()) {
            if (checkCanonical == PathMatchMode::MatchCanonical) {
                return document;
            }
            const bool samePath = (canonicalPath == QString::fromUtf8(filepath.c_str()));
            FC_WARN("Identical physical path '" << canonicalPath.toUtf8().constData() << "'\n"
                    << (samePath?"":"  for file '") << (samePath?"":filepath.c_str()) << (samePath?"":"'\n")
                    << "  with existing document '" << gate->fileNameState->labelSnapshot()
                    << "' in path: '" << documentFileName << "'");
            break;
        }
    }
    return nullptr;
}

std::vector<Document*> Application::openDocuments(const std::vector<std::string> &filenames,
                                                  const std::vector<std::string> *paths,
                                                  const std::vector<std::string> *labels,
                                                  std::vector<std::string> *errs,
                                                   DocumentInitFlags initFlags)
{
    enforceCollaborationLifecycleMutationAllowed();

    std::vector<Document*> res(filenames.size(), nullptr);
    if (filenames.empty())
        return res;

    if (errs)
        errs->resize(filenames.size());

    DocOpenGuard guard(_isRestoring, signalFinishOpenDocument);
    _pendingDocs.clear();
    _pendingDocsReopen.clear();
    _pendingDocMap.clear();
    _docReloadAttempts.clear();

    signalStartOpenDocument();

    ParameterGrp::handle hGrp = GetParameterGroupByPath("User parameter:BaseApp/Preferences/Document");
    _allowPartial = !hGrp->GetBool("NoPartialLoading",false);

    for (auto &name : filenames)
        _pendingDocs.emplace_back(name.c_str());

    std::map<DocumentT, DocTiming> timings;

    Base::TimeTracker tracker("Application::openDocuments");

    std::vector<DocumentT> openedDocs;

    int pass = 0;
    do {
        std::set<DocumentT> newDocs;
        for (std::size_t count=0;; ++count) {
            std::string name = std::move(_pendingDocs.front());
            _pendingDocs.pop_front();
            bool isMainDoc = (pass == 0 && count < filenames.size());

            try {
                std::vector<std::string> objNames;
                if (_allowPartial) {
                    auto it = _pendingDocMap.find(name);
                    if (it != _pendingDocMap.end()) {
                        if(isMainDoc)
                            it->second.clear();
                        else
                            objNames.swap(it->second);
                        _pendingDocMap.erase(it);
                    }
                }

                DocTiming timing;
                std::chrono::high_resolution_clock::time_point startTime = std::chrono::high_resolution_clock::now();

                const char *path = name.c_str();
                const char *label = nullptr;
                if (isMainDoc) {
                    if (paths && paths->size()>count)
                        path = (*paths)[count].c_str();

                    if (labels && labels->size()>count)
                        label = (*labels)[count].c_str();
                }

                auto doc = openDocumentPrivate(path, name.c_str(), label, isMainDoc, initFlags, std::move(objNames));
                timing.d1 += std::chrono::duration_cast<std::chrono::duration<double>>(std::chrono::high_resolution_clock::now() - startTime);
                if (doc) {
                    timings[doc].d1 += timing.d1;
                    newDocs.emplace(doc);
                }

                if (isMainDoc)
                    res[count] = doc;
            }
            catch (const Base::Exception &e) {
                e.reportException();
                if (!errs && isMainDoc)
                    throw;
                if (errs && isMainDoc)
                    (*errs)[count] = e.what();
                else
                    Base::Console().error("Exception opening file: {} [{}]\n", name, e.what());
            }
            catch (const std::exception &e) {
                if (!errs && isMainDoc)
                    throw;
                if (errs && isMainDoc)
                    (*errs)[count] = e.what();
                else
                    Base::Console().error("Exception opening file: {} [{}]\n", name, e.what());
            }
            catch (...) {
                if (errs) {
                    if (isMainDoc)
                        (*errs)[count] = "unknown error";
                }
                else {
                    _pendingDocs.clear();
                    _pendingDocsReopen.clear();
                    _pendingDocMap.clear();
                    throw;
                }
            }

            if (_pendingDocs.empty()) {
                if(_pendingDocsReopen.empty())
                    break;
                _pendingDocs = std::move(_pendingDocsReopen);
                _pendingDocsReopen.clear();
                for(const auto &file : _pendingDocs) {
                    auto doc = getDocumentByPath(file.c_str());
                    if(doc)
                        closeDocument(doc->getName());
                }
            }
        }

        ++pass;
        _pendingDocMap.clear();

        std::vector<Document*> docs;
        docs.reserve(newDocs.size());
        for(const auto &d : newDocs) {
            auto doc = d.getDocument();
            if(!doc)
                continue;
            // Notify PropertyXLink to attach newly opened documents and restore
            // relevant external links
            PropertyXLink::restoreDocument(*doc);
            docs.push_back(doc);
        }

        Base::SequencerLauncher seq("Postprocessing...", docs.size());

        // After external links has been restored, we can now sort the document
        // according to their dependency order.
        try {
            docs = Document::getDependentDocuments(docs, true);
        } catch (Base::Exception &e) {
            e.reportException();
        }
        for(auto it=docs.begin(); it!=docs.end();) {
            auto doc = *it;

            // It is possible that the newly opened document depends on an existing
            // document, which will be included with the above call to
            // Document::getDependentDocuments(). Make sure to exclude that.
            if(!newDocs.contains(doc)) {
                it = docs.erase(it);
                continue;
            }

            auto &timing = timings[doc];
            std::chrono::high_resolution_clock::time_point startTime = std::chrono::high_resolution_clock::now();

            // Finalize document restoring with the correct order
            if(doc->afterRestore(true)) {
                openedDocs.emplace_back(doc);
                it = docs.erase(it);
            } else {
                ++it;
                // Here means this is a partial loaded document, and we need to
                // reload it fully because of touched objects. The reason of
                // reloading a partial document with touched object is because
                // partial document is supposed to be readonly, while a
                // 'touched' object requires recomputation. And an object may
                // become touched during restoring if externally linked
                // document time stamp mismatches with the stamp saved.
                _pendingDocs.emplace_back(doc->FileName.getValue());
                _pendingDocMap.erase(doc->FileName.getValue());
            }
            timing.d2 += std::chrono::duration_cast<std::chrono::duration<double>>(std::chrono::high_resolution_clock::now() - startTime);
            seq.next();
        }
        // Close the document for reloading
        for(const auto doc : docs)
            closeDocument(doc->getName());

    }while(!_pendingDocs.empty());

    // Set the active document using the first successfully restored main
    // document (i.e. documents explicitly asked for by caller).
    for (auto doc : res) {
        if (doc) {
            setActiveDocument(doc);
            break;
        }
    }

    for (auto &doc : openedDocs) {
        auto &timing = timings[doc];
        Base::Console().log("{} restore time: {}\n", doc.getDocumentName(), timing.d1.count());
        Base::Console().log("{} postprocess time: {}\n", doc.getDocumentName(), timing.d2.count());
    }
    PropertyLinkBase::updateAllElementReferences(openedDocs);
    _isRestoring = false;

    signalFinishOpenDocument();
    return res;
}

Document* Application::openDocumentPrivate(const char * FileName,
        const char *propFileName, const char *label,
        bool isMainDoc, DocumentInitFlags initFlags,
        std::vector<std::string> &&objNames)
{
    Base::FileInfo File(FileName);

    if (!File.exists()) {
        std::stringstream str;
        str << "File '" << FileName << "' does not exist!";
        throw Base::FileSystemError(str.str());
    }

    // Before creating a new document we check whether the document is already open
    auto doc = getDocumentByPath(File.filePath().c_str(), PathMatchMode::MatchCanonicalWarning);
    if(doc) {
        if(doc->testStatus(Document::PartialDoc)
                || doc->testStatus(Document::PartialRestore)) {
            // Here means a document is already partially loaded, but the document
            // is requested again, either partial or not. We must check if the
            // document contains the required object

            if(isMainDoc) {
                // Main document must be open fully, so close and reopen
                closeDocument(doc->getName());
                doc = nullptr;
            } else if(_allowPartial) {
                bool reopen = false;
                for(const auto &name : objNames) {
                    auto obj = doc->getObject(name.c_str());
                    if(!obj || obj->testStatus(PartialObject)) {
                        reopen = true;
                        // NOTE: We are about to reload this document with
                        // extra objects. However, it is possible to repeat
                        // this process several times, if it is linked by
                        // multiple documents and each with a different set of
                        // objects. To partially solve this problem, we do not
                        // close and reopen the document immediately here, but
                        // add it to _pendingDocsReopen to delay reloading.
                        for(auto obj2 : doc->getObjects())
                            objNames.emplace_back(obj2->getNameInDocument());
                        _pendingDocMap[doc->FileName.getValue()] = objNames;
                        break;
                    }
                }
                if(!reopen)
                    return nullptr;
            }

            if(doc) {
                _pendingDocsReopen.emplace_back(FileName);
                return nullptr;
            }
        }

        if (!isMainDoc) {
            return nullptr;
        }

        if (doc) {
            return doc;
        }
    }

    std::string name;
    if(propFileName != FileName) {
        Base::FileInfo fi(propFileName);
        name = fi.fileNamePure();
    }else
        name = File.fileNamePure();

    // Use the same name for the internal and user name.
    // The file name is UTF-8 encoded which means that the internal name will be modified
    // to only contain valid ASCII characters but the user name will be kept.
    if(!label)
        label = name.c_str();

    initFlags.createView &= isMainDoc;
    Document* newDoc = newDocument(name.c_str(), label, initFlags);
    newDoc->FileName.setValue(propFileName==FileName?File.filePath():propFileName);

    try {
        // read the document
        newDoc->restore(File.filePath().c_str(),true,objNames);
        const auto documentPath = Base::FileInfo(newDoc->FileName.getValue()).filePath();
        {
            std::lock_guard lock(_documentPathCacheMutex);
            if (!DocFileMap.empty()) {
                DocFileMap[documentPath] = newDoc;
            }
            ++_documentPathCacheGeneration;
        }
        return newDoc;
    }
    // if the project file itself is corrupt then
    // close the document
    catch (const Base::FileException&) {
        closeDocument(newDoc->getName());
        throw;
    }
    catch (const std::ios_base::failure&) {
        closeDocument(newDoc->getName());
        throw;
    }
    // but for any other exceptions leave it open to give the
    // user a chance to fix it
    catch (...) {
        throw;
    }
}

Document* Application::getActiveDocument() const
{
    std::lock_guard lock(_collaborationServiceLifetimeMutex);
    return _pActiveDoc;
}

bool Application::clearActiveDocumentSelectionIf(const Document& document)
{
    ActiveDocumentSelection selection;
    {
        std::lock_guard lock(_collaborationServiceLifetimeMutex);
        if (_pActiveDoc != &document) {
            return false;
        }
        _pActiveDoc = nullptr;
        selection.generation = ++_activeDocumentSelectionGeneration;
    }
    publishActiveDocumentSelection(std::move(selection));
    return true;
}

void Application::selectActiveDocument(Document* pDoc, bool notify)
{
    ActiveDocumentSelection selection;
    selection.notify = notify;

    if (!pDoc) {
        {
            std::lock_guard lock(_collaborationServiceLifetimeMutex);
            _pActiveDoc = nullptr;
            selection.generation = ++_activeDocumentSelectionGeneration;
        }
        publishActiveDocumentSelection(std::move(selection));
        return;
    }

    std::shared_ptr<Internal::CollaborationServiceLifetimeGate> gate;
    {
        std::lock_guard lock(_collaborationServiceLifetimeMutex);
        const auto active = _activeCollaborationServiceLifetimeGates.find(
            pDoc->d->collaborationService.get());
        if (active == _activeCollaborationServiceLifetimeGates.end()) {
            return;
        }
        gate = active->second;
    }

    DocumentIdentity identity;
    {
        auto impl = std::make_shared<Internal::DocumentLifetimeHandle::Impl>();
        impl->gate = gate;
        impl->name = gate->fileNameState->documentName;
        Internal::DocumentLifetimeHandle handle(std::move(impl));
        auto admission = handle.admit();
        if (!admission || admission->document() != pDoc) {
            return;
        }
        identity = admission->identity();
        std::lock_guard lock(_collaborationServiceLifetimeMutex);
        if (_collaborationRegistry->identity(*pDoc)
            != std::optional<DocumentIdentity> {identity}) {
            return;
        }
        _pActiveDoc = pDoc;
        selection.generation = ++_activeDocumentSelectionGeneration;
        selection.gate = gate;
        selection.identity = identity;
    }
    publishActiveDocumentSelection(std::move(selection));
}

void Application::publishActiveDocumentSelection(ActiveDocumentSelection selection)
{
    if (MainThreadSignalConfig::hasHooks() && !MainThreadSignalConfig::isMainThread()) {
        MainThreadSignalConfig::invoke(
            [this, selection = std::move(selection)]() mutable {
                deliverActiveDocumentSelection(std::move(selection));
            },
            true);
        return;
    }
    deliverActiveDocumentSelection(std::move(selection));
}

void Application::deliverActiveDocumentSelection(ActiveDocumentSelection selection)
{
    // A headless Python caller holds the GIL here; release it while waiting
    // so a concurrent delivery holding the lock can take the GIL.
    std::optional<Base::PyGILStateRelease> release;
    if (Py_IsInitialized() & PyGILState_Check()) {
        release.emplace();
    }
    std::lock_guard deliveryLock(_activeDocumentDeliveryMutex);
    release.reset();
    std::unique_ptr<Internal::DocumentLifetimeAdmission> admission;
    if (selection.gate) {
        auto impl = std::make_shared<Internal::DocumentLifetimeHandle::Impl>();
        impl->gate = selection.gate;
        impl->name = selection.gate->fileNameState->documentName;
        Internal::DocumentLifetimeHandle handle(std::move(impl));
        admission = handle.admit(selection.identity);
        if (!admission) {
            return;
        }
    }

    {
        std::lock_guard lock(_collaborationServiceLifetimeMutex);
        if (selection.generation != _activeDocumentSelectionGeneration) {
            return;
        }
        if (admission
            && _collaborationRegistry->identity(*admission->document())
                != selection.identity) {
            return;
        }
    }

    {
        Base::PyGILStateLocker lock;
        if (admission) {
            const Py::Object active(admission->document()->getPyObject(), true);
            Py::Module("FreeCAD").setAttr(std::string("ActiveDocument"), active);
        }
        else {
            Py::Module("FreeCAD").setAttr(std::string("ActiveDocument"), Py::None());
        }
    }

    if (!selection.notify || !admission) {
        return;
    }
    signalActiveDocument(*admission->document());
}

void Application::setActiveDocument(Document* pDoc)
{
    enforceCollaborationLifecycleMutationAllowed();
    selectActiveDocument(pDoc, true);
}

void Application::setActiveDocument(const char* Name)
{
    enforceCollaborationLifecycleMutationAllowed();
    if (*Name == '\0') {
        selectActiveDocument(nullptr, false);
        return;
    }

    const auto invalidName = [&] {
        std::stringstream s;
        s << "Try to activate unknown document '" << Name << "'";
        return Base::RuntimeError(s.str());
    };
    auto handle = Internal::DocumentLifetimeHandle::lookup(*this, Name);
    if (!handle) {
        throw invalidName();
    }
    ActiveDocumentSelection selection;
    selection.notify = true;
    {
        auto admission = handle->admit();
        if (!admission) {
            throw invalidName();
        }
        Document* const document = admission->document();
        const DocumentIdentity identity = admission->identity();
        std::lock_guard lock(_collaborationServiceLifetimeMutex);
        if (_collaborationRegistry->identity(*document)
            != std::optional<DocumentIdentity> {identity}) {
            throw invalidName();
        }
        _pActiveDoc = document;
        selection.generation = ++_activeDocumentSelectionGeneration;
        selection.gate = handle->impl->gate;
        selection.identity = identity;
    }
    publishActiveDocumentSelection(std::move(selection));
}

static std::atomic<int> _TransSignalCount {0};
static std::atomic<bool> _TransSignalled {false};
static thread_local unsigned collaborationTransactionSignalSuppressionDepth;

void Application::beginCollaborationTransactionSignalSuppression()
{
    ++collaborationTransactionSignalSuppressionDepth;
}

void Application::endCollaborationTransactionSignalSuppression()
{
    if (collaborationTransactionSignalSuppressionDepth == 0) {
        throw Base::RuntimeError("collaboration transaction signal suppression underflow");
    }
    --collaborationTransactionSignalSuppressionDepth;
}

Application::TransactionSignaller::TransactionSignaller(bool abort, bool signal)
    :abort(abort)
{
    if (collaborationTransactionSignalSuppressionDepth != 0) {
        suppressed = true;
        return;
    }
    ++_TransSignalCount;
    if(signal && !_TransSignalled.exchange(true)) {
        GetApplication().signalBeforeCloseTransaction(abort);
    }
}

Application::TransactionSignaller::~TransactionSignaller() {
    if (suppressed) {
        return;
    }
    if(--_TransSignalCount == 0 && _TransSignalled.exchange(false)) {
        try {
            GetApplication().signalCloseTransaction(abort);
        }
        catch (const boost::exception&) {
            // reported by code analyzers
            Base::Console().warning("~TransactionSignaller: Unexpected boost exception\n");
        }
    }
}

int64_t Application::uniqueInstanceId()
{
    static int64_t uniqueId = []() {
        const auto tp = std::chrono::high_resolution_clock::now();
        const auto dur = tp.time_since_epoch();
        // Mix up the bits. Smallest implementation of a xorshift64 there is.
        auto hash = static_cast<int64_t>(dur.count());
        hash ^= hash << 7;
        hash ^= hash >> 9;
        return hash & 0x7FFFFFFFFFFFFFFFULL;
    }();
    return uniqueId;
}

std::string Application::getHomePath()
{
    return Base::FileInfo::pathToString(Application::directories()->getHomePath()) + PATHSEP;
}

std::string Application::getExecutableName()
{
    return mConfig["ExeName"];
}

std::string Application::getNameWithVersion()
{
    auto appname = QCoreApplication::applicationName().toStdString();
    auto config = Application::Config();
    auto major = config["BuildVersionMajor"];
    auto minor = config["BuildVersionMinor"];
    auto point = config["BuildVersionPoint"];
    auto suffix = config["BuildVersionSuffix"];
    return std::format("{} {}.{}.{}{}", appname, major, minor, point, suffix);
}

bool Application::isDevelopmentVersion()
{
    return Base::FCVersionInfo::IsDevelopmentVersion();
}

const std::unique_ptr<ApplicationDirectories>& Application::directories() {
    return _appDirs;
}

std::string Application::getTempPath()
{
    return Base::FileInfo::pathToString(_appDirs->getTempPath()) + PATHSEP;
}

std::string Application::getTempFileName(const char* FileName)
{
    return Base::FileInfo::pathToString(_appDirs->getTempFileName(FileName ? FileName : std::string()));
}

std::string Application::getUserCachePath()
{
    return Base::FileInfo::pathToString(_appDirs->getUserCachePath()) + PATHSEP;
}

std::string Application::getUserConfigPath()
{
    return Base::FileInfo::pathToString(_appDirs->getUserConfigPath()) + PATHSEP;
}

std::string Application::getUserAppDataDir()
{
    return Base::FileInfo::pathToString(_appDirs->getUserAppDataDir()) + PATHSEP;
}

std::string Application::getUserMacroDir()
{
    return Base::FileInfo::pathToString(_appDirs->getUserMacroDir()) + PATHSEP;
}

std::string Application::getResourceDir()
{
    return Base::FileInfo::pathToString(_appDirs->getResourceDir()) + PATHSEP;
}

std::string Application::getLibraryDir()
{
    return Base::FileInfo::pathToString(_appDirs->getLibraryDir()) + PATHSEP;
}

std::string Application::getHelpDir()
{
    return Base::FileInfo::pathToString(_appDirs->getHelpDir()) + PATHSEP;
}

int Application::checkLinkDepth(int depth, MessageOption option)
{
    constexpr auto maxObjects = static_cast<std::size_t>(std::numeric_limits<int>::max() - 2);
    const auto count = std::min(Internal::recomputeObjectAttachmentCount(), maxObjects);
    const int limit = static_cast<int>(count) + 2;
    if (depth > limit) {
        const auto msg = "Link recursion limit reached. "
                "Please check for cyclic reference.";
        switch (option) {
        case MessageOption::Quiet:
            return 0;
        case MessageOption::Error:
            FC_ERR(msg);
            return 0;
        case MessageOption::Throw:
            throw Base::RuntimeError(msg);
        }
    }

    return limit;
}

std::set<DocumentObject*> Application::getLinksTo(
    const DocumentObject* object, int options, int maxCount) const
{
    return readLinksTo(object, options, maxCount).links;
}

Application::AdmittedLinks Application::readLinksTo(
    const DocumentObject* object, int options, int maxCount) const
{
    AdmittedLinks result;
    auto& links = result.links;
    auto reads = std::make_shared<Document::LinkSearchReads>();
    const auto admit = [&](const DocumentObject* candidate) { return reads->admit(candidate); };

    std::vector<std::shared_ptr<Internal::CollaborationServiceLifetimeGate>> documents;
    if (object) {
        if (!admit(object)) {
            return result;
        }
        std::set<const Document*> seen;
        std::lock_guard lock(Internal::recomputeBacklinkMutex());
        for (const auto& backlink : object->_recomputeBacklinkTarget->recomputeBacklinks) {
            const auto token = backlink.dependent.lock();
            if (token && token->attached && seen.insert(token->ownerDocument).second) {
                if (auto gate = token->lifetimeGate.lock()) {
                    documents.push_back(std::move(gate));
                }
            }
        }
    }
    else {
        documents = activeCollaborationServiceLifetimeGates();
        std::erase_if(documents, [](const auto& gate) { return !gate->fileNameState; });
        std::ranges::sort(documents, {}, [](const auto& gate) -> const std::string& {
            return gate->fileNameState->documentName;
        });
    }

    for (const auto& gate : documents) {
        DocumentCollaborationService::LifecyclePin pin(gate);
        auto* document = pin.document();
        if (!document) {
            continue;
        }
        Document::ModelReadScope searchRead(
            *document, "Link search document is busy. Retry when its edit finishes.");
        std::vector<std::pair<std::uint64_t, DocumentObject*>> ordered;
        {
            std::lock_guard backlinks(Internal::recomputeBacklinkMutex());
            ordered.reserve(document->d->xlinkTargets.size());
            for (const auto& [name, entry] : document->d->xlinkTargets) {
                const auto token = entry.lock();
                if (!token || !token->attached || token->ownerDocument != document) {
                    continue;
                }
                ordered.emplace_back(token->attachmentId, token->object);
                reads->capture(token->object,
                               {token, token->lifetimeGate, document, token->attachmentId});
            }
        }
        // Attachment IDs are assigned in the order objects enter the document.
        std::ranges::sort(ordered);
        std::vector<DocumentObject*> candidates;
        candidates.reserve(ordered.size());
        for (const auto& [id, candidate] : ordered) {
            candidates.push_back(candidate);
        }
        document->collectLinksTo(links, object, options, maxCount, candidates, admit);
        if (maxCount && static_cast<int>(links.size()) >= maxCount) {
            break;
        }
    }
    // Search candidates outside the result do not need to be held through
    // callbacks that may run GUI or Python observers.
    reads->retainResults(object, links);
    result.admission = std::move(reads);
    return result;
}

void Application::visitLinksTo(
    const DocumentObject* object, int options, int maxCount,
    const std::function<void(const std::set<DocumentObject*>&)>& visitor) const
{
    auto result = readLinksTo(object, options, maxCount);
    visitor(result.links);
}

bool Application::hasLinksTo(const DocumentObject *obj) const {
    return !getLinksTo(obj,0,1).empty();
}

ParameterManager & Application::GetSystemParameter()
{
    return *_pcSysParamMngr;
}

ParameterManager & Application::GetUserParameter()
{
    return *_pcUserParamMngr;
}

ParameterManager * Application::GetParameterSet(const char* sName) const
{
    const auto it = mpcPramManager.find(sName);

    return it != mpcPramManager.end() ? it->second : nullptr;
}

const std::map<std::string,Base::Reference<ParameterManager>> &
Application::GetParameterSetList() const
{
    return mpcPramManager;
}

void Application::AddParameterSet(const char* sName)
{
    const auto it = mpcPramManager.find(sName);
    if ( it != mpcPramManager.end() )
        return;
    mpcPramManager[sName] = ParameterManager::Create();
}

void Application::RemoveParameterSet(const char* sName)
{
    const auto it = mpcPramManager.find(sName);
    // Must not delete user or system parameter
    if ( it == mpcPramManager.end() || it->second == _pcUserParamMngr || it->second == _pcSysParamMngr )
        return;
    mpcPramManager.erase(it);
}

Base::Reference<ParameterGrp>  Application::GetParameterGroupByPath(const char* sName)
{
    std::string cName = sName, cTemp;

    const std::string::size_type pos = cName.find(':');

    // is there a path separator ?
    if (pos == std::string::npos) {
        throw Base::ValueError("Application::GetParameterGroupByPath() no parameter set name specified");
    }
    // assigning the parameter set name
    cTemp.assign(cName,0,pos);
    cName.erase(0,pos+1);

    // test if name is valid
    const auto It = mpcPramManager.find(cTemp);
    if (It == mpcPramManager.end())
        throw Base::ValueError("Application::GetParameterGroupByPath() unknown parameter set name specified");

    return It->second->GetGroup(cName.c_str());
}

void Application::addImportType(const char* filter, const char* moduleName)
{
    FileTypeItem item;
    item.filter = filter;
    item.module = moduleName;

    // Extract each filetype from 'Type' literal
    std::string::size_type pos = item.filter.find("*.");
    while ( pos != std::string::npos ) {
        const std::string::size_type next = item.filter.find_first_of(" )", pos + 1);
        const std::string::size_type len = next-pos-2;
        std::string type = item.filter.substr(pos+2,len);
        item.types.push_back(std::move(type));
        pos = item.filter.find("*.", next);
    }

    // Due to branding stuff replace "FreeCAD" with the branded application name
    if (strncmp(filter, "FreeCAD", 7) == 0) {
        std::string AppName = getExecutableName();
        AppName += item.filter.substr(7);
        item.filter = std::move(AppName);
        // put to the front of the array
        _mImportTypes.insert(_mImportTypes.begin(),std::move(item));
    }
    else {
        _mImportTypes.push_back(std::move(item));
    }
}

void Application::changeImportModule(const char* filter, const char* oldModuleName, const char* newModuleName)
{
    for (auto& it : _mImportTypes) {
        if (it.filter == filter && it.module == oldModuleName) {
            it.module = newModuleName;
            break;
        }
    }
}

std::vector<std::string> Application::getImportModules(const std::string& extension) const
{
    std::vector<std::string> modules;
    for (const auto & it : _mImportTypes) {
        const std::vector<std::string>& types = it.types;
        for (const auto & jt : types) {
            if (boost::iequals(extension, jt)) {
                // "*.abc *.ABC" matches once per pattern. List the module once.
                if (std::find(modules.begin(), modules.end(), it.module) == modules.end()) {
                    modules.push_back(it.module);
                }
                break;
            }
        }
    }

    return modules;
}

std::vector<std::string> Application::getImportModules() const
{
    std::vector<std::string> modules;
    modules.reserve(_mImportTypes.size());
    for (const auto& it : _mImportTypes) {
        modules.push_back(it.module);
    }
    std::sort(modules.begin(), modules.end());
    modules.erase(std::unique(modules.begin(), modules.end()), modules.end());
    return modules;
}

std::vector<std::string> Application::getImportTypes(const std::string& Module) const
{
    std::vector<std::string> types;
    for (const auto & it : _mImportTypes) {
        if (boost::iequals(Module, it.module)) {
            types.insert(types.end(), it.types.begin(), it.types.end());
        }
    }

    return types;
}

std::vector<std::string> Application::getImportTypes() const
{
    std::vector<std::string> types;
    for (const auto & it : _mImportTypes) {
        types.insert(types.end(), it.types.begin(), it.types.end());
    }

    std::sort(types.begin(), types.end());
    types.erase(std::unique(types.begin(), types.end()), types.end());

    return types;
}

std::map<std::string, std::string> Application::getImportFilters(const std::string& extension) const
{
    std::map<std::string, std::string> moduleFilter;
    for (const auto & it : _mImportTypes) {
        const std::vector<std::string>& types = it.types;
        for (const auto & jt : types) {
            if (boost::iequals(extension, jt)) {
                moduleFilter[it.filter] = it.module;
            }
        }
    }

    return moduleFilter;
}

std::map<std::string, std::string> Application::getImportFilters() const
{
    std::map<std::string, std::string> filter;
    for (const auto & it : _mImportTypes) {
        filter[it.filter] = it.module;
    }

    return filter;
}

void Application::addExportType(const char* filter, const char* moduleName)
{
    FileTypeItem item;
    item.filter = filter;
    item.module = moduleName;

    // Extract each filetype from 'Type' literal
    std::string::size_type pos = item.filter.find("*.");
    while ( pos != std::string::npos ) {
        const std::string::size_type next = item.filter.find_first_of(" )", pos + 1);
        const std::string::size_type len = next-pos-2;
        std::string type = item.filter.substr(pos+2,len);
        item.types.push_back(std::move(type));
        pos = item.filter.find("*.", next);
    }

    // Due to branding stuff replace "FreeCAD" with the branded application name
    if (strncmp(filter, "FreeCAD", 7) == 0) {
        std::string AppName = getExecutableName();
        AppName += item.filter.substr(7);
        item.filter = std::move(AppName);
        // put to the front of the array
        _mExportTypes.insert(_mExportTypes.begin(),std::move(item));
    }
    else {
        _mExportTypes.push_back(std::move(item));
    }
}

namespace {
    // To enable changing languages while the program is running, cache the translatable export type
    // entries so that their addition can be "replayed" when the language changes (after removing
    // the originals).

    struct TranslatableTypeCacheEntry {
        std::string description;
        const std::vector<std::string> extensions;
        std::string moduleName;
    };

    class TranslatableTypeCache {
    public:
        TranslatableTypeCache() = default;
        void addCacheEntry(TranslatableTypeCacheEntry entry) {
            _cache.push_back(std::move(entry));
        }
        std::vector<TranslatableTypeCacheEntry> getCache() const {
            return _cache;
        }
        void clear()
        {
            _cache.clear();
        }
    private:
        std::vector<TranslatableTypeCacheEntry> _cache;
    };

    TranslatableTypeCache translatableExportTypeCache;

    // Given a description string and a list of extensions, construct a type string that Qt's file
    // dialogs will recognize
    void appendTypeString(std::string &description, const std::vector<std::string> &extensions) {
        description = std::format("{} (*.{})", description, Base::Tools::joinFormatted(extensions, " *."));
    }
}

void Application::addTranslatableExportType(const std::string &description,
                                            const std::vector<std::string> &extensions,
                                            const std::string &moduleName)
{
    assert(!extensions.empty());  // Programming error, there must be extensions

    // Branding: replace "FreeCAD" in a file type description with the branded application name
    auto replaceFreeCAD =
    [](std::string& s)
    {
        constexpr std::string_view freecad = "FreeCAD";
        if (auto pos = s.find(freecad); pos != std::string::npos) {
            s.replace(pos, freecad.size(), getExecutableName());
            return true;  // Contained the app name
        }
        return false;  // Did NOT contain the app name
    };

    translatableExportTypeCache.addCacheEntry({description, extensions, moduleName});
    auto translatedDescription = QCoreApplication::translate("FileFormat", description.c_str()).toStdString();
    bool containsAppName = replaceFreeCAD(translatedDescription);  // Run *AFTER* translation
    appendTypeString(translatedDescription, extensions);

    FileTypeItem item;
    item.filter = translatedDescription;
    item.module = moduleName;
    item.types = extensions;
    item.translatable = true;

    if (containsAppName) {
        // put to the front of the array
        _mExportTypes.insert(_mExportTypes.begin(),std::move(item));
    }
    else {
        _mExportTypes.push_back(std::move(item));
    }
}

void Application::retranslateExportTypes()
{
    auto cache = translatableExportTypeCache.getCache();
    translatableExportTypeCache.clear();
    std::erase_if(_mExportTypes, [](const FileTypeItem& item) {
        return item.translatable;
    });
    for (const auto &cacheEntry : cache) {
        addTranslatableExportType(cacheEntry.description, cacheEntry.extensions, cacheEntry.moduleName);
    }
}

void Application::changeExportModule(const char* filter, const char* oldModuleName, const char* newModuleName)
{
    for (auto& it : _mExportTypes) {
        if (it.filter == filter && it.module == oldModuleName) {
            it.module = newModuleName;
            break;
        }
    }
}

std::vector<std::string> Application::getExportModules(const std::string& extension) const
{
    std::vector<std::string> modules;
    for (const auto & it : _mExportTypes) {
        const std::vector<std::string>& types = it.types;
        for (const auto & jt : types) {
            if (boost::iequals(extension, jt)) {
                // "*.abc *.ABC" matches once per pattern. List the module once.
                if (std::find(modules.begin(), modules.end(), it.module) == modules.end()) {
                    modules.push_back(it.module);
                }
                break;
            }
        }
    }

    return modules;
}

std::vector<std::string> Application::getExportModules() const
{
    std::vector<std::string> modules;
    modules.reserve(_mExportTypes.size());
    for (const auto& it : _mExportTypes) {
        modules.push_back(it.module);
    }
    std::sort(modules.begin(), modules.end());
    modules.erase(std::unique(modules.begin(), modules.end()), modules.end());
    return modules;
}

std::vector<std::string> Application::getExportTypes(const std::string& Module) const
{
    std::vector<std::string> types;
    for (const auto & it : _mExportTypes) {
        if (boost::iequals(Module, it.module)) {
            types.insert(types.end(), it.types.begin(), it.types.end());
        }
    }

    return types;
}

std::vector<std::string> Application::getExportTypes() const
{
    std::vector<std::string> types;
    for (const FileTypeItem& it : _mExportTypes) {
        types.insert(types.end(), it.types.begin(), it.types.end());
    }

    std::sort(types.begin(), types.end());
    types.erase(std::unique(types.begin(), types.end()), types.end());

    return types;
}

std::map<std::string, std::string> Application::getExportFilters(const std::string& extension) const
{
    std::map<std::string, std::string> moduleFilter;
    for (const auto & it : _mExportTypes) {
        const std::vector<std::string>& types = it.types;
        for (const auto & jt : types) {
            if (boost::iequals(extension, jt)) {
                moduleFilter[it.filter] = it.module;
            }
        }
    }

    return moduleFilter;
}

std::map<std::string, std::string> Application::getExportFilters() const
{
    std::map<std::string, std::string> filter;
    for (const FileTypeItem& it : _mExportTypes) {
        filter[it.filter] = it.module;
    }

    return filter;
}

//**************************************************************************
// signaling
void Application::slotBeforeChangeDocument(const Document& doc, const Property& prop)
{
    this->signalBeforeChangeDocument(doc, prop);
}

void Application::slotChangedDocument(const Document& doc, const Property& prop)
{
    this->signalChangedDocument(doc, prop);
}

void Application::slotNewObject(const DocumentObject& obj)
{
    this->signalNewObject(obj);
}

void Application::slotDeletedObject(const DocumentObject& obj)
{
    if (obj.getDocument() && obj.getDocument()->collaborationNotificationsReplaying()) {
        // The document isolates its replay subscribers, but this relay must
        // also isolate its own subscribers so Selection and all GUI observers
        // see the deletion before the document releases the retired object.
        this->signalDeletedObject.emit_resilient(
            [](std::exception_ptr failure) {
                try {
                    std::rethrow_exception(failure);
                }
                catch (const std::exception& exception) {
                    FC_WARN("Deferred application deletion observer failed: " << exception.what());
                }
                catch (...) {
                    FC_WARN("Deferred application deletion observer failed with unknown exception");
                }
            },
            obj);
    }
    else {
        this->signalDeletedObject(obj);
    }
}

void Application::slotBeforeChangeObject(const DocumentObject& obj, const Property& prop)
{
    this->signalBeforeChangeObject(obj, prop);
}

void Application::slotChangedObject(const DocumentObject& obj, const Property& prop)
{
    this->signalChangedObject(obj, prop);
}

void Application::slotRelabelObject(const DocumentObject& obj)
{
    this->signalRelabelObject(obj);
}

void Application::slotActivatedObject(const DocumentObject& obj)
{
    this->signalActivatedObject(obj);
}

void Application::slotUndoDocument(const Document& doc)
{
    this->signalUndoDocument(doc);
}

void Application::slotRedoDocument(const Document& doc)
{
    this->signalRedoDocument(doc);
}

void Application::slotRecomputedObject(const DocumentObject& obj)
{
    this->signalObjectRecomputed(obj);
}

void Application::slotRecomputed(const Document& doc)
{
    this->signalRecomputed(doc);
}

App::ResilientMainThreadSignal<void(const App::Document&)>&
Application::signalBecameStableDocument()
{
    // Python observers may be released during late interpreter teardown.
    // Process-lifetime storage keeps their scoped connections independent of
    // function-static destruction order without changing Application layout.
    static auto* signal =
        new App::ResilientMainThreadSignal<void(const App::Document&)>;
    return *signal;
}

void Application::slotBecameStableDocument(const Document& doc)
{
    this->signalBecameStableDocument()(doc);
}

void Application::slotBeforeRecompute(const Document& doc)
{
    this->signalBeforeRecomputeDocument(doc);
}

void Application::slotOpenTransaction(const Document &doc, std::string name)
{
    this->signalOpenTransaction(doc, std::move(name));
}

void Application::slotCommitTransaction(const Document& doc)
{
    this->signalCommitTransaction(doc);
}

void Application::slotAbortTransaction(const Document& doc)
{
    this->signalAbortTransaction(doc);
}

void Application::slotStartSaveDocument(const Document& doc, const std::string& filename)
{
    this->signalStartSaveDocument(doc, filename);
}

void Application::invalidateDocumentPathCache() const noexcept
{
    std::lock_guard lock(_documentPathCacheMutex);
    DocFileMap.clear();
    ++_documentPathCacheGeneration;
}

void Application::slotFinishSaveDocument(const Document& doc, const std::string& filename)
{
    invalidateDocumentPathCache();
    try {
        this->signalFinishSaveDocument(doc, filename);
    }
    catch (const Base::Exception& exception) {
        Base::Console().error("Legacy finish-save observer failed: {}\n", exception.what());
    }
    catch (const std::exception& exception) {
        Base::Console().error("Legacy finish-save observer failed: {}\n", exception.what());
    }
    catch (...) {
        Base::Console().error("Legacy finish-save observer failed with an unknown exception\n");
    }
}

void Application::slotChangePropertyEditor(const Document& doc, const Property& prop)
{
    this->signalChangePropertyEditor(doc, prop);
}

//**************************************************************************
// Init, Destruct and singleton

Application * Application::_pcSingleton = nullptr;

int Application::_argc;
char ** Application::_argv;


void Application::cleanupUnits()
{
    try {
        Base::PyGILStateLocker lock;
        Py::Module mod (Py::Module("FreeCAD").getAttr("Units").ptr());

        Py::List attr(mod.dir());
        for (Py::List::iterator it = attr.begin(); it != attr.end(); ++it) {
            mod.delAttr(Py::String(*it));
        }
    }
    catch (Py::Exception& e) {
        Base::PyGILStateLocker lock;
        e.clear();
    }
}

void Application::destruct()
{
    // saving system parameter
    if (_pcSysParamMngr->IgnoreSave()) {
        Base::Console().warning("Discard system parameter\n");
    }
    else {
        Base::Console().log("Saving system parameter...\n");
        _pcSysParamMngr->SaveDocument();
        Base::Console().log("Saving system parameter...done\n");
    }
    // saving the User parameter
    if (_pcUserParamMngr->IgnoreSave()) {
        Base::Console().warning("Discard user parameter\n");
    }
    else {
        Base::Console().log("Saving user parameter...\n");
        _pcUserParamMngr->SaveDocument();
        Base::Console().log("Saving user parameter...done\n");
    }

    // now save all other parameter files
    auto& paramMgr = _pcSingleton->mpcPramManager;
    for (const auto &it : paramMgr) {
        if ((it.second != _pcSysParamMngr) && (it.second != _pcUserParamMngr)) {
            if (it.second->HasSerializer() && !it.second->IgnoreSave()) {
                Base::Console().log("Saving {}...\n", it.first);
                it.second->SaveDocument();
                Base::Console().log("Saving {}...done\n", it.first);
            }
        }
    }

    paramMgr.clear();
    _pcSysParamMngr = nullptr;
    _pcUserParamMngr = nullptr;

#ifdef FC_DEBUG
    // Do this only in debug mode for memory leak checkers
    cleanupUnits();
#endif

    CleanupProcess::callCleanup();

    // not initialized or double destruct!
    assert(_pcSingleton);
    delete _pcSingleton;

    // We must detach from console and delete the observer to save our file
    destructObserver();

    Base::Interpreter().finalize();

    Base::ScriptFactorySingleton::Destruct();
    Base::InterpreterSingleton::Destruct();
    Base::Type::destruct();
    ParameterManager::Terminate();
    SafeMode::Destruct();
}

void Application::destructObserver()
{
    if ( _pConsoleObserverFile ) {
        Base::Console().detachObserver(_pConsoleObserverFile);
        delete _pConsoleObserverFile;
        _pConsoleObserverFile = nullptr;
    }
    if ( _pConsoleObserverStd ) {
        Base::Console().detachObserver(_pConsoleObserverStd);
        delete _pConsoleObserverStd;
        _pConsoleObserverStd = nullptr;
    }
}

namespace
{
void initExceptions()
{
    // register exception producer types
    // NOLINTBEGIN
    new Base::ExceptionProducer<Base::AbortException>;
    new Base::ExceptionProducer<Base::XMLBaseException>;
    new Base::ExceptionProducer<Base::XMLParseException>;
    new Base::ExceptionProducer<Base::XMLAttributeError>;
    new Base::ExceptionProducer<Base::FileException>;
    new Base::ExceptionProducer<Base::FileSystemError>;
    new Base::ExceptionProducer<Base::BadFormatError>;
    new Base::ExceptionProducer<Base::MemoryException>;
    new Base::ExceptionProducer<Base::AccessViolation>;
    new Base::ExceptionProducer<Base::AbnormalProgramTermination>;
    new Base::ExceptionProducer<Base::UnknownProgramOption>;
    new Base::ExceptionProducer<Base::ProgramInformation>;
    new Base::ExceptionProducer<Base::TypeError>;
    new Base::ExceptionProducer<Base::ValueError>;
    new Base::ExceptionProducer<Base::IndexError>;
    new Base::ExceptionProducer<Base::NameError>;
    new Base::ExceptionProducer<Base::ImportError>;
    new Base::ExceptionProducer<Base::AttributeError>;
    new Base::ExceptionProducer<Base::RuntimeError>;
    new Base::ExceptionProducer<Base::BadGraphError>;
    new Base::ExceptionProducer<Base::NotImplementedError>;
    new Base::ExceptionProducer<Base::ZeroDivisionError>;
    new Base::ExceptionProducer<Base::ReferenceError>;
    new Base::ExceptionProducer<Base::ExpressionError>;
    new Base::ExceptionProducer<Base::ParserError>;
    new Base::ExceptionProducer<Base::UnicodeError>;
    new Base::ExceptionProducer<Base::OverflowError>;
    new Base::ExceptionProducer<Base::UnderflowError>;
    new Base::ExceptionProducer<Base::UnitsMismatchError>;
    new Base::ExceptionProducer<Base::CADKernelError>;
    new Base::ExceptionProducer<Base::RestoreError>;
    new Base::ExceptionProducer<Base::PropertyError>;
    // NOLINTEND
}
}

void Application::init(int argc, char ** argv)
{
    try {
        // Establish the initial Base snapshot before application or GUI preferences can override it.
        Base::publishNumericLocaleContext(
            Base::createNumericLocaleContext()
        );

        Base::SystemHandler::installNewHandler();
        Base::SystemHandler::installSegfaultHandler();

        initTypes();

        initConfig(argc,argv);

        // Set up our crash reporting AFTER the call to initConfig, but BEFORE we start doing
        // things that might crash...
        initCrashReporter();

        initApplication();
        initExceptions();
    }
    catch (...) {
        // force the log to flush
        destructObserver();
        throw;
    }
}

// clang-format off
void Application::initTypes()
{
    // Base types
    Base::Type                      ::init();
    Base::BaseClass                 ::init();
    Base::Exception                 ::init();
    Base::AbortException            ::init();
    Base::Persistence               ::init();

    // Complex data classes
    Data::ComplexGeoData            ::init();
    Data::Segment                   ::init();

    // Properties
    // Note: the order matters
    App::Property                   ::init();
    App::PropertyContainer          ::init();
    App::PropertyLists              ::init();
    App::PropertyBool               ::init();
    App::PropertyBoolList           ::init();
    App::PropertyFloat              ::init();
    App::PropertyFloatList          ::init();
    App::PropertyFloatConstraint    ::init();
    App::PropertyPrecision          ::init();
    App::PropertyQuantity           ::init();
    App::PropertyQuantityConstraint ::init();
    App::PropertyInteger            ::init();
    App::PropertyIntegerConstraint  ::init();
    App::PropertyPercent            ::init();
    App::PropertyEnumeration        ::init();
    App::PropertyIntegerList        ::init();
    App::PropertyIntPairList        ::init();
    App::PropertyIntegerSet         ::init();
    App::PropertyMap                ::init();
    App::PropertyString             ::init();
    App::PropertyPersistentObject   ::init();
    App::PropertyUUID               ::init();
    App::PropertyFont               ::init();
    App::PropertyStringList         ::init();
    App::PropertyLinkBase           ::init();
    App::PropertyLinkListBase       ::init();
    App::PropertyLink               ::init();
    App::PropertyLinkChild          ::init();
    App::PropertyLinkGlobal         ::init();
    App::PropertyLinkHidden         ::init();
    App::PropertyLinkSub            ::init();
    App::PropertyLinkSubChild       ::init();
    App::PropertyLinkSubGlobal      ::init();
    App::PropertyLinkSubHidden      ::init();
    App::PropertyLinkList           ::init();
    App::PropertyLinkListChild      ::init();
    App::PropertyLinkListGlobal     ::init();
    App::PropertyLinkListHidden     ::init();
    App::PropertyLinkSubList        ::init();
    App::PropertyLinkSubListChild   ::init();
    App::PropertyLinkSubListGlobal  ::init();
    App::PropertyLinkSubListHidden  ::init();
    App::PropertyXLink              ::init();
    App::PropertyXLinkSub           ::init();
    App::PropertyXLinkSubHidden     ::init();
    App::PropertyXLinkSubList       ::init();
    App::PropertyXLinkList          ::init();
    App::PropertyXLinkContainer     ::init();
    App::PropertyMatrix             ::init();
    App::PropertyVector             ::init();
    App::PropertyVectorDistance     ::init();
    App::PropertyPosition           ::init();
    App::PropertyDirection          ::init();
    App::PropertyVectorList         ::init();
    App::PropertyPlacement          ::init();
    App::PropertyPlacementList      ::init();
    App::PropertyPlacementLink      ::init();
    App::PropertyRotation           ::init();
    App::PropertyGeometry           ::init();
    App::PropertyComplexGeoData     ::init();
    App::PropertyColor              ::init();
    App::PropertyColorList          ::init();
    App::PropertyMaterial           ::init();
    App::PropertyMaterialList       ::init();
    App::PropertyPath               ::init();
    App::PropertyFile               ::init();
    App::PropertyFileIncluded       ::init();
    App::PropertyPythonObject       ::init();
    App::PropertyExpressionContainer::init();
    App::PropertyExpressionEngine   ::init();
    // all know unit properties
    App::PropertyAcceleration               ::init();
    App::PropertyAmountOfSubstance          ::init();
    App::PropertyAngle                      ::init();
    App::PropertyArea                       ::init();
    App::PropertyCompressiveStrength        ::init();
    App::PropertyCurrentDensity             ::init();
    App::PropertyDensity                    ::init();
    App::PropertyDissipationRate            ::init();
    App::PropertyDistance                   ::init();
    App::PropertyDynamicViscosity           ::init();
    App::PropertyElectricalCapacitance      ::init();
    App::PropertyElectricalConductance      ::init();
    App::PropertyElectricalConductivity     ::init();
    App::PropertyElectricalInductance       ::init();
    App::PropertyElectricalResistance       ::init();
    App::PropertyElectricCharge             ::init();
    App::PropertySurfaceChargeDensity       ::init();
    App::PropertyVolumeChargeDensity        ::init();
    App::PropertyElectricCurrent            ::init();
    App::PropertyElectricPotential          ::init();
    App::PropertyElectromagneticPotential   ::init();
    App::PropertyFrequency                  ::init();
    App::PropertyForce                      ::init();
    App::PropertyHeatFlux                   ::init();
    App::PropertyMassMomentOfInertia        ::init();
    App::PropertyAreaMomentOfInertia        ::init();
    App::PropertyInverseArea                ::init();
    App::PropertyInverseLength              ::init();
    App::PropertyInverseVolume              ::init();
    App::PropertyKinematicViscosity         ::init();
    App::PropertyLength                     ::init();
    App::PropertyLuminousIntensity          ::init();
    App::PropertyMagneticFieldStrength      ::init();
    App::PropertyMagneticFlux               ::init();
    App::PropertyMagneticFluxDensity        ::init();
    App::PropertyMagnetization              ::init();
    App::PropertyMass                       ::init();
    App::PropertyMoment                     ::init();
    App::PropertyPressure                   ::init();
    App::PropertyPower                      ::init();
    App::PropertyShearModulus               ::init();
    App::PropertySpecificEnergy             ::init();
    App::PropertySpecificHeat               ::init();
    App::PropertySpeed                      ::init();
    App::PropertyStiffness                  ::init();
    App::PropertyStiffnessDensity           ::init();
    App::PropertyStress                     ::init();
    App::PropertyTemperature                ::init();
    App::PropertyThermalConductivity        ::init();
    App::PropertyThermalExpansionCoefficient::init();
    App::PropertyThermalTransferCoefficient ::init();
    App::PropertyTime                       ::init();
    App::PropertyUltimateTensileStrength    ::init();
    App::PropertyVacuumPermittivity         ::init();
    App::PropertyVelocity                   ::init();
    App::PropertyVolume                     ::init();
    App::PropertyVolumeFlowRate             ::init();
    App::PropertyVolumetricThermalExpansionCoefficient::init();
    App::PropertyWork                       ::init();
    App::PropertyYieldStrength              ::init();
    App::PropertyYoungsModulus              ::init();

    // Extension classes
    App::Extension                     ::init();
    App::ExtensionContainer            ::init();
    App::DocumentObjectExtension       ::init();
    App::GroupExtension                ::init();
    App::GroupExtensionPython          ::init();
    App::GeoFeatureGroupExtension      ::init();
    App::GeoFeatureGroupExtensionPython::init();
    App::OriginGroupExtension          ::init();
    App::OriginGroupExtensionPython    ::init();
    App::LinkBaseExtension             ::init();
    App::LinkBaseExtensionPython       ::init();
    App::LinkExtension                 ::init();
    App::LinkExtensionPython           ::init();
    App::SuppressibleExtension         ::init();
    App::SuppressibleExtensionPython   ::init();

    // Document classes
    App::TransactionalObject       ::init();
    App::DocumentObject            ::init();
    App::GeoFeature                ::init();

    // Test features
    App::FeatureTest               ::init();
    App::FeatureTestException      ::init();
    App::FeatureTestColumn         ::init();
    App::FeatureTestRow            ::init();
    App::FeatureTestAbsAddress     ::init();
    App::FeatureTestPlacement      ::init();
    App::FeatureTestAttribute      ::init();
    App::FeatureTestAsyncBlocker   ::init();

    // Feature class
    App::FeaturePython             ::init();
    App::GeometryPython            ::init();
    App::Document                  ::init();
    App::DocumentObjectGroup       ::init();
    App::DocumentObjectGroupPython ::init();
    App::DocumentObjectFileIncluded::init();
    Image::ImagePlane              ::init();
    App::InventorObject            ::init();
    App::VRMLObject                ::init();
    App::Annotation                ::init();
    App::AnnotationLabel           ::init();
    App::MaterialObject            ::init();
    App::MaterialObjectPython      ::init();
    App::TextDocument              ::init();
    App::Placement                 ::init();
    App::PlacementPython           ::init();
    App::DatumElement              ::init();
    App::Plane                     ::init();
    App::Line                      ::init();
    App::Point                     ::init();
    App::LocalCoordinateSystem     ::init();
    App::Part                      ::init();
    App::Origin                    ::init();
    App::Link                      ::init();
    App::LinkPython                ::init();
    App::LinkElement               ::init();
    App::LinkElementPython         ::init();
    App::LinkGroup                 ::init();
    App::LinkGroupPython           ::init();
    App::VarSet                    ::init();

    // Expression classes
    App::Expression                ::init();
    App::UnitExpression            ::init();
    App::NumberExpression          ::init();
    App::ConstantExpression        ::init();
    App::OperatorExpression        ::init();
    App::VariableExpression        ::init();
    App::ConditionalExpression     ::init();
    App::StringExpression          ::init();
    App::FunctionExpression        ::init();
    App::RangeExpression           ::init();
    App::PyObjectExpression        ::init();

    // Topological naming classes
    App::StringHasher              ::init();
    App::StringID                  ::init();

    // register transaction type
    new App::TransactionProducer<TransactionDocumentObject>
            (DocumentObject::getClassTypeId());

    // register exception producer types
    // NOLINTBEGIN
    new Base::ExceptionProducer<Base::AbortException>;
    new Base::ExceptionProducer<Base::XMLBaseException>;
    new Base::ExceptionProducer<Base::XMLParseException>;
    new Base::ExceptionProducer<Base::XMLAttributeError>;
    new Base::ExceptionProducer<Base::FileException>;
    new Base::ExceptionProducer<Base::FileSystemError>;
    new Base::ExceptionProducer<Base::BadFormatError>;
    new Base::ExceptionProducer<Base::MemoryException>;
    new Base::ExceptionProducer<Base::AccessViolation>;
    new Base::ExceptionProducer<Base::AbnormalProgramTermination>;
    new Base::ExceptionProducer<Base::UnknownProgramOption>;
    new Base::ExceptionProducer<Base::ProgramInformation>;
    new Base::ExceptionProducer<Base::TypeError>;
    new Base::ExceptionProducer<Base::ValueError>;
    new Base::ExceptionProducer<Base::IndexError>;
    new Base::ExceptionProducer<Base::NameError>;
    new Base::ExceptionProducer<Base::ImportError>;
    new Base::ExceptionProducer<Base::AttributeError>;
    new Base::ExceptionProducer<Base::RuntimeError>;
    new Base::ExceptionProducer<Base::BadGraphError>;
    new Base::ExceptionProducer<Base::NotImplementedError>;
    new Base::ExceptionProducer<Base::ZeroDivisionError>;
    new Base::ExceptionProducer<Base::ReferenceError>;
    new Base::ExceptionProducer<Base::ExpressionError>;
    new Base::ExceptionProducer<Base::ParserError>;
    new Base::ExceptionProducer<Base::UnicodeError>;
    new Base::ExceptionProducer<Base::OverflowError>;
    new Base::ExceptionProducer<Base::UnderflowError>;
    new Base::ExceptionProducer<Base::UnitsMismatchError>;
    new Base::ExceptionProducer<Base::CADKernelError>;
    new Base::ExceptionProducer<Base::RestoreError>;
    new Base::ExceptionProducer<Base::PropertyError>;
    // NOLINTEND

    // The service provider does not own its implementations.
    static NullCenterOfMass nullCenterOfMass;
    Base::registerServiceImplementation<CenterOfMassProvider>(&nullCenterOfMass);
}

namespace {

[[noreturn]] void throwProgramHelp(
    const std::string& exe, const boost::program_options::options_description& visible)
{
    std::stringstream str;
    str << exe << '\n' << '\n';
    str << "For a detailed description see https://www.freecad.org/wiki/Start_up_and_Configuration" << '\n'<<'\n';
    str << "Usage: " << exe << " [options] File1 File2 ..." << '\n' << '\n';
    str << visible << '\n';
    throw Base::ProgramInformation(str.str());
}

void parseProgramOptions(int ac, char ** av, const std::string& exe, boost::program_options::variables_map& vm)
{
    // Declare a group of options that will be
    // allowed only on the command line
    boost::program_options::options_description generic("Generic options");
    generic.add_options()
    ("version,v", "Prints version string")
    ("verbose", "Prints verbose version string")
    ("help,h", "Prints help message")
    ("console,c", "Starts in console mode")
    ("response-file", boost::program_options::value<std::string>(),"Can be specified with '@name', too")
    ("dump-config", "Dumps configuration")
    ("get-config", boost::program_options::value<std::string>(), "Prints the value of the requested configuration key")
    ("set-config", boost::program_options::value< std::vector<std::string> >()->multitoken(), "Sets the value of a configuration key")
    ("keep-deprecated-paths", "If set then config files are kept on the old location")
    ("diff,d", "Run a diff between two files")
    ;

    // Declare a group of options that will be
    // allowed both on the command line and in
    // the config file
    std::stringstream descr;
    descr << "Writes " << exe << ".log to the user directory.";
    boost::program_options::options_description config("Configuration");
    config.add_options()
    ("write-log,l", descr.str().c_str())
    ("log-file", boost::program_options::value<std::string>(), "Unlike --write-log this allows logging to an arbitrary file")
    ("user-cfg,u", boost::program_options::value<std::string>(),"User config file to load/save user settings")
    ("system-cfg,s", boost::program_options::value<std::string>(),"System config file to load/save system settings")
    ("run-test,t", boost::program_options::value<std::vector<std::string>>()->composing()->implicit_value(std::vector<std::string>{""}, ""),"Run one or more test cases (repeat -t for multiple). Use 0 (zero) to run all tests. If no argument is provided then return list of all available tests.")
    ("run-open,r", boost::program_options::value<std::vector<std::string>>()->composing()->implicit_value(std::vector<std::string>{""}, ""),"Run one or more test cases (repeat -r for multiple). Use 0 (zero) to run all tests. If no argument is provided then return list of all available tests.  Keeps UI open after test(s) complete.")
    ("module-path,M", boost::program_options::value< std::vector<std::string> >()->composing(),"Additional module paths")
    ("macro-path,E", boost::program_options::value< std::vector<std::string> >()->composing(),"Additional macro paths")
    ("python-path,P", boost::program_options::value< std::vector<std::string> >()->composing(),"Additional python paths")
    ("disable-addon", boost::program_options::value< std::vector<std::string> >()->composing(),"Disable a given addon.")
    ("single-instance", "Allow to run a single instance of the application")
    ("safe-mode", "Force enable safe mode")
    ("pass", boost::program_options::value< std::vector<std::string> >()->multitoken(), "Pass the following arguments to a script through sys.argv. For example, FreeCADCmd script.py --pass other.py")
    ;


    // Hidden options, will be allowed both on the command line and
    // in the config file, but will not be shown to the user.
    boost::program_options::options_description hidden("Hidden options");
    hidden.add_options()
    ("input-file", boost::program_options::value< std::vector<std::string> >(), "input file")
    ("output",     boost::program_options::value<std::string>(),"output file")
    ("hidden",                                             "don't show the main window")
    // this are to ignore for the window system (QApplication)
    ("style",      boost::program_options::value< std::string >(), "set the application GUI style")
    ("stylesheet", boost::program_options::value< std::string >(), "set the application stylesheet")
    ("session",    boost::program_options::value< std::string >(), "restore the application from an earlier session")
    ("reverse",                                               "set the application's layout direction from right to left")
    ("widgetcount",                                           "print debug messages about widgets")
    ("graphicssystem", boost::program_options::value< std::string >(), "backend to be used for on-screen widgets and pixmaps")
    ("display",    boost::program_options::value< std::string >(), "set the X-Server")
    ("geometry ",  boost::program_options::value< std::string >(), "set the X-Window geometry")
    ("font",       boost::program_options::value< std::string >(), "set the X-Window font")
    ("fn",         boost::program_options::value< std::string >(), "set the X-Window font")
    ("background", boost::program_options::value< std::string >(), "set the X-Window background color")
    ("bg",         boost::program_options::value< std::string >(), "set the X-Window background color")
    ("foreground", boost::program_options::value< std::string >(), "set the X-Window foreground color")
    ("fg",         boost::program_options::value< std::string >(), "set the X-Window foreground color")
    ("button",     boost::program_options::value< std::string >(), "set the X-Window button color")
    ("btn",        boost::program_options::value< std::string >(), "set the X-Window button color")
    ("name",       boost::program_options::value< std::string >(), "set the X-Window name")
    ("title",      boost::program_options::value< std::string >(), "set the X-Window title")
    ("visual",     boost::program_options::value< std::string >(), "set the X-Window to color scheme")
    ("ncols",      boost::program_options::value< int    >(), "set the X-Window to color scheme")
    ("cmap",                                                  "set the X-Window to color scheme")
#if defined(FC_OS_MACOSX)
    ("psn",        boost::program_options::value< std::string >(), "process serial number")
#endif
    ;


    //0000723: improper handling of qt specific command line arguments
    std::vector<std::string> args;
    bool merge=false;
    for (int i=1; i<ac; i++) {
        if (merge) {
            merge = false;
            args.back() += "=";
            args.back() += av[i];
        }
        else {
            args.emplace_back(av[i]);
        }
        if (strcmp(av[i],"-style") == 0) {
            merge = true;
        }
        else if (strcmp(av[i],"-stylesheet") == 0) {
            merge = true;
        }
        else if (strcmp(av[i],"-session") == 0) {
            merge = true;
        }
        else if (strcmp(av[i],"-graphicssystem") == 0) {
            merge = true;
        }
    }

    // 0000659: SIGABRT on startup in boost::program_options (Boost 1.49)
    // Add some text to the constructor
    boost::program_options::options_description cmdline_options("Command-line options");
    cmdline_options.add(generic).add(config).add(hidden);

    boost::program_options::options_description config_file_options("Config");
    config_file_options.add(config).add(hidden);

    boost::program_options::options_description visible("Allowed options");
    visible.add(generic).add(config);

    boost::program_options::positional_options_description p;
    p.add("input-file", -1);

    try {
        store( boost::program_options::command_line_parser(args).
               options(cmdline_options).positional(p).extra_parser(Util::customSyntax).run(), vm);

        std::ifstream ifs("FreeCAD.cfg");
        if (ifs)
            store(parse_config_file(ifs, config_file_options), vm);
        notify(vm);
    }
    catch (const std::exception& e) {
        std::stringstream str;
        str << e.what() << '\n' << '\n' << visible << '\n';
        throw Base::UnknownProgramOption(str.str());
    }
    catch (...) {
        std::stringstream str;
        str << "Wrong or unknown option, bailing out!" << '\n' << '\n' << visible << '\n';
        throw Base::UnknownProgramOption(str.str());
    }

    if (vm.contains("help")) {
        throwProgramHelp(exe, visible);
    }

    if (vm.contains("response-file")) {
        // Load the file and tokenize it
        std::ifstream ifs(vm["response-file"].as<std::string>().c_str());
        if (!ifs) {
            Base::Console().error("Could no open the response file\n");
            std::stringstream str;
            str << "Could no open the response file: '"
                << vm["response-file"].as<std::string>() << "'" << '\n';
            throw Base::UnknownProgramOption(str.str());
        }
        // Read the whole file into a string
        std::stringstream ss;
        ss << ifs.rdbuf();
        // Split the file content
        const std::string responseText = ss.str();
        boost::char_separator<char> sep(" \n\r");
        boost::tokenizer<boost::char_separator<char> > tok(responseText, sep);
        std::vector<std::string> args2;
        copy(tok.begin(), tok.end(), back_inserter(args2));
        // Parse the file and store the options
        store( boost::program_options::command_line_parser(args2).
               options(cmdline_options).positional(p).extra_parser(Util::customSyntax).run(), vm);
        if (vm.contains("help")) {
            throwProgramHelp(exe, visible);
        }
    }
}

void processProgramOptions(const boost::program_options::variables_map& vm, std::map<std::string,std::string>& mConfig)
{
    if (vm.contains("version") && !vm.contains("verbose")) {
        std::stringstream str;
        str << mConfig["ExeName"] << " " << mConfig["ExeVersion"]
            << " Revision: " << mConfig["BuildRevision"] << '\n';
        if (vm.count("verbose")) {
            App::ProgramInformation::getVerboseCommonInfo(str, mConfig);
        }
        throw Base::ProgramInformation(str.str());
    }

    if (vm.contains("module-path")) {
        auto  Mods = vm["module-path"].as< std::vector<std::string> >();
        std::string temp;
        for (const auto & It : Mods)
            temp += It + ";";
        temp.erase(temp.end()-1);
        mConfig["AdditionalModulePaths"] = temp;
    }

    if (vm.contains("macro-path")) {
        std::vector<std::string> Macros = vm["macro-path"].as< std::vector<std::string> >();
        std::string temp;
        for (const auto & It : Macros)
            temp += It + ";";
        temp.erase(temp.end()-1);
        mConfig["AdditionalMacroPaths"] = std::move(temp);
    }

    if (vm.contains("python-path")) {
        auto  Paths = vm["python-path"].as< std::vector<std::string> >();
        for (const auto & It : Paths)
            Base::Interpreter().addPythonPath(It.c_str());
    }

    if (vm.contains("disable-addon")) {
        auto Addons = vm["disable-addon"].as< std::vector<std::string> >();
        std::string temp;
        for (const auto & It : Addons) {
            temp += It + ";";
        }
        temp.erase(temp.end()-1);
        mConfig["DisabledAddons"] = temp;
    }

    if (vm.contains("input-file")) {
        auto  files(vm["input-file"].as< std::vector<std::string> >());
        int OpenFileCount=0;
        for (const auto & It : files) {

            std::ostringstream temp;
            temp << "OpenFile" << OpenFileCount;
            mConfig[temp.str()] = It;
            OpenFileCount++;
        }
        std::ostringstream buffer;
        buffer << OpenFileCount;
        mConfig["OpenFileCount"] = buffer.str();
    }

    if (vm.contains("output")) {
        mConfig["SaveFile"] = vm["output"].as<std::string>();
    }

    if (vm.contains("hidden")) {
        mConfig["StartHidden"] = "1";
    }

    if (vm.contains("write-log")) {
        mConfig["LoggingFile"] = "1";
        mConfig["LoggingFileName"] = mConfig["UserAppData"] + mConfig["ExeName"] + ".log";
    }

    if (vm.contains("log-file")) {
        mConfig["LoggingFile"] = "1";
        mConfig["LoggingFileName"] = vm["log-file"].as<std::string>();
    }

    if (vm.contains("user-cfg")) {
        mConfig["UserParameter"] = vm["user-cfg"].as<std::string>();
    }

    if (vm.contains("system-cfg")) {
        mConfig["SystemParameter"] = vm["system-cfg"].as<std::string>();
    }

    if (vm.contains("run-test") || vm.contains("run-open")) {
        std::vector<std::string> testCases;
        bool runAll = false;
        bool printAll = false;
        for (const char* key : {"run-open", "run-test"}) {
            if (vm.contains(key)) {
                auto v = vm[key].as<std::vector<std::string>>();
                for (const auto& s : v) {
                    if (s == "0") {
                        runAll = true;
                    }
                    else if (s.empty()) {
                        printAll = true;
                    }
                }
                testCases.insert(testCases.end(), v.begin(), v.end());
            }
        }

        if (printAll) {
            testCases = {"TestApp.PrintAll"};
        }
        else if (runAll) {
            testCases = {"TestApp.All"};
        }

        mConfig["TestCase"] = boost::join(testCases, ",");
        mConfig["RunMode"] = "Internal";
        mConfig["ScriptFileName"] = "FreeCADTest";
        mConfig["ExitTests"] = vm.contains("run-open") ? "no" : "yes";
    }

    if (vm.contains("single-instance")) {
        mConfig["SingleInstance"] = "1";
    }

    if (vm.contains("dump-config")) {
        std::stringstream str;
        for (const auto & it : mConfig) {
            str << it.first << "=" << it.second << '\n';
        }
        throw Base::ProgramInformation(str.str());
    }

    if (vm.contains("get-config")) {
        auto configKey = vm["get-config"].as<std::string>();
        std::stringstream str;
        std::map<std::string,std::string>::iterator pos;
        pos = mConfig.find(configKey);
        if (pos != mConfig.end()) {
            str << pos->second;
        }
        str << '\n';
        throw Base::ProgramInformation(str.str());
    }

    if (vm.contains("set-config")) {
        auto  configKeyValue = vm["set-config"].as< std::vector<std::string> >();
        for (const auto& it : configKeyValue) {
            auto pos = it.find('=');
            if (pos != std::string::npos) {
                std::string key = it.substr(0, pos);
                std::string val = it.substr(pos + 1);
                mConfig[key] = std::move(val);
            }
        }
    }

    if (vm.contains("diff")) {
        if (mConfig["OpenFileCount"] != "2") {
            throw Base::UnknownProgramOption("Exactly two files must be specified for --diff\n");
        }
        if (vm.contains("run-test") || vm.contains("run-open")) {
            throw Base::UnknownProgramOption("--diff cannot be combined with test options\n");
        }
        mConfig["RunMode"] = "Internal";
        mConfig["ScriptFileName"] = "FreeCADDiff";
        // A difftool must own its window and lifetime, even with a persisted
        // SingleInstance setting or an explicit --single-instance option.
        mConfig.erase("SingleInstance");
    }
}

}
// clang-format on

void Application::initConfig(int argc, char ** argv)
{
    // find the home path....
    mConfig["AppHomePath"] = Base::FileInfo::pathToString(
        ApplicationDirectories::findHomePath(argv[0])
    );

    // Version of the application extracted from SubWCRef into src/Build/Version.h
    // We only set these keys if not yet defined. Therefore it suffices to search
    // only for 'BuildVersionMajor'.
    if (Application::Config().find("BuildVersionMajor") == Application::Config().end()) {
        std::stringstream str;
        str << Base::FCVersionInfo::VersionMajor()
            << "." << Base::FCVersionInfo::VersionMinor()
            << "." << Base::FCVersionInfo::VersionPoint();
        Application::Config()["ExeVersion"         ] = str.str();
        Application::Config()["BuildVersionMajor"  ] = Base::FCVersionInfo::VersionMajor();
        Application::Config()["BuildVersionMinor"  ] = Base::FCVersionInfo::VersionMinor();
        Application::Config()["BuildVersionPoint"  ] = Base::FCVersionInfo::VersionPoint();
        Application::Config()["BuildVersionSuffix" ] = Base::FCVersionInfo::VersionSuffix();
        Application::Config()["BuildRevision"      ] = Base::FCVersionInfo::Revision();
        Application::Config()["BuildRepositoryURL" ] = Base::FCVersionInfo::RepositoryURL();
        Application::Config()["BuildRevisionDate"  ] = Base::FCVersionInfo::RevisionDate();
        if (auto hash = Base::FCVersionInfo::RepositoryHash(); !hash.empty()) {
            Application::Config()["BuildRevisionHash"] = hash;
        }
        if (auto branch = Base::FCVersionInfo::RepositoryBranch(); !branch.empty()) {
            Application::Config()["BuildRevisionBranch"] = branch;
        }
        if (auto type = Base::FCVersionInfo::BuildType(); !type.empty()) {
            Application::Config()["BuildType"] = type;
        }
    }

    _argc = argc;
    _argv = argv;

    // Now it's time to read-in the file branding.xml if it exists
    Branding brand;
    QString binDir = QString::fromUtf8((mConfig["AppHomePath"] + "bin").c_str());
    QFileInfo fi(binDir, QStringLiteral("branding.xml"));
    if (fi.exists() && brand.readFile(fi.absoluteFilePath())) {
        Branding::XmlConfig cfg = brand.getUserDefines();
        for (Branding::XmlConfig::iterator it = cfg.begin(); it != cfg.end(); ++it) {
            Application::Config()[it.key()] = it.value();
        }
    }

    boost::program_options::variables_map vm;
    {
        BOOST_SCOPE_EXIT_ALL(&) {
            // console-mode needs to be set (if possible) also in case parseProgramOptions
            // throws, as it's needed when reporting such exceptions
            if (vm.contains("console")) {
                mConfig["Console"] = "1";
                mConfig["RunMode"] = "Cmd";
            }
        };
        parseProgramOptions(argc, argv, mConfig["ExeName"], vm);
    }

    if (vm.contains("keep-deprecated-paths")) {
        mConfig["KeepDeprecatedPaths"] = "1";
    }

    if (vm.contains("safe-mode")) {
        mConfig["SafeMode"] = "1";
    }

    // extract home paths
    _appDirs = std::make_unique<ApplicationDirectories>(mConfig);

#   ifdef FC_DEBUG
    mConfig["Debug"] = "1";
#   else
    mConfig["Debug"] = "0";
#   endif

    if (!Py_IsInitialized()) {
        // init python
        PyImport_AppendInittab ("FreeCAD", init_freecad_module);
        PyImport_AppendInittab ("__FreeCADBase__", init_freecad_base_module);
    }
    else {
        // "import FreeCAD" in a normal Python 3.12 interpreter would raise
        //     Fatal Python error: PyImport_AppendInittab:
        //         PyImport_AppendInittab() may not be called after Py_Initialize()
        //  because the (external) interpreter is already initialized.
        //  Therefore we use a workaround as described in https://stackoverflow.com/a/57019607

        PyObject* sysModules = PyImport_GetModuleDict();

        auto moduleName = "FreeCAD";
        PyImport_AddModule(moduleName);
        PyObject *pyModule = init_freecad_module();
        PyDict_SetItemString(sysModules, moduleName, pyModule);
        Py_DECREF(pyModule);

        moduleName = "__FreeCADBase__";
        PyImport_AddModule(moduleName);
        pyModule = init_freecad_base_module();
        PyDict_SetItemString(sysModules, moduleName, pyModule);
        Py_DECREF(pyModule);
    }

    std::string pythonpath = Base::Interpreter().init(argc,argv);
    if (!pythonpath.empty())
        mConfig["PythonSearchPath"] = pythonpath;
    else
        Base::Console().warning("Encoding of Python paths failed\n");

    // Handle the options that have impact on the init process
    processProgramOptions(vm, mConfig);

    // Init console ===========================================================
    Base::PyGILStateLocker lock;
    _pConsoleObserverStd = new Base::ConsoleObserverStd();
    Base::Console().attachObserver(_pConsoleObserverStd);
    if (mConfig["LoggingConsole"] != "1") {
        _pConsoleObserverStd->bMsg = false;
        _pConsoleObserverStd->bLog = false;
        _pConsoleObserverStd->bWrn = false;
        _pConsoleObserverStd->bErr = false;
    }

    // file logging Init ===========================================================
    if (mConfig["LoggingFile"] == "1") {
        _pConsoleObserverFile = new Base::ConsoleObserverFile(mConfig["LoggingFileName"].c_str());
        Base::Console().attachObserver(_pConsoleObserverFile);
    }
    else
        _pConsoleObserverFile = nullptr;

    App::installConsoleQtBridge();
    App::installTranslationQtBridge();

    // Banner ===========================================================
    if (mConfig["RunMode"] != "Cmd" && !(vm.contains("verbose") && vm.contains("version"))) {
        // Remove banner if FreeCAD is invoked via the -c command as regular
        // Python interpreter
        if (mConfig["Verbose"] != "Strict")
            Base::Console().message("{} {}, Libs: {}.{}.{}{}R{}\n{}",
                              mConfig["ExeName"],
                              mConfig["ExeVersion"],
                              mConfig["BuildVersionMajor"],
                              mConfig["BuildVersionMinor"],
                              mConfig["BuildVersionPoint"],
                              mConfig["BuildVersionSuffix"],
                              mConfig["BuildRevision"],
                              mConfig["CopyrightInfo"]);
        else
            Base::Console().message("{} {}, Libs: {}.{}.{}{}R{}\n",
                              mConfig["ExeName"],
                              mConfig["ExeVersion"],
                              mConfig["BuildVersionMajor"],
                              mConfig["BuildVersionMinor"],
                              mConfig["BuildVersionPoint"],
                              mConfig["BuildVersionSuffix"],
                              mConfig["BuildRevision"]);

        if (SafeMode::SafeModeEnabled()) {
            Base::Console().message("FreeCAD is running in _SAFE_MODE_.\n"
                              "Safe mode temporarily disables your configurations and "
                              "addons. Restart the application to exit safe mode.\n\n");
        }
    }
    LoadParameters();

    auto loglevelParam = _pcUserParamMngr->GetGroup("BaseApp/LogLevels");
    const auto &loglevels = loglevelParam->GetIntMap();
    bool hasDefault = false;
    for (const auto &v : loglevels) {
        if (v.first == "Default") {
#ifndef FC_DEBUG
            if (v.second>=0) {
                hasDefault = true;
                Base::Console().setDefaultLogLevel(v.second);
            }
#endif
        }
        else if (v.first == "DebugDefault") {
#ifdef FC_DEBUG
            if (v.second>=0) {
                hasDefault = true;
                Base::Console().setDefaultLogLevel(static_cast<int>(v.second));
            }
#endif
        }
        else {
            *Base::Console().getLogLevel(v.first.c_str()) = static_cast<int>(v.second);
        }
    }

    if (!hasDefault) {
#ifdef FC_DEBUG
        loglevelParam->SetInt("DebugDefault", Base::Console().logLevel(-1));
#else
        loglevelParam->SetInt("Default", Base::Console().logLevel(-1));
#endif
    }

    // Change application tmp. directory
    std::string tmpPath = _pcUserParamMngr->GetGroup("BaseApp/Preferences/General")->GetASCII("TempPath");
    Base::FileInfo di(tmpPath);
    if (di.exists() && di.isDir()) {
        mConfig["AppTempPath"] = tmpPath + PATHSEP;
    }


    // capture python variables
    SaveEnv("PYTHONPATH");
    SaveEnv("PYTHONHOME");
    SaveEnv("TCL_LIBRARY");
    SaveEnv("TCLLIBPATH");

    // capture CasCade variables
    SaveEnv("CSF_MDTVFontDirectory");
    SaveEnv("CSF_MDTVTexturesDirectory");
    SaveEnv("CSF_UnitsDefinition");
    SaveEnv("CSF_UnitsLexicon");
    SaveEnv("CSF_StandardDefaults");
    SaveEnv("CSF_PluginDefaults");
    SaveEnv("CSF_LANGUAGE");
    SaveEnv("CSF_SHMessage");
    SaveEnv("CSF_XCAFDefaults");
    SaveEnv("CSF_GraphicShr");
    SaveEnv("CSF_IGESDefaults");
    SaveEnv("CSF_STEPDefaults");

    // capture path
    SaveEnv("PATH");

    // Save version numbers of the libraries
#ifdef OCC_VERSION_STRING_EXT
    mConfig["OCC_VERSION"] = OCC_VERSION_STRING_EXT;
#endif
    mConfig["BOOST_VERSION"] = BOOST_LIB_VERSION;
    mConfig["PYTHON_VERSION"] = PY_VERSION;
    mConfig["QT_VERSION"] = QT_VERSION_STR;
    mConfig["COIN3D_VERSION"] = fcCoin3dVersion;
    mConfig["COIN3D_SOURCE"] = fcCoin3dSource;
    mConfig["PIVY_VERSION"] = fcPivyVersion;
    mConfig["PIVY_SOURCE"] = fcPivySource;
    mConfig["EIGEN_VERSION"] = fcEigen3Version;
    mConfig["PYSIDE_VERSION"] = fcPysideVersion;
#ifdef SMESH_VERSION_STR
    mConfig["SMESH_VERSION"] = SMESH_VERSION_STR;
#endif
    mConfig["XERCESC_VERSION"] = fcXercescVersion;
    mConfig["CLIPPER2_VERSION"] = fcClipper2Version;


    logStatus();

    if (vm.contains("verbose") && vm.contains("version")) {
        Application::_pcSingleton = new Application(mConfig);
        throw Base::ProgramInformation(ProgramInformation::verboseVersionEmitMessage);
    }
}

void Application::SaveEnv(const char* s)
{
    if (auto c = getenvUTF8(s)) {
        mConfig[s] = c.value();
    }
}

void Application::initCrashReporter()
{
    // Make sure anything that escapes doesn't abort startup: this is non-fatal
    try {
        const std::string crashReportsDirectory {getUserAppDataDir() + "CrashReports"};
        Base::CrashReporter::Writer::prewarm();
        Base::CrashReporter::Writer::install(crashReportsDirectory);
        Base::CrashReporter::Manager::scan(
            crashReportsDirectory,
            {},
            App::ProgramInformation::prettyProductInfoWrapper());
    } catch (Base::Exception &e) {
        Base::Console().warning("Crash reporting failed during startup:\n{}\n", e.getMessage());
    } catch (std::exception &e) {
        Base::Console().warning("Crash reporting failed during startup:\n{}\n", e.what());
    } catch (...) {
        Base::Console().warning("Crash reporting failed during startup\n");
    }
}

void Application::initApplication()
{
    // interpreter and Init script ==========================================================
    // register scripts
    new Base::ScriptProducer( "CMakeVariables", CMakeVariables );
    new Base::ScriptProducer( "FreeCADInit",    FreeCADInit    );
    new Base::ScriptProducer( "FreeCADTest",    FreeCADTest    );
    new Base::ScriptProducer( "FreeCADDiff",    FreeCADDiff    );

    // creating the application
    if (mConfig["Verbose"] != "Strict")
        Base::Console().log("Create Application\n");
    Application::_pcSingleton = new Application(mConfig);

    // set up Unit system default
    const ParameterGrp::handle hGrp = GetApplication().GetParameterGroupByPath
       ("User parameter:BaseApp/Preferences/Units");
    Base::UnitsApi::setSchema(hGrp->GetInt("UserSchema", Base::UnitsApi::getDefSchemaNum()));
    Base::UnitsApi::setDecimals(hGrp->GetInt("Decimals", Base::UnitsApi::getDecimals()));
    Base::UnitsApi::setDenominator(hGrp->GetInt("FracInch", Base::UnitsApi::getDenominator()));

#if defined (_DEBUG)
    Base::Console().log("Application is built with debug information\n");
#endif

    // starting the init script
    Base::Console().log("Run App init script\n");
    try {
        Base::Interpreter().runString(Base::ScriptFactory().ProduceScript("CMakeVariables"));
        // Keep a stable source filename for the embedded Python bootstrap.
        Base::Interpreter().runStringWithKey(
            "exec(compile(embedded_source, 'src/App/FreeCADInit.py', 'exec'), globals())\n"
            "embedded_source = ''\n",
            "embedded_source",
            Base::ScriptFactory().ProduceScript("FreeCADInit")
        );
    }
    catch (const Base::Exception& e) {
        e.reportException();
    }

    // seed randomizer
    srand(time(nullptr));
}

std::list<std::string> Application::getCmdLineFiles()
{
    std::list<std::string> files;

    // cycling through all the open files
    unsigned short count = 0;
    count = atoi(mConfig["OpenFileCount"].c_str());
    std::string File;

    for (unsigned short i=0; i<count; i++) {
        // getting file name
        std::ostringstream temp;
        temp << "OpenFile" << i;
        files.emplace_back(mConfig[temp.str()]);
    }

    return files;
}

std::list<std::string> Application::processFiles(const std::list<std::string>& files)
{
    std::list<std::string> processed;
    Base::Console().log("Init: Processing command line files\n");
    for (const auto & it : files) {
        Base::FileInfo file(it);
        // Can we safely remove the isSymlink check and directly query the canonical
        // path for every string? The reason for avoiding it currently is that
        // getCannonicalPath will log an error if the file doesn't exist
        if (file.isSymlink()) {
            if (auto cannonicalPath = file.getCannonicalPath()) {
                file = Base::FileInfo(*cannonicalPath);
            } else {
                Base::Console().error("Failed to process symlink file: {}\n", file.filePath());
            }
        }

        Base::Console().log("Init:     Processing file: {}\n",file.filePath());

        try {
            if (file.hasExtension("fcstd") || file.hasExtension("fcbak")
                || file.hasExtension("std")) {
                // try to open
                Application::_pcSingleton->openDocument(file.filePath().c_str());
                processed.push_back(it);
            }
            else if (file.hasExtension("fcscript") || file.hasExtension("fcmacro")) {
                Base::Interpreter().runFile(file.filePath().c_str(), true);
                processed.push_back(it);
            }
            else if (file.hasExtension("py")) {
                Base::Interpreter().addPythonPath(file.dirPath().c_str());
                const std::string moduleName = file.fileNamePure();
                if (moduleName.find('.') != std::string::npos) {
                    Base::Interpreter().runFile(file.filePath().c_str(), true);
                }
                else if (!tryLoadPythonStartupModule(moduleName, file.filePath())) {
                    Base::Interpreter().runFile(file.filePath().c_str(), true);
                }
                processed.push_back(it);
            }
            else {
                std::vector<std::string> mods = GetApplication().getImportModules(file.extension());
                if (!mods.empty()) {
                    std::string escapedstr = Base::Tools::escapedUnicodeFromUtf8(file.filePath().c_str());
                    escapedstr = Base::Tools::escapeEncodeFilename(escapedstr);

                    Base::Interpreter().loadModule(mods.front().c_str());
                    Base::Interpreter().runStringArg("import %s",mods.front().c_str());
                    Base::Interpreter().runStringArg("%s.open(u\"%s\")",mods.front().c_str(),
                            escapedstr.c_str());
                    processed.push_back(it);
                    Base::Console().log("Command line open: {}.open(u\"{}\")\n",mods.front(),escapedstr);
                }
                else if (file.exists()) {
                    Base::Console().warning("File format not supported: {} \n", file.filePath());
                }
            }
        }
        catch (const Base::SystemExitException&) {
            throw; // re-throw to main() function
        }
        catch (const Base::Exception& e) {
            e.reportException();
            Base::Console().error("Exception while processing file: {} [{}]\n", file.filePath(), e.what());
            if (mConfig["RunMode"] != "Gui") {
                throw;
            }
        }
        catch (...) {
            Base::Console().error("Unknown exception while processing file: {} \n", file.filePath());
            if (mConfig["RunMode"] != "Gui") {
                throw;
            }
        }
    }

    return processed; // successfully processed files
}

void Application::processCmdLineFiles()
{
    const std::list<std::string> files = getCmdLineFiles();
    const std::list<std::string> processed = processFiles(files);

    if (files.empty()) {
        if (mConfig["RunMode"] == "Exit")
            mConfig["RunMode"] = "Cmd";
    }
    else if (processed.empty() && files.size() == 1 && mConfig["RunMode"] == "Cmd") {
        // In case we are in console mode and the argument is not a file but Python code
        // then execute it. This is to behave like the standard Python executable.
        const Base::FileInfo file(files.front());
        if (!file.exists()) {
            Base::Interpreter().runString(files.front().c_str());
            mConfig["RunMode"] = "Exit";
        }
    }

    const std::map<std::string, std::string>& cfg = Application::Config();
    const auto it = cfg.find("SaveFile");
    if (it != cfg.end()) {
        std::string output = it->second;
        output = Base::Tools::escapeEncodeFilename(output);

        const Base::FileInfo fi(output);
        try {
            const std::vector<std::string> mods = GetApplication().getExportModules(fi.extension());
            if (!mods.empty()) {
                Base::Interpreter().loadModule(mods.front().c_str());
                Base::Interpreter().runStringArg("import %s",mods.front().c_str());
                Base::Interpreter().runStringArg("%s.export(App.ActiveDocument.Objects, '%s')"
                    ,mods.front().c_str(),output.c_str());
            }
            else {
                Base::Console().warning("File format not supported: {} \n", output);
            }
        }
        catch (const Base::Exception& e) {
            Base::Console().error("Exception while saving to file: {} [{}]\n", output, e.what());
        }
        catch (...) {
            Base::Console().error("Unknown exception while saving to file: {} \n", output);
        }
    }
}

void Application::runApplication()
{
    // The diff API reads isolated snapshots, without opening the inputs in the UI.
    if (mConfig["ScriptFileName"] != "FreeCADDiff") {
        processCmdLineFiles();
    }

    if (mConfig["RunMode"] == "Cmd") {
        // Run the commandline interface
        Base::Interpreter().runCommandLine("FreeCAD Console mode");
    }
    else if (mConfig["RunMode"] == "Internal") {
        // run internal script
        Base::Console().log("Running internal script:\n");
        Base::Interpreter().runString(Base::ScriptFactory().ProduceScript(mConfig["ScriptFileName"].c_str()));
    }
    else if (mConfig["RunMode"] == "Exit") {
        // getting out
        Base::Console().log("Exiting on purpose\n");
    }
    else {
        Base::Console().log("Unknown Run mode ({}) in main()?!?\n\n", mConfig["RunMode"]);
    }
}

void Application::closeDocumentsForShutdown()
{
    bool closed;
    try {
        closed = GetApplication().closeAllDocuments();
    }
    catch (const std::exception& error) {
        throw Base::RuntimeError(std::string("FreeCAD document shutdown failed: ") + error.what());
    }
    catch (...) {
        throw Base::RuntimeError("FreeCAD document shutdown failed");
    }
    if (!closed) {
        throw Base::RuntimeError("FreeCAD could not close its documents during shutdown");
    }
}

void Application::logStatus()
{
    const std::string time_str = boost::posix_time::to_simple_string(
        boost::posix_time::second_clock::local_time());
    Base::Console().log("Time = {}\n", time_str);

    for (const auto & It : mConfig) {
        Base::Console().log("{} = {}\n", It.first, It.second);
    }
}

void Application::LoadParameters()
{
    // Init parameter sets ===========================================================
    //
    if (mConfig.find("UserParameter") == mConfig.end())
        mConfig["UserParameter"]   = mConfig["UserConfigPath"] + "user.cfg";
    if (mConfig.find("SystemParameter") == mConfig.end())
        mConfig["SystemParameter"] = mConfig["UserConfigPath"] + "system.cfg";

    // create standard parameter sets
    _pcSysParamMngr = ParameterManager::Create();
    _pcSysParamMngr->SetSerializer(new ParameterSerializer(mConfig["SystemParameter"]));

    _pcUserParamMngr = ParameterManager::Create();
    _pcUserParamMngr->SetSerializer(new ParameterSerializer(mConfig["UserParameter"]));

    try {
        if (_pcSysParamMngr->LoadOrCreateDocument() && mConfig["Verbose"] != "Strict") {
            // Configuration file optional when using as Python module
            if (!Py_IsInitialized()) {
                Base::Console().warning("   Parameter does not exist, writing initial one\n");
                Base::Console().message("   This warning normally means that FreeCAD is running for the first time\n"
                                  "   or the configuration was deleted or moved. FreeCAD is generating the standard\n"
                                  "   configuration.\n");
            }
        }
    }
    catch (const Base::Exception& e) {
        // try to proceed with an empty XML document
        Base::Console().error("{} in file {}.\n"
                              "Continue with an empty configuration.\n",
                              e.what(), mConfig["SystemParameter"]);
        _pcSysParamMngr->CreateDocument();
    }

    try {
        if (_pcUserParamMngr->LoadOrCreateDocument() && mConfig["Verbose"] != "Strict") {
            // The user parameter file doesn't exist. When an alternative parameter file is offered
            // this will be used.
            const char* userParamPath = getUserParameterTemplatePath();
            if (userParamPath) {
                _pcUserParamMngr->LoadDocument(userParamPath);
            }

            // Configuration file optional when using as Python module
            if (!Py_IsInitialized()) {
                Base::Console().warning("   User settings do not exist, writing initial one\n");
                Base::Console().message("   This warning normally means that FreeCAD is running for the first time\n"
                                  "   or your configuration was deleted or moved. The system defaults\n"
                                  "   will be automatically generated for you.\n");
            }
        }
    }
    catch (const Base::Exception& e) {
        // try to proceed with an empty XML document
        Base::Console().error("{} in file {}.\n"
                              "Continue with an empty configuration.\n",
                              e.what(), mConfig["UserParameter"]);
        _pcUserParamMngr->CreateDocument();
    }
}

const char* Application::getUserParameterTemplatePath()
{
    const auto it = mConfig.find("UserParameterTemplate");
    if (it != mConfig.end()) {
        QString path = QString::fromUtf8(it->second.c_str());
        if (QDir(path).isRelative()) {
            const QString home = QString::fromUtf8(mConfig["AppHomePath"].c_str());
            path = QFileInfo(QDir(home), path).absoluteFilePath();
        }
        const QFileInfo fi(path);
        if (fi.exists()) {
            const char* templatePath = path.toUtf8().constData();
            return templatePath;
        }
    }
    return nullptr;
}

#if defined(_MSC_VER) && BOOST_VERSION < 108200
    // fix weird error while linking boost (all versions of VC)
    // VS2010: https://forum.freecad.org/viewtopic.php?f=4&t=1886&p=12553&hilit=boost%3A%3Afilesystem%3A%3Aget#p12553
    namespace boost { namespace program_options { std::string arg="arg"; } }
    namespace boost { namespace program_options {
    const unsigned options_description::m_default_line_length = 80;
    } }
#endif

// A helper function to simplify the main part.
template<class T>
std::ostream& operator<<(std::ostream& os, const std::vector<T>& v)
{
    copy(v.begin(), v.end(), std::ostream_iterator<T>(std::cout, " "));
    return os;
}

namespace {

/*!
 * \brief getUserHome
 * Returns the user's home directory.
 */
QString getUserHome()
{
    QString path;
#if defined(FC_OS_LINUX) || defined(FC_OS_CYGWIN) || defined(FC_OS_BSD) || defined(FC_OS_MACOSX)
    // Default paths for the user specific stuff
    struct passwd pwd;
    struct passwd *result;
    const std::size_t buflen = 16384;
    std::vector<char> buffer(buflen);
    const int error = getpwuid_r(getuid(), &pwd, buffer.data(), buffer.size(), &result);
    Q_UNUSED(error)
    if (!result)
        throw Base::RuntimeError("Getting HOME path from system failed!");
    path = QString::fromUtf8(result->pw_dir);
#else
    path = QStandardPaths::writableLocation(QStandardPaths::HomeLocation);
#endif

    return path;
}

/*!
 * \brief getOldGenericDataLocation
 * Returns a directory location where persistent data shared across applications can be stored.
 * This method returns the old non-XDG-compliant root path where to store config files and application data.
 */
#if defined(FC_OS_WIN32)
QString getOldGenericDataLocation(QString home)
{
#if defined(FC_OS_WIN32)
    WCHAR szPath[MAX_PATH];
    std::wstring_convert<std::codecvt_utf8_utf16<wchar_t>> converter;
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_APPDATA, NULL, 0, szPath))) {
        return QString::fromStdString(converter.to_bytes(szPath));
    }
#elif defined(FC_OS_MACOSX)
    QFileInfo fi(home, QStringLiteral("Library/Preferences"));
    home = fi.absoluteFilePath();
#endif

    return home;
}
#endif

/*!
 * \brief getSubDirectories
 * To a given path it adds the sub-directories where to store application specific files.
 */
void getSubDirectories(std::map<std::string,std::string>& mConfig, std::vector<std::string>& appData)
{
    // If 'AppDataSkipVendor' is defined, the value of 'ExeVendor' must not be part of
    // the path.
    if (mConfig.find("AppDataSkipVendor") == mConfig.end()) {
        appData.push_back(mConfig["ExeVendor"]);
    }
    appData.push_back(mConfig["ExeName"]);
}

/*!
 * \brief getOldDataLocation
 * To a given path it adds the sub-directories where to store application specific files.
 * On Linux or BSD a hidden directory (i.e. starting with a dot) is added.
 */
void getOldDataLocation(std::map<std::string,std::string>& mConfig, std::vector<std::string>& appData)
{
    // Actually the name of the directory where the parameters are stored should be the name of
    // the application due to branding reasons.
#if defined(FC_OS_LINUX) || defined(FC_OS_CYGWIN) || defined(FC_OS_BSD)
    // If 'AppDataSkipVendor' is defined, the value of 'ExeVendor' must not be part of
    // the path.
    if (mConfig.find("AppDataSkipVendor") == mConfig.end()) {
        appData.push_back(std::string(".") + mConfig["ExeVendor"]);
        appData.push_back(mConfig["ExeName"]);
    } else {
        appData.push_back(std::string(".") + mConfig["ExeName"]);
    }

#elif defined(FC_OS_MACOSX) || defined(FC_OS_WIN32)
    getSubDirectories(mConfig, appData);
#endif
}

/*!
 * \brief findUserHomePath
 * If the passed path name is not empty it will be returned, otherwise
 * the user home path of the system will be returned.
 */
QString findUserHomePath(const QString& userHome)
{
    return userHome.isEmpty() ? getUserHome() : userHome;
}

/*!
 * \brief findPath
 * Returns the path where to store application files to.
 * If \a customHome is not empty it will be used, otherwise a path starting from \a stdHome will be used.
 */
std::filesystem::path findPath(const QString& stdHome, const QString& customHome,
                                 const std::vector<std::string>& paths, bool create)
{
    QString dataPath = customHome;
    if (dataPath.isEmpty()) {
        dataPath = stdHome;
    }

    std::filesystem::path appData(Base::FileInfo::stringToPath(dataPath.toStdString()));

    // If a custom user home path is given then don't modify it
    if (customHome.isEmpty()) {
        for (const auto& it : paths)
            appData = appData / it;
    }

    // In order to write to our data path, we must create some directories, first.
    if (create && !std::filesystem::exists(appData) && !Py_IsInitialized()) {
        try {
            std::filesystem::create_directories(appData);
        } catch (const std::filesystem::filesystem_error& e) {
            throw Base::FileSystemError("Could not create directories. Failed with: " + e.code().message());
        }
    }

    return appData;
}

/*!
 * \brief getCustomPaths
 * Returns a tuple of path names where to store config, data and temp. files.
 * The method therefore reads the environment variables:
 * \list
 * \li FREECAD_USER_HOME
 * \li FREECAD_USER_DATA
 * \li FREECAD_USER_TEMP
 * \endlist
 */
std::tuple<QString, QString, QString> getCustomPaths()
{
    const QProcessEnvironment env(QProcessEnvironment::systemEnvironment());
    QString userHome = env.value(QStringLiteral("FREECAD_USER_HOME"));
    QString userData = env.value(QStringLiteral("FREECAD_USER_DATA"));
    QString userTemp = env.value(QStringLiteral("FREECAD_USER_TEMP"));

    auto toNativePath = [](QString& path) {
        if (!path.isEmpty()) {
            const QDir dir(path);
            if (dir.exists())
                path = QDir::toNativeSeparators(dir.canonicalPath());
            else
                path.clear();
        }
    };

    // verify env. variables
    toNativePath(userHome);
    toNativePath(userData);
    toNativePath(userTemp);

    // if FREECAD_USER_HOME is set but not FREECAD_USER_DATA
    if (!userHome.isEmpty() && userData.isEmpty()) {
        userData = userHome;
    }

    // if FREECAD_USER_HOME is set but not FREECAD_USER_TEMP
    if (!userHome.isEmpty() && userTemp.isEmpty()) {
        const QDir dir(userHome);
        dir.mkdir(QStringLiteral("temp"));
        const QFileInfo fi(dir, QStringLiteral("temp"));
        userTemp = fi.absoluteFilePath();
    }

    return {userHome, userData, userTemp};
}

/*!
 * \brief getStandardPaths
 * Returns a tuple of XDG-compliant standard paths names where to store config, data and cached files.
 * The method therefore reads the environment variables:
 * \list
 * \li XDG_CONFIG_HOME
 * \li XDG_DATA_HOME
 * \li XDG_CACHE_HOME
 * \endlist
 */
std::tuple<QString, QString, QString, QString> getStandardPaths()
{
    QString configHome = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation);
    QString dataHome = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    QString cacheHome = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation);
    QString tempPath = QStandardPaths::writableLocation(QStandardPaths::TempLocation);

    // Keep the old behaviour
#if defined(FC_OS_WIN32)
    configHome = getOldGenericDataLocation(QString());
    dataHome = configHome;

    // On systems with non-7-bit-ASCII application data directories
    // GetTempPathW will return a path in DOS format. This path will be
    // accepted by boost's file_lock class.
    // Since boost 1.76 there is now a version that accepts a wide string.
#if (BOOST_VERSION < 107600)
    tempPath = QString::fromStdString(Base::FileInfo::getTempPath());
    cacheHome = tempPath;
#endif
#endif

    return std::make_tuple(configHome, dataHome, cacheHome, tempPath);
}
}

void Application::ExtractUserPath()
{
    bool keepDeprecatedPaths = mConfig.contains("KeepDeprecatedPaths");

    // std paths
    mConfig["BinPath"] = mConfig["AppHomePath"] + "bin" + PATHSEP;
    mConfig["DocPath"] = mConfig["AppHomePath"] + "doc" + PATHSEP;

    // this is to support a portable version of FreeCAD
    auto paths = getCustomPaths();
    QString customHome = std::get<0>(paths);
    QString customData = std::get<1>(paths);
    QString customTemp = std::get<2>(paths);

    // get the system standard paths
    auto stdPaths = getStandardPaths();
    QString configHome = std::get<0>(stdPaths);
    QString dataHome = std::get<1>(stdPaths);
    QString cacheHome = std::get<2>(stdPaths);
    QString tempPath = std::get<3>(stdPaths);

    // User home path
    //
    QString homePath = findUserHomePath(customHome);
    mConfig["UserHomePath"] = homePath.toUtf8().data();

    // the old path name to save config and data files
    std::vector<std::string> subdirs;
    if (keepDeprecatedPaths) {
        configHome = homePath;
        dataHome = homePath;
        cacheHome = homePath;
        getOldDataLocation(mConfig, subdirs);
    }
    else {
        getSubDirectories(mConfig, subdirs);
    }

    // User data path
    //
    std::filesystem::path data = findPath(dataHome, customData, subdirs, true);
    mConfig["UserAppData"] = Base::FileInfo::pathToString(data) + PATHSEP;


    // User config path
    //
    std::filesystem::path config = findPath(configHome, customHome, subdirs, true);
    mConfig["UserConfigPath"] = Base::FileInfo::pathToString(config) + PATHSEP;


    // User cache path
    //
    std::vector<std::string> cachedirs = subdirs;
    cachedirs.emplace_back("Cache");
    std::filesystem::path cache = findPath(cacheHome, customTemp, cachedirs, true);
    mConfig["UserCachePath"] = Base::FileInfo::pathToString(cache) + PATHSEP;


    // Set application tmp. directory
    //
    std::vector<std::string> empty;
    std::filesystem::path tmp = findPath(tempPath, customTemp, empty, true);
    mConfig["AppTempPath"] = Base::FileInfo::pathToString(tmp) + PATHSEP;


    // Set the default macro directory
    //
    std::vector<std::string> macrodirs = std::move(subdirs);  // Last use in this method, just move
    macrodirs.emplace_back("Macro");
    std::filesystem::path macro = findPath(dataHome, customData, macrodirs, true);
    mConfig["UserMacroPath"] = Base::FileInfo::pathToString(macro) + PATHSEP;
}

// TODO: Consider using this for all UNIX-like OSes
#if defined(__OpenBSD__)
#include <cstdio>
#include <cstdlib>
#include <sys/param.h>
#include <QCoreApplication>

std::string Application::FindHomePath(const char* sCall)
{
    // We have three ways to start this application either use one of the two executables or
    // import the FreeCAD.so module from a running Python session. In the latter case the
    // Python interpreter is already initialized.
    std::string absPath;
    std::string homePath;
    if (Py_IsInitialized()) {
        // Note: realpath is known to cause a buffer overflow because it
        // expands the given path to an absolute path of unknown length.
        // Even setting PATH_MAX does not necessarily solve the problem
        // for sure but the risk of overflow is rather small.
        char resolved[PATH_MAX];
        char* path = realpath(sCall, resolved);
        if (path)
            absPath = path;
    }
    else {
        int argc = 1;
        QCoreApplication app(argc, (char**)(&sCall));
        absPath = QCoreApplication::applicationFilePath().toStdString();
    }

    // should be an absolute path now
    std::string::size_type pos = absPath.find_last_of("/");
    homePath.assign(absPath,0,pos);
    pos = homePath.find_last_of("/");
    homePath.assign(homePath,0,pos+1);

    return homePath;
}

#elif defined (FC_OS_LINUX) || defined(FC_OS_CYGWIN) || defined(FC_OS_BSD)
#include <cstdio>
#include <cstdlib>
#include <sys/param.h>

std::string Application::FindHomePath(const char* sCall)
{
    // We have three ways to start this application either use one of the two executables or
    // import the FreeCAD.so module from a running Python session. In the latter case the
    // Python interpreter is already initialized.
    std::string absPath;
    std::string homePath;
    if (Py_IsInitialized()) {
        // Note: realpath is known to cause a buffer overflow because it
        // expands the given path to an absolute path of unknown length.
        // Even setting PATH_MAX does not necessarily solve the problem
        // for sure but the risk of overflow is rather small.
        char resolved[PATH_MAX];
        char* path = realpath(sCall, resolved);
        if (path)
            absPath = path;
    }
    else {
        // Find the path of the executable. Theoretically, there could occur a
        // race condition when using readlink, but we only use this method to
        // get the absolute path of the executable to compute the actual home
        // path. In the worst case we simply get q wrong path and FreeCAD is not
        // able to load its modules.
        char resolved[PATH_MAX];
#if defined(FC_OS_BSD)
        int mib[4];
        mib[0] = CTL_KERN;
        mib[1] = KERN_PROC;
        mib[2] = KERN_PROC_PATHNAME;
        mib[3] = -1;
        size_t cb = sizeof(resolved);
        sysctl(mib, 4, resolved, &cb, NULL, 0);
        int nchars = strlen(resolved);
#else
        int nchars = readlink("/proc/self/exe", resolved, PATH_MAX);
#endif
        if (nchars < 0 || nchars >= PATH_MAX)
            throw Base::FileSystemError("Cannot determine the absolute path of the executable");
        resolved[nchars] = '\0'; // enforce null termination
        absPath = resolved;
    }

    // should be an absolute path now
    std::string::size_type pos = absPath.find_last_of('/');
    homePath.assign(absPath,0,pos);
    pos = homePath.find_last_of('/');
    homePath.assign(homePath,0,pos+1);

    return homePath;
}

#elif defined(FC_OS_MACOSX)
#include <mach-o/dyld.h>
#include <string>
#include <cstdlib>
#include <sys/param.h>

std::string Application::FindHomePath(const char* sCall)
{
    // If Python is initialized at this point, then we're being run from
    // MainPy.cpp, which hopefully rewrote argv[0] to point at the
    // FreeCAD shared library.
    if (!Py_IsInitialized()) {
        uint32_t sz = 0;

        // function only returns "sz" if first arg is to small to hold value
        _NSGetExecutablePath(nullptr, &sz);

        if (const auto buf = new char[++sz]; _NSGetExecutablePath(buf, &sz) == 0) {
            char resolved[PATH_MAX];
            const char* path = realpath(buf, resolved);
            delete [] buf;

            if (path) {
                const std::string Call(resolved);
                std::string TempHomePath;
                std::string::size_type pos = Call.find_last_of(PATHSEP);
                TempHomePath.assign(Call,0,pos);
                pos = TempHomePath.find_last_of(PATHSEP);
                TempHomePath.assign(TempHomePath,0,pos+1);
                return TempHomePath;
            }
        } else {
            delete [] buf;
        }
    }

    return sCall;
}

#elif defined (FC_OS_WIN32)
std::string Application::FindHomePath(const char* sCall)
{
    // We have several ways to start this application:
    // * use one of the two executables
    // * import the FreeCAD.pyd module from a running Python session. In this case the
    //   Python interpreter is already initialized.
    // * use a custom dll that links FreeCAD core dlls and that is loaded by its host application
    //   In this case the calling name should be set to FreeCADBase.dll or FreeCADApp.dll in order
    //   to locate the correct home directory
    wchar_t szFileName [MAX_PATH];
    QString dll(QString::fromUtf8(sCall));
    if (Py_IsInitialized() || dll.endsWith(QLatin1String(".dll"))) {
        GetModuleFileNameW(GetModuleHandleA(sCall),szFileName, MAX_PATH-1);
    }
    else {
        GetModuleFileNameW(0, szFileName, MAX_PATH-1);
    }

    std::wstring Call(szFileName), homePath;
    std::wstring::size_type pos = Call.find_last_of(PATHSEP);
    homePath.assign(Call,0,pos);
    pos = homePath.find_last_of(PATHSEP);
    homePath.assign(homePath,0,pos+1);

    // fixes #0001638 to avoid to load DLLs from Windows' system directories before FreeCAD's bin folder
    std::wstring binPath = homePath;
    binPath += L"bin";
    SetDllDirectoryW(binPath.c_str());

    // https://stackoverflow.com/questions/5625884/conversion-of-stdwstring-to-qstring-throws-linker-error
#ifdef _MSC_VER
    QString str = QString::fromUtf16(reinterpret_cast<const ushort *>(homePath.c_str()));
#else
    QString str = QString::fromStdWString(homePath);
#endif
    // convert to utf-8
    return str.toUtf8().data();
}

#else
# error "std::string Application::FindHomePath(const char*) not implemented"
#endif
