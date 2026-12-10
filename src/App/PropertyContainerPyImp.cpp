// SPDX-License-Identifier: LGPL-2.1-or-later

/***************************************************************************
 *   Copyright (c) 2007 Jürgen Riegel <juergen.riegel@web.de>              *
 *                                                                         *
 *   This file is part of the FreeCAD CAx development system.              *
 *                                                                         *
 *   This library is free software; you can redistribute it and/or         *
 *   modify it under the terms of the GNU Library General Public           *
 *   License as published by the Free Software Foundation; either          *
 *   version 2 of the License, or (at your option) any later version.      *
 *                                                                         *
 *   This library  is distributed in the hope that it will be useful,      *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU Library General Public License for more details.                  *
 *                                                                         *
 *   You should have received a copy of the GNU Library General Public     *
 *   License along with this library; see the file COPYING.LIB. If not,    *
 *   write to the Free Software Foundation, Inc., 59 Temple Place,         *
 *   Suite 330, Boston, MA  02111-1307, USA                                *
 *                                                                         *
 ***************************************************************************/

#include <cstdint>
#include <limits>
#include <memory>
#include <sstream>

#include "PropertyContainer.h"
#include "Property.h"
#include "Document.h"
#include "DocumentObject.h"
#include "MutationClassification.h"
#include <Base/PyWrapParseTupleAndKeywords.h>

#include <boost/iostreams/device/array.hpp>
#include <boost/iostreams/stream.hpp>

#include "PropertyUnits.h"

// inclusion of the generated files (generated out of PropertyContainerPy.xml)
#include "PropertyContainerPy.h"
#include "PropertyContainerPy.cpp"

FC_LOG_LEVEL_INIT("Property", true, 2)

using namespace App;

namespace
{
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
using BufferAcquire = int (*)(PyObject*, Py_buffer*, int);
thread_local BufferAcquire bufferAcquireForTest = nullptr;
#endif

class ScopedPythonBuffer final
{
public:
    int acquire(PyObject* object, int flags)
    {
        int result;
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
        if (bufferAcquireForTest) {
            result = bufferAcquireForTest(object, &view, flags);
        }
        else
#endif
        {
            result = PyObject_GetBuffer(object, &view, flags);
        }
        acquired = result == 0;
        return result;
    }
    ~ScopedPythonBuffer()
    {
        if (acquired) {
            PyObject* errorType = nullptr;
            PyObject* errorValue = nullptr;
            PyObject* errorTraceback = nullptr;
            const bool hadError = PyErr_Occurred() != nullptr;
            if (hadError) {
                PyErr_Fetch(&errorType, &errorValue, &errorTraceback);
            }
            PyBuffer_Release(&view);
            if (hadError) {
                PyErr_Restore(errorType, errorValue, errorTraceback);
            }
        }
    }
    Py_buffer view {};
private:
    bool acquired {false};
};

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
using ByteArrayFactory = PyObject* (*)(Py_ssize_t);
using BeforeByteArrayRead = void (*)(PyObject*, std::istream&);
thread_local ByteArrayFactory byteArrayFactoryForTest = nullptr;
thread_local BeforeByteArrayRead beforeByteArrayReadForTest = nullptr;
#endif
}  // namespace

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
namespace App::Internal
{
AppExport void setPropertyContentByteArrayFactoryForTest(PyObject* (*factory)(Py_ssize_t))
{
    byteArrayFactoryForTest = factory;
}
AppExport void setPropertyContentBufferAcquireForTest(int (*hook)(PyObject*, Py_buffer*, int))
{
    bufferAcquireForTest = hook;
}
AppExport void setPropertyContentBeforeReadForTest(void (*hook)(PyObject*, std::istream&))
{
    beforeByteArrayReadForTest = hook;
}
}  // namespace App::Internal
#endif

// returns a string which represent the object e.g. when printed in python
std::string PropertyContainerPy::representation() const
{
    return {"<property container>"};
}

PyObject* PropertyContainerPy::getPropertyByName(PyObject* args)
{
    char* pstr {};
    int checkOwner = 0;
    if (!PyArg_ParseTuple(args, "s|i", &pstr, &checkOwner)) {
        return nullptr;
    }

    if (checkOwner < 0 || checkOwner > 2) {
        PyErr_SetString(PyExc_ValueError, "'checkOwner' expected in the range [0, 2]");
        return nullptr;
    }

    App::Property* prop = getPropertyContainerPtr()->getPropertyByName(pstr);
    if (!prop) {
        PyErr_Format(Base::PyExc_FC_PropertyError, "Property container has no property '%s'", pstr);
        return nullptr;
    }

    if (!checkOwner || (checkOwner == 1 && prop->getContainer() == getPropertyContainerPtr())) {
        return prop->getPyObject();
    }

    Py::TupleN res(Py::asObject(prop->getContainer()->getPyObject()),
                   Py::asObject(prop->getPyObject()));

    return Py::new_reference_to(res);
}

PyObject* PropertyContainerPy::getPropertyTouchList(PyObject* args)
{
    char* pstr {};
    if (!PyArg_ParseTuple(args, "s", &pstr)) {
        return nullptr;
    }

    App::Property* prop = getPropertyContainerPtr()->getPropertyByName(pstr);
    if (prop && prop->isDerivedFrom<PropertyLists>()) {
        const auto& touched = static_cast<PropertyLists*>(prop)->getTouchList();
        Py::Tuple ret(touched.size());
        int i = 0;
        for (int idx : touched) {
            ret.setItem(i++, Py::Long(idx));
        }
        return Py::new_reference_to(ret);
    }
    if (!prop) {
        PyErr_Format(PyExc_AttributeError, "Property container has no property '%s'", pstr);
        return nullptr;
    }

    PyErr_Format(PyExc_AttributeError, "Property '%s' is not of list type", pstr);
    return nullptr;
}

PyObject* PropertyContainerPy::getTypeOfProperty(PyObject* args)
{
    Py::List ret;
    char* pstr {};
    if (!PyArg_ParseTuple(args, "s", &pstr)) {
        return nullptr;
    }

    Property* prop = getPropertyContainerPtr()->getPropertyByName(pstr);
    if (!prop) {
        PyErr_Format(PyExc_AttributeError, "Property container has no property '%s'", pstr);
        return nullptr;
    }

    short Type = prop->getType();
    if (Type & Prop_ReadOnly) {
        ret.append(Py::String("ReadOnly"));
    }
    if (Type & Prop_Transient) {
        ret.append(Py::String("Transient"));
    }
    if (Type & Prop_Hidden) {
        ret.append(Py::String("Hidden"));
    }
    if (Type & Prop_Output) {
        ret.append(Py::String("Output"));
    }
    if (Type & Prop_Input) {
        ret.append(Py::String("Input"));
    }
    if (Type & Prop_NoRecompute) {
        ret.append(Py::String("NoRecompute"));
    }
    if (Type & Prop_NoPersist) {
        ret.append(Py::String("NoPersist"));
    }

    return Py::new_reference_to(ret);
}

PyObject* PropertyContainerPy::getTypeIdOfProperty(PyObject* args)
{
    char* pstr {};
    if (!PyArg_ParseTuple(args, "s", &pstr)) {
        return nullptr;
    }

    Property* prop = getPropertyContainerPtr()->getPropertyByName(pstr);
    if (!prop) {
        PyErr_Format(PyExc_AttributeError, "Property container has no property '%s'", pstr);
        return nullptr;
    }

    Py::String str = Base::toPyString(prop->getTypeId().getName());
    return Py::new_reference_to(str);
}

PyObject* PropertyContainerPy::setEditorMode(PyObject* args)
{
    char* name {};
    PyObject* value {};
    if (!PyArg_ParseTuple(args, "sO", &name, &value)) {
        PyErr_Clear();
        PyErr_SetString(PyExc_TypeError,
                        "First argument must be str, second can be int, list or tuple");
        return nullptr;
    }

    // "sh" used to convert the mode inside PyArg_ParseTuple, so __index__ ran
    // before any close guard and could destroy this container. Parse the value
    // only after the owning document is pinned. List elements are real strings:
    // Py::String does not call __str__.
    Document::PropertyMutationFrameGuard frameGuard(
        getPropertyContainerPtr()->propertyMutationGuardDocument()
    );

    short type = 0;
    PyObject* packed = PyTuple_Pack(1, value);
    if (!packed) {
        return nullptr;
    }
    std::unique_ptr<PyObject, decltype(&Py_DecRef)> packedOwner(packed, &Py_DecRef);
    const bool applyShort = PyArg_ParseTuple(packedOwner.get(), "h", &type) != 0;
    if (!applyShort) {
        // Overflow and type mismatches used to be cleared and retried as a
        // sequence. Keep that, including a conversion hook that raises.
        PyErr_Clear();
    }
    packedOwner.reset();

    if (applyShort) {
        App::Property* prop = getPropertyContainerPtr()->getPropertyByName(name);
        if (!prop) {
            PyErr_Format(PyExc_AttributeError, "Property container has no property '%s'", name);
            return nullptr;
        }

        std::bitset<32> status(prop->getStatus());
        status.set(Property::ReadOnly, (type & 1) > 0);
        status.set(Property::Hidden, (type & 2) > 0);
        prop->setStatusValue(status.to_ulong());

        Py_Return;
    }

    if (PyTuple_Check(value) || PyList_Check(value)) {
        Py::Sequence seq(value);
        App::Property* prop = getPropertyContainerPtr()->getPropertyByName(name);
        if (!prop) {
            PyErr_Format(PyExc_AttributeError, "Property container has no property '%s'", name);
            return nullptr;
        }

        // reset all bits first
        std::bitset<32> status(prop->getStatus());
        status.reset(Property::ReadOnly);
        status.reset(Property::Hidden);
        for (Py::Sequence::iterator it = seq.begin(); it != seq.end(); ++it) {
            std::string str = static_cast<std::string>(Py::String(*it));
            if (str == "ReadOnly") {
                status.set(Property::ReadOnly);
            }
            else if (str == "Hidden") {
                status.set(Property::Hidden);
            }
        }
        prop->setStatusValue(status.to_ulong());

        Py_Return;
    }

    PyErr_SetString(PyExc_TypeError,
                    "First argument must be str, second can be int, list or tuple");
    return nullptr;
}

static const std::map<std::string, int>& getStatusMap()
{
    static std::map<std::string, int> statusMap;
    if (statusMap.empty()) {
        statusMap["Immutable"] = Property::Immutable;
        statusMap["ReadOnly"] = Property::ReadOnly;
        statusMap["Hidden"] = Property::Hidden;
        statusMap["Transient"] = Property::Transient;
        statusMap["MaterialEdit"] = Property::MaterialEdit;
        statusMap["NoMaterialListEdit"] = Property::NoMaterialListEdit;
        statusMap["Output"] = Property::Output;
        statusMap["Input"] = Property::Input;
        statusMap["LockDynamic"] = Property::LockDynamic;
        statusMap["NoModify"] = Property::NoModify;
        statusMap["PartialTrigger"] = Property::PartialTrigger;
        statusMap["NoRecompute"] = Property::NoRecompute;
        statusMap["CopyOnChange"] = Property::CopyOnChange;
        statusMap["UserEdit"] = Property::UserEdit;
    }
    return statusMap;
}

PyObject* PropertyContainerPy::setPropertyStatus(PyObject* args)
{
    char* name {};
    PyObject* pyValue {};
    if (!PyArg_ParseTuple(args, "sO", &name, &pyValue)) {
        return nullptr;
    }

    Document::PropertyMutationFrameGuard frameGuard(
        getPropertyContainerPtr()->propertyMutationGuardDocument()
    );
    App::Property* prop = getPropertyContainerPtr()->getPropertyByName(name);
    if (!prop) {
        PyErr_Format(PyExc_AttributeError, "Property container has no property '%s'", name);
        return nullptr;
    }

    auto linkProp = freecad_cast<App::PropertyLinkBase*>(prop);
    std::bitset<32> status(prop->getStatus());

    std::vector<Py::Object> items;
    if (PyList_Check(pyValue) || PyTuple_Check(pyValue)) {
        Py::Sequence seq(pyValue);
        for (const auto& it : seq) {
            items.emplace_back(it);
        }
    }
    else {
        items.emplace_back(pyValue);
    }

    for (const auto& item : items) {
        bool value = true;
        if (item.isString()) {
            const auto& statusMap = getStatusMap();
            auto v = static_cast<std::string>(Py::String(item));
            if (v.size() > 1 && v[0] == '-') {
                value = false;
                v = v.substr(1);
            }
            auto it = statusMap.find(v);
            if (it == statusMap.end()) {
                if (linkProp && v == "AllowPartial") {
                    linkProp->setAllowPartial(value);
                    continue;
                }

                auto lengthProp = freecad_cast<App::PropertyLength*>(prop);
                if (lengthProp && v == "AllowNegativeValues") {
                    lengthProp->enableNegative(value);
                    continue;
                }

                PyErr_Format(PyExc_ValueError, "Unknown property status '%s'", v.c_str());
                return nullptr;
            }

            status.set(it->second, value);
        }
        else if (item.isNumeric()) {
            int v = Py::Long(item);
            if (v < 0) {
                value = false;
                v = -v;
            }
            if (v == 0 || v > 31) {
                PyErr_Format(PyExc_ValueError, "Status value out of range '%d'", v);
                return nullptr;
            }
            status.set(v, value);
        }
        else {
            PyErr_SetString(PyExc_TypeError, "Expects status type to be Int or String");
            return nullptr;
        }
    }

    prop->setStatusValue(status.to_ulong());
    Py_Return;
}

PyObject* PropertyContainerPy::getPropertyStatus(PyObject* args)
{
    const char* name = "";
    if (!PyArg_ParseTuple(args, "|s", &name)) {
        return nullptr;
    }

    Py::List ret;
    const auto& statusMap = getStatusMap();
    if (!name[0]) {
        for (auto& v : statusMap) {
            ret.append(Py::String(v.first.c_str()));
        }
    }
    else {
        App::Property* prop = getPropertyContainerPtr()->getPropertyByName(name);
        if (!prop) {
            PyErr_Format(PyExc_AttributeError, "Property container has no property '%s'", name);
            return nullptr;
        }

        auto linkProp = freecad_cast<App::PropertyLinkBase*>(prop);
        if (linkProp && linkProp->testFlag(App::PropertyLinkBase::LinkAllowPartial)) {
            ret.append(Py::String("AllowPartial"));
        }

        std::bitset<32> bits(prop->getStatus());
        for (size_t i = 1; i < bits.size(); ++i) {
            if (!bits[i]) {
                continue;
            }
            bool found = false;
            for (auto& v : statusMap) {
                if (v.second == static_cast<int>(i)) {
                    ret.append(Py::String(v.first.c_str()));
                    found = true;
                    break;
                }
            }
            if (!found) {
                ret.append(Py::Long(static_cast<long>(i)));
            }
        }
    }
    return Py::new_reference_to(ret);
}

PyObject* PropertyContainerPy::getEditorMode(PyObject* args)
{
    char* name {};
    if (!PyArg_ParseTuple(args, "s", &name)) {
        return nullptr;
    }

    App::Property* prop = getPropertyContainerPtr()->getPropertyByName(name);
    if (!prop) {
        PyErr_Format(PyExc_AttributeError, "Property container has no property '%s'", name);
        return nullptr;
    }

    Py::List ret;
    if (prop) {
        short Type = prop->getType();
        if ((prop->testStatus(Property::ReadOnly)) || (Type & Prop_ReadOnly)) {
            ret.append(Py::String("ReadOnly"));
        }
        if ((prop->testStatus(Property::Hidden)) || (Type & Prop_Hidden)) {
            ret.append(Py::String("Hidden"));
        }
    }
    return Py::new_reference_to(ret);
}

PyObject* PropertyContainerPy::getGroupOfProperty(PyObject* args)
{
    char* pstr {};
    if (!PyArg_ParseTuple(args, "s", &pstr)) {
        return nullptr;
    }

    Property* prop = getPropertyContainerPtr()->getPropertyByName(pstr);
    if (!prop) {
        PyErr_Format(PyExc_AttributeError, "Property container has no property '%s'", pstr);
        return nullptr;
    }

    const char* Group = getPropertyContainerPtr()->getPropertyGroup(prop);
    return Py::new_reference_to(Py::String(Group ? Group : ""));
}

PyObject* PropertyContainerPy::setGroupOfProperty(PyObject* args)
{
    char* pstr {};
    char* group {};
    if (!PyArg_ParseTuple(args, "ss", &pstr, &group)) {
        return nullptr;
    }

    PY_TRY
    {
        Property* prop = getPropertyContainerPtr()->getDynamicPropertyByName(pstr);
        if (!prop) {
            PyErr_Format(PyExc_AttributeError,
                         "Property container has no dynamic property '%s'",
                         pstr);
            return nullptr;
        }
        prop->getContainer()->changeDynamicProperty(prop, group, nullptr);
        Py_Return;
    }
    PY_CATCH
}


PyObject* PropertyContainerPy::getDocumentationOfProperty(PyObject* args)
{
    char* pstr {};
    if (!PyArg_ParseTuple(args, "s", &pstr)) {
        return nullptr;
    }

    Property* prop = getPropertyContainerPtr()->getPropertyByName(pstr);
    if (!prop) {
        PyErr_Format(PyExc_AttributeError, "Property container has no property '%s'", pstr);
        return nullptr;
    }

    const char* docstr = getPropertyContainerPtr()->getPropertyDocumentation(prop);
    return Py::new_reference_to(Py::String(docstr ? docstr : ""));
}

PyObject* PropertyContainerPy::setDocumentationOfProperty(PyObject* args)
{
    char* pstr {};
    char* doc {};
    if (!PyArg_ParseTuple(args, "ss", &pstr, &doc)) {
        return nullptr;
    }

    PY_TRY
    {
        Property* prop = getPropertyContainerPtr()->getDynamicPropertyByName(pstr);
        if (!prop) {
            PyErr_Format(PyExc_AttributeError,
                         "Property container has no dynamic property '%s'",
                         pstr);
            return nullptr;
        }
        prop->getContainer()->changeDynamicProperty(prop, nullptr, doc);
        Py_Return;
    }
    PY_CATCH
}

PyObject* PropertyContainerPy::getEnumerationsOfProperty(PyObject* args)
{
    char* pstr {};
    if (!PyArg_ParseTuple(args, "s", &pstr)) {
        return nullptr;
    }

    Property* prop = getPropertyContainerPtr()->getPropertyByName(pstr);
    if (!prop) {
        PyErr_Format(PyExc_AttributeError, "Property container has no property '%s'", pstr);
        return nullptr;
    }

    PropertyEnumeration* enumProp = freecad_cast<PropertyEnumeration*>(prop);
    if (!enumProp) {
        Py_Return;
    }

    std::vector<std::string> enumerations = enumProp->getEnumVector();
    Py::List ret;
    for (const auto& it : enumerations) {
        ret.append(Py::String(it));
    }
    return Py::new_reference_to(ret);
}

Py::List PropertyContainerPy::getPropertiesList() const
{
    Py::List ret;
    std::map<std::string, Property*> Map;

    getPropertyContainerPtr()->getPropertyMap(Map);

    for (const auto& It : Map) {
        ret.append(Py::String(It.first));
    }

    return ret;
}


PyObject* PropertyContainerPy::dumpPropertyContent(PyObject* args, PyObject* kwds) const
{
    int compression = 3;
    const char* property {};
    static const std::array<const char*, 3> kwds_def {"Property", "Compression", nullptr};
    PyErr_Clear();
    if (!Base::Wrapped_ParseTupleAndKeywords(args,
                                             kwds,
                                             "s|i",
                                             kwds_def,
                                             &property,
                                             &compression)) {
        return nullptr;
    }

    Property* prop = getPropertyContainerPtr()->getPropertyByName(property);
    if (!prop) {
        PyErr_Format(PyExc_AttributeError, "Property container has no property '%s'", property);
        return nullptr;
    }

    // setup the stream. the in flag is needed to make "read" work
    std::stringstream stream(std::stringstream::out | std::stringstream::in
                             | std::stringstream::binary);
    try {
        prop->dumpToStream(stream, compression);
    }
    catch (...) {
        if (!PyErr_Occurred()) {
            PyErr_SetString(PyExc_IOError, "Unable to parse content into binary representation");
        }
        return nullptr;
    }

    // build the byte array with correct size
    if (!stream.seekp(0, std::stringstream::end)) {
        PyErr_SetString(PyExc_IOError, "Unable to find end of stream");
        return nullptr;
    }

    std::stringstream::pos_type offset = stream.tellp();
    if (!stream.seekg(0, std::stringstream::beg)) {
        PyErr_SetString(PyExc_IOError, "Unable to find begin of stream");
        return nullptr;
    }

    const auto size = static_cast<std::streamoff>(offset);
    if (size < 0 || static_cast<std::uintmax_t>(size)
            > static_cast<std::uintmax_t>(std::numeric_limits<Py_ssize_t>::max())
        || static_cast<std::uintmax_t>(size)
            > static_cast<std::uintmax_t>(std::numeric_limits<std::streamsize>::max())) {
        PyErr_SetString(PyExc_OverflowError, "Serialized content is too large");
        return nullptr;
    }
    PyObject* result = nullptr;
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
    if (byteArrayFactoryForTest) {
        result = byteArrayFactoryForTest(static_cast<Py_ssize_t>(size));
    }
    else
#endif
    {
        result = PyByteArray_FromStringAndSize(nullptr, static_cast<Py_ssize_t>(size));
    }
    std::unique_ptr<PyObject, decltype(&Py_DecRef)> ba(result, &Py_DecRef);
    if (!ba) {
        return nullptr;
    }

    ScopedPythonBuffer buf;
    if (buf.acquire(ba.get(), PyBUF_WRITABLE) < 0) {
        return nullptr;
    }
    try {
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
        if (beforeByteArrayReadForTest) {
            beforeByteArrayReadForTest(ba.get(), stream);
        }
#endif
        if (!stream.read(static_cast<char*>(buf.view.buf), static_cast<std::streamsize>(size))) {
            if (!PyErr_Occurred()) {
                PyErr_SetString(PyExc_IOError, "Error copying data into byte array");
            }
            return nullptr;
        }
    }
    catch (...) {
        if (!PyErr_Occurred()) {
            PyErr_SetString(PyExc_IOError, "Error copying data into byte array");
        }
        return nullptr;
    }

    return ba.release();
}

PyObject* PropertyContainerPy::restorePropertyContent(PyObject* args)
{
    PyObject* buffer {};
    char* property {};
    if (!PyArg_ParseTuple(args, "sO", &property, &buffer)) {
        return nullptr;
    }

    Document::PropertyMutationFrameGuard frameGuard(
        getPropertyContainerPtr()->propertyMutationGuardDocument()
    );
    Property* prop = getPropertyContainerPtr()->getPropertyByName(property);
    if (!prop) {
        PyErr_Format(PyExc_AttributeError, "Property container has no property '%s'", property);
        return nullptr;
    }

    // check if it really is a buffer
    if (!PyObject_CheckBuffer(buffer)) {
        PyErr_SetString(PyExc_TypeError, "Must be a buffer object");
        return nullptr;
    }

    ScopedPythonBuffer buf;
    if (buf.acquire(buffer, PyBUF_SIMPLE) < 0) {
        return nullptr;
    }

    if (!PyBuffer_IsContiguous(&buf.view, 'C')) {
        PyErr_SetString(PyExc_TypeError, "Buffer must be contiguous");
        return nullptr;
    }

    try {
        using Device = boost::iostreams::basic_array_source<char>;
        boost::iostreams::stream<Device> stream(static_cast<char*>(buf.view.buf), buf.view.len);
        prop->restoreFromStream(stream);
    }
    catch (...) {
        if (!PyErr_Occurred()) {
            PyErr_SetString(PyExc_IOError, "Unable to restore content");
        }
        return nullptr;
    }

    Py_Return;
}

PyObject* PropertyContainerPy::getCustomAttributes(const char* attr) const
{
    // search in PropertyList
    if (FC_LOG_INSTANCE.level() > FC_LOGLEVEL_TRACE) {
        FC_TRACE("Get property " << attr);
    }
    Property* prop = getPropertyContainerPtr()->getPropertyByName(attr);
    if (prop) {
        PyObject* pyobj = prop->getPyObject();
        if (!pyobj && PyErr_Occurred()) {
            // the Python exception is already set
            throw Py::Exception();
        }
        return pyobj;
    }
    if (Base::streq(attr, "__dict__")) {
        // get the properties to the C++ PropertyContainer class
        std::map<std::string, App::Property*> Map;
        getPropertyContainerPtr()->getPropertyMap(Map);

        Py::Dict dict;
        for (const auto& it : Map) {
            dict.setItem(it.first, Py::String(""));
        }
        return Py::new_reference_to(dict);
    }

    return nullptr;
}

int PropertyContainerPy::setCustomAttributes(const char* attr, PyObject* obj)
{
    // search in PropertyList
    Property* prop = getPropertyContainerPtr()->getPropertyByName(attr);
    if (prop) {
        // Read-only attributes must not be set over its Python interface
        if (prop->testStatus(Property::Immutable)) {
            std::stringstream s;
            s << "Object attribute '" << attr << "' is read-only";
            throw Py::AttributeError(s.str());
        }

        FC_TRACE("Set property " << prop->getFullName());
        Document::PropertyMutationFrameGuard frameGuard(
            getPropertyContainerPtr()->propertyMutationGuardDocument()
        );
        prop->setPyObject(obj);
        return 1;
    }

    return 0;
}

PyObject* PropertyContainerPy::renameProperty(PyObject* args) const
{
    char* oldName {};
    char* newName {};
    if (PyArg_ParseTuple(args, "ss", &oldName, &newName) == 0) {
        return nullptr;
    }

    Property* prop = getPropertyContainerPtr()->getDynamicPropertyByName(oldName);
    if (!prop) {
        PyErr_Format(PyExc_AttributeError, "Property container has no dynamic property '%s'", oldName);
        return nullptr;
    }

    PY_TRY
    {
        prop->getContainer()->renameDynamicProperty(prop, newName);
        Py_Return;
    }
    PY_CATCH
}

