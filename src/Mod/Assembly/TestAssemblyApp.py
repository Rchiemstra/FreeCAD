# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: 2023 Ondsel
# SPDX-FileNotice: Part of the FreeCAD project.

################################################################################
#                                                                              #
#   FreeCAD is free software: you can redistribute it and/or modify            #
#   it under the terms of the GNU Lesser General Public License as             #
#   published by the Free Software Foundation, either version 2.1              #
#   of the License, or (at your option) any later version.                     #
#                                                                              #
#   FreeCAD is distributed in the hope that it will be useful,                 #
#   but WITHOUT ANY WARRANTY; without even the implied warranty                #
#   of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.                    #
#   See the GNU Lesser General Public License for more details.                #
#                                                                              #
#   You should have received a copy of the GNU Lesser General Public           #
#   License along with FreeCAD. If not, see https://www.gnu.org/licenses       #
#                                                                              #
################################################################################

import TestApp

from AssemblyTests.TestCore import TestCore
from AssemblyTests.TestComponentPattern import TestComponentPattern
from AssemblyTests.TestCrossBodyDatumStaleness import TestCrossBodyDatumStaleness
from AssemblyTests.TestExtractComponent import TestExtractComponent
from AssemblyTests.TestMotionInterference import TestMotionInterference, TestMotionSweep
from AssemblyTests.TestOverlayIconsAndOrigin import TestOverlayIconsAndOrigin
from AssemblyTests.TestPreferencesImport import TestPreferencesImport
from AssemblyTests.TestReviewNotes import TestReviewNotes
from AssemblyTests.TestReviewNotesIssues import TestReviewNotesIssues
from AssemblyTests.TestWebotsExport import TestWebotsExport

__all__ = [
    "TestCore",
    "TestComponentPattern",
    "TestCrossBodyDatumStaleness",
    "TestExtractComponent",
    "TestMotionInterference",
    "TestMotionSweep",
    "TestOverlayIconsAndOrigin",
    "TestPreferencesImport",
    "TestReviewNotes",
    "TestReviewNotesIssues",
    "TestWebotsExport",
]
