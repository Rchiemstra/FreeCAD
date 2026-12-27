# SPDX-License-Identifier: LGPL-2.1-or-later

import unittest

import FreeCAD as App
import Part
from PySide import QtCore, QtGui
from SketcherTests.GuiTestCase import FreeCADGui as Gui, SketcherGuiTestCase, gui_available


class MenuCapture(QtCore.QObject):
    def __init__(self):
        super().__init__()
        self.actions = None

    def eventFilter(self, obj, event):
        if isinstance(obj, QtGui.QMenu) and event.type() == QtCore.QEvent.Show:
            self.actions = [(a.objectName(), a.shortcut().toString()) for a in obj.actions()]
            QtCore.QTimer.singleShot(0, obj.close)
        return False


class TestCoincidentContextMenuGui(SketcherGuiTestCase):
    def test_context_menu_preference(self):
        params = App.ParamGet('User parameter:BaseApp/Preferences/Mod/Sketcher/Constraints')
        contents = params.GetContents() or []
        if any(kind == 'Boolean' and name == 'UnifiedCoincident' for kind, name, _ in contents):
            self.addCleanup(params.SetBool, 'UnifiedCoincident', params.GetBool('UnifiedCoincident'))
        else:
            self.addCleanup(params.RemBool, 'UnifiedCoincident')
        params.SetBool('UnifiedCoincident', False)
        Gui.activateWorkbench('SketcherWorkbench')
        self.doc = App.newDocument('CoincidentContextMenu')
        sketch = self.doc.addObject('Sketcher::SketchObject', 'Sketch')
        sketch.addGeometry(Part.LineSegment(App.Vector(10, 10, 0), App.Vector(20, 20, 0)), False)
        sketch.addGeometry(Part.LineSegment(App.Vector(30, 10, 0), App.Vector(40, 20, 0)), False)
        sketch.addGeometry(Part.Circle(App.Vector(50, 20, 0), App.Vector(0, 0, 1), 5), False)
        sketch.addGeometry(Part.Circle(App.Vector(70, 20, 0), App.Vector(0, 0, 1), 5), False)
        self.doc.recompute()
        Gui.activeDocument().setEdit(sketch.Name)
        view = Gui.activeDocument().activeView()
        viewport = view.graphicsView().viewport()
        app = QtGui.QApplication.instance()
        names = {'Sketcher_ConstrainCoincident', 'Sketcher_ConstrainPointOnObject',
                 'Sketcher_ConstrainCoincidentUnified'}
        scenarios = (
            (('Vertex1', 'Vertex2'), 'Sketcher_ConstrainHorVer'),
            (('Edge1', 'Vertex3'), 'Sketcher_ConstrainHorVer'),
            (('Edge3', 'Vertex1'), 'Sketcher_ConstrainPerpendicular'),
            (('Edge3', 'Edge4'), 'Sketcher_ConstrainTangent'),
            (('Edge1', 'Edge2', 'Vertex1'), 'Sketcher_ConstrainHorVer'),
        )
        for unified in (False, True):
            for selection, following in scenarios:
                with self.subTest(unified=unified, selection=selection):
                    params.SetBool('UnifiedCoincident', unified)
                    Gui.Selection.clearSelection()
                    for element in selection:
                        Gui.Selection.addSelection(sketch, element)
                    capture = MenuCapture()
                    app.installEventFilter(capture)
                    try:
                        pos = QtCore.QPoint(5, 5)
                        self.send_mouse(viewport, QtCore.QEvent.MouseButtonPress, pos,
                                        QtCore.Qt.RightButton, QtCore.Qt.RightButton)
                        self.send_mouse(viewport, QtCore.QEvent.MouseButtonRelease, pos,
                                        QtCore.Qt.RightButton, QtCore.Qt.NoButton)
                    finally:
                        app.removeEventFilter(capture)
                    self.assertIsNotNone(capture.actions, 'Sketch context menu was not shown')
                    menu = [name for name, _ in capture.actions]
                    found = set(menu) & names
                    expected = (['Sketcher_ConstrainCoincidentUnified'] if unified else
                                ['Sketcher_ConstrainCoincident', 'Sketcher_ConstrainPointOnObject'])
                    self.assertEqual(found, set(expected))
                    index = menu.index(expected[0])
                    self.assertEqual(menu[index:index + len(expected) + 1], expected + [following])


class TestCoincidentClassicShortcuts(unittest.TestCase):
    def setUp(self):
        if not gui_available():
            self.skipTest('GUI not available')

    def test_classic_shortcuts(self):
        import os
        import subprocess
        import tempfile

        marker = 'FREECAD_TEST_CLASSIC_COINCIDENT_SHORTCUTS'
        if os.environ.get(marker):
            params = App.ParamGet('User parameter:BaseApp/Preferences/Mod/Sketcher/Constraints')
            self.assertFalse(params.GetBool('UnifiedCoincident', True))
            Gui.activateWorkbench('SketcherWorkbench')
            # Build the unified command's action after its classic-mode construction.
            Gui.activateWorkbench('PartWorkbench')
            params.SetBool('UnifiedCoincident', True)
            Gui.activateWorkbench('SketcherWorkbench')
            params.SetBool('UnifiedCoincident', False)
            for name, shortcut in (
                ('Sketcher_ConstrainCoincident', 'C'),
                ('Sketcher_ConstrainPointOnObject', 'O'),
                ('Sketcher_ConstrainCoincidentUnified', 'C,O'),
            ):
                self.assertEqual(Gui.Command.get(name).getShortcut().replace(' ', ''), shortcut)
            return

        with tempfile.TemporaryDirectory() as directory:
            config = os.path.join(directory, 'user.cfg')
            with open(config, 'w', encoding='utf-8') as output:
                output.write('''<?xml version="1.0" encoding="UTF-8"?>
<FCParameters><FCParamGroup Name="Root"><FCParamGroup Name="BaseApp">
<FCParamGroup Name="Preferences"><FCParamGroup Name="Mod"><FCParamGroup Name="Sketcher">
<FCParamGroup Name="Constraints"><FCBool Name="UnifiedCoincident" Value="0"/>
</FCParamGroup></FCParamGroup></FCParamGroup></FCParamGroup></FCParamGroup>
</FCParamGroup></FCParameters>''')
            env = os.environ.copy()
            env[marker] = '1'
            for variable in ('HOME', 'FREECAD_USER_HOME', 'XDG_CONFIG_HOME',
                             'XDG_DATA_HOME', 'XDG_CACHE_HOME', 'TMPDIR'):
                env[variable] = directory
            result = subprocess.run(
                [QtCore.QCoreApplication.applicationFilePath(), '-u', config, '-t',
                 'TestSketcherGui.TestCoincidentClassicShortcuts.test_classic_shortcuts'],
                env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                text=True, timeout=180,
            )
            self.assertEqual(result.returncode, 0, result.stdout)
            self.assertIn('Ran 1 test', result.stdout)
            self.assertIn('OK', result.stdout)
            self.assertNotIn('FAILED', result.stdout)
