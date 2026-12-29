# ***************************************************************************
# *   Copyright (c) 2002 Juergen Riegel <juergen.riegel@web.de>             *
# *                                                                         *
# *   This file is part of the FreeCAD CAx development system.              *
# *                                                                         *
# *   This program is free software; you can redistribute it and/or modify  *
# *   it under the terms of the GNU Lesser General Public License (LGPL)    *
# *   as published by the Free Software Foundation; either version 2 of     *
# *   the License, or (at your option) any later version.                   *
# *   for detail see the LICENCE text file.                                 *
# *                                                                         *
# *   FreeCAD is distributed in the hope that it will be useful,            *
# *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
# *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
# *   GNU Library General Public License for more details.                  *
# *                                                                         *
# *   You should have received a copy of the GNU Library General Public     *
# *   License along with FreeCAD; if not, write to the Free Software        *
# *   Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  *
# *   USA                                                                   *
# *                                                                         *
# ***************************************************************************/

import FreeCAD
import gc
import sys
import unittest

# ---------------------------------------------------------------------------
# define the functions to test the FreeCAD base code
# ---------------------------------------------------------------------------


def tryLoadingTest(testName):
    "Loads and returns testName, or a failing TestCase if unsuccessful."

    try:
        return unittest.defaultTestLoader.loadTestsFromName(testName)

    except ImportError:

        class LoadFailed(unittest.TestCase):
            def __init__(self, testName):
                # setattr() first, because TestCase ctor checks for methodName.
                setattr(self, "failed_to_load_" + testName, self._runTest)
                super(LoadFailed, self).__init__("failed_to_load_" + testName)
                self.testName = testName

            def __name__(self):
                return "Loading " + self.testName

            def _runTest(self):
                self.fail("Couldn't load " + self.testName)

        return LoadFailed(testName)


def All():
    # Registered tests
    tests = FreeCAD.__unit_test__

    suite = unittest.TestSuite()

    for test in tests:
        suite.addTest(tryLoadingTest(test))

    return suite


def PrintAll():
    # Registered tests
    tests = FreeCAD.__unit_test__

    suite = unittest.TestSuite()

    FreeCAD.Console.PrintMessage("\nRegistered test units:\n\n")
    for test in tests:
        FreeCAD.Console.PrintMessage(("%s\n" % test))
    FreeCAD.Console.PrintMessage("\nPlease choose one or use 0 for all\n")

    return suite


def _drain_gui_after_tests() -> None:
    if not getattr(FreeCAD, "GuiUp", False):
        return
    import time

    from PySide import QtCore
    from Test.GuiRecompute import close_document

    for name in list(FreeCAD.listDocuments()):
        if name not in FreeCAD.listDocuments():
            continue
        try:
            document = FreeCAD.getDocument(name)
        except Exception:
            continue
        close_document(document)

    deadline = time.monotonic() + 10.0
    while time.monotonic() < deadline:
        QtCore.QCoreApplication.processEvents(QtCore.QEventLoop.AllEvents, 50)
        if not FreeCAD.listDocuments():
            break
        time.sleep(0.01)


def _collect_garbage_after_tests() -> None:
    """Run the last garbage collection of a test run.

    A command line test run ends the process with sys.exit(), which FreeCAD turns
    into exit(). Python does not shut down then, so the objects that are still in
    a reference cycle would never run their destructors, and a memory checker
    would report the C++ objects they own as leaked.
    """
    gc.collect()


class _TextTestResult(unittest.TextTestResult):
    def stopTest(self, test):
        super().stopTest(test)
        if getattr(FreeCAD, "GuiUp", False):
            from PySide import QtCore

            # CLI tests run inside one Qt callback. Finish queued presentation
            # work and widget destruction before creating the next document.
            for _ in range(2):
                QtCore.QCoreApplication.processEvents(QtCore.QEventLoop.AllEvents, 50)
                QtCore.QCoreApplication.sendPostedEvents(None, QtCore.QEvent.DeferredDelete)


def TestText(s):
    s = unittest.defaultTestLoader.loadTestsFromName(s)
    r = unittest.TextTestRunner(stream=sys.stdout, verbosity=2, resultclass=_TextTestResult)
    retval = r.run(s)
    _drain_gui_after_tests()
    _collect_garbage_after_tests()
    # Flushing to make sure the stream is written to the console
    # before the wrapping process stops executing. Without this line
    # executing the tests from command line did not show stats
    # and proper traceback in some cases.
    sys.stdout.flush()
    return retval


def RunConfiguredTextTest():
    test_cases = FreeCAD.ConfigGet("TestCase").split(",")
    if len(test_cases) == 1:
        return TestText(test_cases[0])
    suite = unittest.TestSuite()
    for tc in test_cases:
        suite.addTest(tryLoadingTest(tc))
    r = unittest.TextTestRunner(stream=sys.stdout, verbosity=2, resultclass=_TextTestResult)
    result = r.run(suite)
    _drain_gui_after_tests()
    _collect_garbage_after_tests()
    sys.stdout.flush()
    return result


def Test(s):
    TestText(s)


def testAll():
    r = unittest.TextTestRunner(stream=sys.stdout, verbosity=2, resultclass=_TextTestResult)
    return r.run(All())


def testUnit():
    TestText(unittest.TestLoader().loadTestsFromName("TestUnits"))


def testDocument():
    suite = unittest.TestSuite()
    suite.addTest(unittest.defaultTestLoader.loadTestsFromName("TestDocument"))
    TestText(suite)
