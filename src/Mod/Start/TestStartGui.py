# SPDX-License-Identifier: LGPL-2.1-or-later

"""GUI tests of the Start module."""

import unittest

import FreeCADGui


class TestHelpMenuEntry(unittest.TestCase):
    """The Start module adds its command to the help menu of every workbench that has the rest."""

    def setUp(self):
        self.previous = FreeCADGui.activeWorkbench().name()

    def tearDown(self):
        FreeCADGui.activateWorkbench(self.previous)

    def help_menu(self, workbench):
        FreeCADGui.activateWorkbench(workbench)
        self.assertEqual(FreeCADGui.activeWorkbench().name(), workbench)
        # PySide invalidates a menu when the wrapper of its action goes away
        actions = FreeCADGui.getMainWindow().menuBar().actions()
        menus = [action.menu() for action in actions if action.objectName() == "&Help"]
        self.assertEqual(len(menus), 1)
        return [action.objectName() for action in menus[0].actions()]

    def test_start_page_comes_before_the_user_hub(self):
        entries = self.help_menu("PartWorkbench")
        position = entries.index("Start_Start")
        self.assertEqual(
            entries[position : position + 3],
            ["Start_Start", "Separator", "Std_FreeCADUserHub"],
        )

    def test_a_help_menu_without_the_user_hub_stays_as_it_is(self):
        self.assertEqual(self.help_menu("NoneWorkbench"), ["Std_OnlineHelp", "Std_About"])
