// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <exception>
#include <Base/Exception.h>
#include <Base/Interpreter.h>

namespace Assembly::detail
{
template<typename Fn>
PyObject* pythonBoundary(Fn&& fn)
{
    try {
        return fn();
    }
    catch (const Base::Exception& e) {
        e.setPyException();
    }
    catch (const Py::BaseException&) {
        // Preserve the Python exception.
    }
    catch (const std::exception& e) {
        PyErr_SetString(PyExc_RuntimeError, e.what());
    }
    catch (...) {
        PyErr_SetString(PyExc_RuntimeError, "Unknown C++ exception in Assembly binding");
    }
    return nullptr;
}

}  // namespace Assembly::detail
