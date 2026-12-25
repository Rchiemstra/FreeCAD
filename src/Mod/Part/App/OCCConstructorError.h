// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <exception>
#include <Python.h>

#include "OCCError.h"

namespace Part
{
inline int setConstructorError(PyObject* type, const char* message)
{
    if (!PyErr_Occurred()) {
        PyErr_SetString(type, message);
    }
    return -1;
}

// Translate a caught exception before returning through the Python tp_init slot.
inline int translateConstructorException()
{
    try {
        throw;
    }
    catch (const Standard_Failure& error) {
        const auto* message = error.GetMessageString();
        return setConstructorError(PartExceptionOCCError, message ? message : "No OCCT Exception Message");
    }
    catch (const Base::Exception& error) {
        return setConstructorError(PyExc_RuntimeError, error.what());
    }
    catch (const std::exception& error) {
        return setConstructorError(PyExc_RuntimeError, error.what());
    }
    catch (...) {
        return setConstructorError(PyExc_RuntimeError, "Unknown C++ exception in geometry constructor");
    }
}

// Run a Python tp_init implementation and translate any escaping C++ exception.
template<typename Constructor>
inline int translateConstructorException(Constructor&& constructor)
{
    try {
        return constructor();
    }
    catch (...) {
        return translateConstructorException();
    }
}
}  // namespace Part
