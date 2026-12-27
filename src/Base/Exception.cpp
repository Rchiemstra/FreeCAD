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

#include <utility>

#include <FCConfig.h>

#include "Console.h"
#include "PyObjectBase.h"
#include "Translation.h"

#include "Exception.h"

// Base does not link against Qt; lupdate still extracts the marked strings.
#ifndef QT_TRANSLATE_NOOP
# define QT_TRANSLATE_NOOP(context, sourceText) sourceText
#endif

FC_LOG_LEVEL_INIT("Exception", true, true)

using namespace Base;


TYPESYSTEM_SOURCE(Base::Exception, Base::BaseClass)
Exception::Exception(std::string message)
    : errorMessage {std::move(message)}
{}

Exception::Exception(const Exception& inst) = default;

Exception::Exception(Exception&& inst) noexcept = default;

Exception& Exception::operator=(const Exception& inst)
{
    errorMessage = inst.errorMessage;
    fileName = inst.fileName;
    lineNum = inst.lineNum;
    functionName = inst.functionName;
    isTranslatable = inst.isTranslatable;
    return *this;
}

Exception& Exception::operator=(Exception&& inst) noexcept
{
    errorMessage = std::move(inst.errorMessage);
    fileName = std::move(inst.fileName);
    lineNum = inst.lineNum;
    functionName = std::move(inst.functionName);
    isTranslatable = inst.isTranslatable;
    return *this;
}

const char* Exception::what() const noexcept
{
    return errorMessage.c_str();
}

void Exception::reportException() const
{
    if (hasBeenReported) {
        return;
    }

    std::string msg = errorMessage.empty() ? typeid(*this).name() : errorMessage;

#ifdef FC_DEBUG
    if (!functionName.empty()) {
        msg = functionName + " -- " + msg;
    }
#endif

    _FC_ERR(fileName.c_str(), lineNum, msg);
    hasBeenReported = true;
}

std::string Exception::getTranslatedMessage() const
{
    if (isTranslatable) {
        return Translation::translate("Exceptions", errorMessage);
    }

    return errorMessage;
}

PyObject* Exception::getPyObject()
{
    Py::Dict edict;
    edict.setItem("sclassname", Py::String(typeid(*this).name()));
    edict.setItem("sErrMsg", Py::String(getMessage()));
    edict.setItem("sfile", Py::String(getFile()));
    edict.setItem("iline", Py::Long(getLine()));
    edict.setItem("sfunction", Py::String(getFunction()));
    edict.setItem("swhat", Py::String(what()));
    edict.setItem("btranslatable", Py::Boolean(getTranslatable()));
    edict.setItem("breported", Py::Boolean(hasBeenReported));
    return new_reference_to(edict);
}

void Exception::setPyObject(PyObject* pydict)
{
    try {
        if (pydict && Py::_Dict_Check(pydict)) {
            const Py::Dict edict(pydict);
            if (edict.hasKey("sfile")) {
                fileName = Py::String(edict.getItem("sfile"));
            }

            if (edict.hasKey("sfunction")) {
                functionName = Py::String(edict.getItem("sfunction"));
            }

            if (edict.hasKey("sErrMsg")) {
                errorMessage = Py::String(edict.getItem("sErrMsg"));
            }

            if (edict.hasKey("iline")) {
                lineNum = static_cast<int>(Py::Long(edict.getItem("iline")));
            }
            if (edict.hasKey("btranslatable")) {
                isTranslatable = static_cast<bool>(Py::Boolean(edict.getItem("btranslatable")));
            }
            if (edict.hasKey("breported")) {
                hasBeenReported = static_cast<bool>(Py::Boolean(edict.getItem("breported")));
            }
        }
    }
    catch (Py::Exception& e) {
        e.clear();  // should never happen
    }
}

PyObject* Exception::getPyExceptionType() const
{
    return PyExc_FC_GeneralError;
}

void Exception::setPyException() const
{
    PyObject* exc = getPyExceptionType();
    if (!exc) {
        exc = PyExc_FC_GeneralError;
    }

    PyErr_SetString(exc, what());
}

// ---------------------------------------------------------

TYPESYSTEM_SOURCE(Base::AbortException, Base::Exception)

AbortException::AbortException(const std::string& message)
    : Exception(message)
{}

const char* AbortException::what() const noexcept
{
    return Exception::what();
}

PyObject* AbortException::getPyExceptionType() const
{
    return PyExc_FC_FreeCADAbort;
}

// ---------------------------------------------------------

XMLBaseException::XMLBaseException(const std::string& message)
    : Exception(message)
{}

PyObject* XMLBaseException::getPyExceptionType() const
{
    return PyExc_FC_XMLBaseException;
}

// ---------------------------------------------------------

XMLParseException::XMLParseException(const std::string& message)
    : XMLBaseException(message)
{}

const char* XMLParseException::what() const noexcept
{
    return XMLBaseException::what();
}

PyObject* XMLParseException::getPyExceptionType() const
{
    return PyExc_FC_XMLParseException;
}

// ---------------------------------------------------------

XMLAttributeError::XMLAttributeError(const std::string& message)
    : XMLBaseException(message)
{}

const char* XMLAttributeError::what() const noexcept
{
    return XMLBaseException::what();
}

PyObject* XMLAttributeError::getPyExceptionType() const
{
    return PyExc_FC_XMLAttributeError;
}

// ---------------------------------------------------------

FileException::FileException(const std::string& message, const std::string& fileName)
    : Exception(message)
    , file(fileName)
{
    setFileName(fileName);
}

FileException::FileException(const std::string& message, const FileInfo& File)
    : Exception(message)
    , file(File)
{
    setFileName(File.filePath());
}

void FileException::setFileName(const std::string& fileName)
{
    file.setFile(fileName);
    _sErrMsgAndFileName = getMessage();
    if (const std::string path = file.filePath(); !path.empty()) {
        _sErrMsgAndFileName += ": ";
        _sErrMsgAndFileName += path;
    }
}

std::string FileException::getFileName() const
{
    return file.fileName();
}

std::string FileException::getTranslatedMessage() const
{
    std::string message = Exception::getTranslatedMessage();
    if (const std::string path = file.filePath(); !path.empty()) {
        message += ": ";
        message += path;
    }

    return message;
}

const char* FileException::what() const noexcept
{
    return _sErrMsgAndFileName.c_str();
}

void FileException::reportException() const
{
    if (getReported()) {
        return;
    }
    std::string msg = _sErrMsgAndFileName.empty() ? typeid(*this).name() : _sErrMsgAndFileName;

#ifdef FC_DEBUG
    if (!getFunction().empty()) {
        msg = getFunction() + " -- " + msg;
    }
#endif

    _FC_ERR(getFile().c_str(), getLine(), msg);
    setReported(true);
}

PyObject* FileException::getPyObject()
{
    Py::Dict edict(Exception::getPyObject(), true);
    edict.setItem("filename", Py::String(this->file.fileName()));
    return new_reference_to(edict);
}

void FileException::setPyObject(PyObject* pydict)
{
    if (pydict) {
        Exception::setPyObject(pydict);

        if (const Py::Dict edict(pydict); edict.hasKey("filename")) {
            setFileName(Py::String(edict.getItem("filename")).as_std_string("utf-8"));
        }
    }
}

PyObject* FileException::getPyExceptionType() const
{
    return PyExc_IOError;
}

// ---------------------------------------------------------

namespace
{
constexpr const char* fileNotFoundMsg = QT_TRANSLATE_NOOP("Exceptions", "File not found");
constexpr const char* fileReadPermissionMsg
    = QT_TRANSLATE_NOOP("Exceptions", "No permission to read the file");
constexpr const char* fileWritePermissionMsg
    = QT_TRANSLATE_NOOP("Exceptions", "No write permission for the file or the file is read-only");
constexpr const char* fileFormatMsg = QT_TRANSLATE_NOOP("Exceptions", "File format not supported");
constexpr const char* fileReadMsg = QT_TRANSLATE_NOOP("Exceptions", "Error reading from file");
constexpr const char* fileWriteMsg = QT_TRANSLATE_NOOP("Exceptions", "Error writing to file");
constexpr const char* directoryNotFoundMsg
    = QT_TRANSLATE_NOOP("Exceptions", "Directory does not exist");
}  // namespace

FileNotFoundException::FileNotFoundException(const std::string& fileName)
    : FileException(fileNotFoundMsg, fileName)
{
    setTranslatable(true);
}

FileNotFoundException::FileNotFoundException(const FileInfo& file)
    : FileException(fileNotFoundMsg, file)
{
    setTranslatable(true);
}

// ---------------------------------------------------------

FileReadPermissionException::FileReadPermissionException(const std::string& fileName)
    : FileException(fileReadPermissionMsg, fileName)
{
    setTranslatable(true);
}

FileReadPermissionException::FileReadPermissionException(const FileInfo& file)
    : FileException(fileReadPermissionMsg, file)
{
    setTranslatable(true);
}

// ---------------------------------------------------------

FileWritePermissionException::FileWritePermissionException(const std::string& fileName)
    : FileException(fileWritePermissionMsg, fileName)
{
    setTranslatable(true);
}

FileWritePermissionException::FileWritePermissionException(const FileInfo& file)
    : FileException(fileWritePermissionMsg, file)
{
    setTranslatable(true);
}

// ---------------------------------------------------------

FileFormatException::FileFormatException(const std::string& fileName)
    : FileException(fileFormatMsg, fileName)
{
    setTranslatable(true);
}

FileFormatException::FileFormatException(const FileInfo& file)
    : FileException(fileFormatMsg, file)
{
    setTranslatable(true);
}

// ---------------------------------------------------------

FileReadException::FileReadException(const std::string& fileName)
    : FileException(fileReadMsg, fileName)
{
    setTranslatable(true);
}

FileReadException::FileReadException(const FileInfo& file)
    : FileException(fileReadMsg, file)
{
    setTranslatable(true);
}

// ---------------------------------------------------------

FileWriteException::FileWriteException(const std::string& fileName)
    : FileException(fileWriteMsg, fileName)
{
    setTranslatable(true);
}

FileWriteException::FileWriteException(const FileInfo& file)
    : FileException(fileWriteMsg, file)
{
    setTranslatable(true);
}

// ---------------------------------------------------------

DirectoryNotFoundException::DirectoryNotFoundException(const std::string& dirName)
    : FileException(directoryNotFoundMsg, dirName)
{
    setTranslatable(true);
}

DirectoryNotFoundException::DirectoryNotFoundException(const FileInfo& directory)
    : FileException(directoryNotFoundMsg, directory)
{
    setTranslatable(true);
}

// ---------------------------------------------------------

FileSystemError::FileSystemError(const std::string& message)
    : Exception(message)
{}

PyObject* FileSystemError::getPyExceptionType() const
{
    return PyExc_IOError;
}

// ---------------------------------------------------------

BadFormatError::BadFormatError(const std::string& message)
    : Exception(message)
{}

PyObject* BadFormatError::getPyExceptionType() const
{
    return PyExc_FC_BadFormatError;
}

// ---------------------------------------------------------

MemoryException::MemoryException(const std::string& message)
    : Exception(message)  // NOLINT(*-throw-keyword-missing)
{}

#if defined(__GNUC__)
const char* MemoryException::what() const noexcept
{
    return Exception::what();  // from Exception, not std::bad_alloc
}
#endif

PyObject* MemoryException::getPyExceptionType() const
{
    return PyExc_MemoryError;
}

// ---------------------------------------------------------

AccessViolation::AccessViolation(const std::string& message)
    : Exception(message)
{}

PyObject* AccessViolation::getPyExceptionType() const
{
    return PyExc_OSError;
}

// ---------------------------------------------------------

AbnormalProgramTermination::AbnormalProgramTermination(const std::string& message)
    : Exception(message)
{}

PyObject* AbnormalProgramTermination::getPyExceptionType() const
{
    return PyExc_InterruptedError;
}

// ---------------------------------------------------------

UnknownProgramOption::UnknownProgramOption(const std::string& message)
    : Exception(message)
{}

PyObject* UnknownProgramOption::getPyExceptionType() const
{
    return PyExc_FC_UnknownProgramOption;
}

// ---------------------------------------------------------

ProgramInformation::ProgramInformation(const std::string& message)
    : Exception(message)
{}

// ---------------------------------------------------------

TypeError::TypeError(const std::string& message)
    : Exception(message)
{}

PyObject* TypeError::getPyExceptionType() const
{
    return PyExc_TypeError;
}

// ---------------------------------------------------------

ValueError::ValueError(const std::string& message)
    : Exception(message)
{}

PyObject* ValueError::getPyExceptionType() const
{
    return PyExc_ValueError;
}

// ---------------------------------------------------------

IndexError::IndexError(const std::string& message)
    : Exception(message)
{}

PyObject* IndexError::getPyExceptionType() const
{
    return PyExc_IndexError;
}

// ---------------------------------------------------------

NameError::NameError(const std::string& message)
    : Exception(message)
{}

PyObject* NameError::getPyExceptionType() const
{
    return PyExc_NameError;
}

// ---------------------------------------------------------

ImportError::ImportError(const std::string& message)
    : Exception(message)
{}

PyObject* ImportError::getPyExceptionType() const
{
    return PyExc_ImportError;
}

// ---------------------------------------------------------

AttributeError::AttributeError(const std::string& message)
    : Exception(message)
{}

PyObject* AttributeError::getPyExceptionType() const
{
    return PyExc_AttributeError;
}

// ---------------------------------------------------------

PropertyError::PropertyError(const std::string& message)
    : AttributeError(message)
{}

PyObject* PropertyError::getPyExceptionType() const
{
    return PyExc_FC_PropertyError;
}

// ---------------------------------------------------------

RuntimeError::RuntimeError(const std::string& message)
    : Exception(message)
{}

PyObject* RuntimeError::getPyExceptionType() const
{
    return PyExc_RuntimeError;
}

// ---------------------------------------------------------

BadGraphError::BadGraphError(const std::string& message)
    : RuntimeError(message)
{}

PyObject* BadGraphError::getPyExceptionType() const
{
    return PyExc_FC_BadGraphError;
}

// ---------------------------------------------------------

NotImplementedError::NotImplementedError(const std::string& message)
    : Exception(message)
{}

PyObject* NotImplementedError::getPyExceptionType() const
{
    return PyExc_NotImplementedError;
}

// ---------------------------------------------------------

ZeroDivisionError::ZeroDivisionError(const std::string& message)
    : Exception(message)
{}

PyObject* ZeroDivisionError::getPyExceptionType() const
{
    return PyExc_ZeroDivisionError;
}

// ---------------------------------------------------------

ReferenceError::ReferenceError(const std::string& message)
    : Exception(message)
{}

PyObject* ReferenceError::getPyExceptionType() const
{
    return PyExc_ReferenceError;
}

// ---------------------------------------------------------

ExpressionError::ExpressionError(const std::string& message)
    : Exception(message)
{}

PyObject* ExpressionError::getPyExceptionType() const
{
    return PyExc_FC_ExpressionError;
}

// ---------------------------------------------------------

ParserError::ParserError(const std::string& message)
    : Exception(message)
{}

PyObject* ParserError::getPyExceptionType() const
{
    return PyExc_FC_ParserError;
}

// ---------------------------------------------------------

UnicodeError::UnicodeError(const std::string& message)
    : Exception(message)
{}

PyObject* UnicodeError::getPyExceptionType() const
{
    return PyExc_UnicodeError;
}

// ---------------------------------------------------------

OverflowError::OverflowError(const std::string& message)
    : Exception(message)
{}

PyObject* OverflowError::getPyExceptionType() const
{
    return PyExc_OverflowError;
}

// ---------------------------------------------------------

UnderflowError::UnderflowError(const std::string& message)
    : Exception(message)
{}

PyObject* UnderflowError::getPyExceptionType() const
{
    return PyExc_ArithmeticError;
}

// ---------------------------------------------------------

UnitsMismatchError::UnitsMismatchError(const std::string& message)
    : Exception(message)
{}

PyObject* UnitsMismatchError::getPyExceptionType() const
{
    return PyExc_ArithmeticError;
}

// ---------------------------------------------------------

CADKernelError::CADKernelError(const std::string& message)
    : Exception(message)
{}

PyObject* CADKernelError::getPyExceptionType() const
{
    return PyExc_FC_CADKernelError;
}

// ---------------------------------------------------------

RestoreError::RestoreError(const std::string& message)
    : Exception(message)
{}

PyObject* RestoreError::getPyExceptionType() const
{
    return PyExc_IOError;
}

#if defined(__GNUC__) && defined(FC_OS_LINUX)
# include <cstddef>
# include <cstdint>
# include <cstdlib>
# include <csignal>
# include <cstring>
# include <dlfcn.h>
# include <fstream>
# include <iostream>
# include <mutex>
# include <sstream>
# include <stdexcept>
# include <string>
# include <sys/syscall.h>
# include <ucontext.h>
# include <unistd.h>

// glibc keeps malloc/free and their internal helpers (including malloc_consolidate, _int_malloc,
// and _int_free) in libc right after timer_settime (since glibc 2.34 merged librt into libc) and
// around __default_morecore, ending before _obstack_begin. __libc_freeres is not a safe upper
// bound: in glibc 2.37 and older it is placed after all libc code, which would treat faults such
// as a bad memcpy as allocator faults.
extern "C" void* __default_morecore(std::ptrdiff_t) __attribute__((weak));
extern "C" void _obstack_begin() __attribute__((weak));

# if defined(__x86_64__)
#  define BASE_SIGNAL_FAULT_PC(context) ((context)->uc_mcontext.gregs[REG_RIP])
# elif defined(__aarch64__)
#  define BASE_SIGNAL_FAULT_PC(context) ((context)->uc_mcontext.pc)
# else
#  define BASE_SIGNAL_FAULT_PC(context) (static_cast<void>(context), 0)
# endif

namespace
{
std::mutex signalBoundsMutex;
std::uintptr_t heapStart = 0;
std::uintptr_t allocatorStart = 0;
std::uintptr_t allocatorEnd = 0;

std::uintptr_t findHeapStart()
{
    std::ifstream maps("/proc/self/maps");
    std::string line;
    std::uintptr_t start = static_cast<std::uintptr_t>(syscall(SYS_brk, 0));
    while (std::getline(maps, line)) {
        if (line.find("[heap]") == std::string::npos) {
            continue;
        }
        std::istringstream range(line);
        char dash = 0;
        std::uintptr_t end = 0;
        range >> std::hex >> start >> dash >> end;
        static_cast<void>(end);
    }
    return start;
}

std::uintptr_t faultProgramCounter(const void* context)
{
    const auto* uctx = static_cast<const ucontext_t*>(context);
    return static_cast<std::uintptr_t>(BASE_SIGNAL_FAULT_PC(uctx));
}

void initSignalBounds()
{
    const std::lock_guard<std::mutex> lock(signalBoundsMutex);
    if (heapStart != 0) {
        return;
    }
    heapStart = findHeapStart();
    const auto obstack = reinterpret_cast<std::uintptr_t>(&_obstack_begin);
    const auto morecore = reinterpret_cast<std::uintptr_t>(&__default_morecore);
    const auto timer = reinterpret_cast<std::uintptr_t>(dlsym(RTLD_DEFAULT, "timer_settime"));
    constexpr std::uintptr_t maxAllocatorSpan = 0x20000U;
    const auto start = (obstack - timer - 1) < maxAllocatorSpan ? timer : morecore;
    if ((obstack - start - 1) < maxAllocatorSpan) {
        allocatorStart = start;
        allocatorEnd = obstack;
    }
}
}  // namespace

SignalException::SignalException()
{
    initSignalBounds();
    memset(&new_action, 0, sizeof(new_action));
    new_action.sa_sigaction = throw_signal;
    sigemptyset(&new_action.sa_mask);
    new_action.sa_flags = SA_SIGINFO;
    ok = (sigaction(SIGSEGV, &new_action, &old_action) < 0);
# ifdef _DEBUG
    std::cout << "Set new signal handler" << std::endl;
# endif
}

SignalException::~SignalException()
{
    sigaction(SIGSEGV, &old_action, nullptr);
# ifdef _DEBUG
    std::cout << "Restore old signal handler" << std::endl;
# endif
}

void SignalException::throw_signal(const int /*signum*/, siginfo_t* info, void* context)
{
    // A SIGSEGV may fire inside malloc() or free() while the heap lock is held or the heap is
    // damaged. Print a fixed diagnostic with write() before deciding whether recovery can throw a
    // C++ exception (which allocates).
    constexpr char message[] = "SIGSEGV signal raised\n";
    [[maybe_unused]] const ssize_t written = write(STDERR_FILENO, message, sizeof(message) - 1);

    const auto faultAddress = reinterpret_cast<std::uintptr_t>(info->si_addr);
    const auto programCounter = faultProgramCounter(context);
    const auto heapEnd = static_cast<std::uintptr_t>(syscall(SYS_brk, 0));
    const bool heapUnsafe = faultAddress - heapStart < heapEnd - heapStart;
    const bool allocatorUnsafe = programCounter - allocatorStart < allocatorEnd - allocatorStart;
    if (heapUnsafe || allocatorUnsafe) {
        abort();
    }

    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGSEGV);
    sigprocmask(SIG_UNBLOCK, &set, nullptr);
    throw std::runtime_error("throw_signal");
}
#endif
