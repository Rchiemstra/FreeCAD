# SPDX-License-Identifier: LGPL-2.1-or-later

# **************************************************************************
#   Copyright (c) 2022 WandererFan <wandererfan@gmail.com>                *
#                                                                         *
#   This file is part of the FreeCAD CAx development system.              *
#                                                                         *
#   This program is free software; you can redistribute it and/or modify  *
#   it under the terms of the GNU Lesser General Public License (LGPL)    *
#   as published by the Free Software Foundation; either version 2 of     *
#   the License, or (at your option) any later version.                   *
#   for detail see the LICENCE text file.                                 *
#                                                                         *
#   FreeCAD is distributed in the hope that it will be useful,            *
#   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
#   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
#   GNU Library General Public License for more details.                  *
#                                                                         *
#   You should have received a copy of the GNU Library General Public     *
#   License along with FreeCAD; if not, write to the Free Software        *
#   Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  *
#   USA                                                                   *
# **************************************************************************

#these tests require QApplication in order to process events while waiting for 
#threads to complete
from TDTest.DrawViewSectionTest import DrawViewSectionTest  # noqa: F401
from TDTest.DrawViewPartTest import DrawViewPartTest  # noqa: F401
from TDTest.DrawViewDetailTest import DrawViewDetailTest  # noqa: F401
from TDTest.DrawViewDimensionTest import DrawViewDimensionTest  # noqa: F401
from TDTest.TechDrawTaskTest import TechDrawTaskTest  # noqa: F401



import os
import unittest

import FreeCAD as App
import FreeCADGui as Gui
from PySide import QtCore, QtWidgets
from Test.GuiRecompute import close_document, recompute_document


class SVGTemplateRedrawTest(unittest.TestCase):
    """Empty templates are a normal intermediate GUI state, not invalid SVG."""

    def setUp(self):
        self.doc = App.newDocument("TDRedrawRegression")
        self.report = Gui.getMainWindow().findChild(QtWidgets.QTextEdit, "Report view")
        self.assertIsNotNone(self.report)
        QtCore.QCoreApplication.processEvents()
        self.report_start = len(self.report.toPlainText())
        self.template_path = os.path.join(os.path.dirname(__file__), "TDTest", "TestTemplate.svg")

    def tearDown(self):
        if self.doc is not None:
            close_document(self.doc)

    def _install(self, configured):
        self.page = self.doc.addObject("TechDraw::DrawPage", "Page")
        self.template = self.doc.addObject("TechDraw::DrawSVGTemplate", "Template")
        if configured:
            self.template.Template = self.template_path
        self.page.Template = self.template
        recompute_document(self.doc)
        self._show_page()

    def _show_page(self):
        self.page.ViewObject.show()
        QtCore.QCoreApplication.processEvents()
        views = Gui.getDocument(self.doc.Name).mdiViewsOfType("TechDrawGui::MDIViewPage")
        self.assertEqual(len(views), 1, "The drawing page must actually be open")

    def _assert_quiet_redraws(self):
        for scale in (1.1, 1.2, 1.0):
            self.page.Scale = scale
            recompute_document(self.doc)
            self.page.ViewObject.hide()
            self._show_page()  # Recreate the scene and force SVG template draw().
        text = self.report.toPlainText()[self.report_start:]
        self.assertNotIn("QGISVGTemplate::createClickHandles - xml loading error", text)

    def test_configured_template_redraws_quietly(self):
        self._install(True)
        self.assertTrue(self.template.PageResult)
        self.assertIn("FC-Title", self.template.EditableTexts)
        self._assert_quiet_redraws()

    def test_empty_template_redraws_quietly(self):
        self._install(False)
        self.assertFalse(self.template.PageResult)
        self._assert_quiet_redraws()

    def test_replacing_template_with_empty_redraws_quietly_and_can_be_reloaded(self):
        self._install(True)
        self.template = self.doc.addObject("TechDraw::DrawSVGTemplate", "EmptyTemplate")
        self.page.Template = self.template
        self.assertFalse(self.template.PageResult)
        recompute_document(self.doc)
        self._assert_quiet_redraws()
        self.template.Template = self.template_path
        recompute_document(self.doc)
        self.assertTrue(self.template.PageResult)
        self.assertIn("FC-Title", self.template.EditableTexts)
        self._assert_quiet_redraws()

    def test_close_document_with_open_page_is_quiet(self):
        self._install(True)
        # Closing the page's MDI subwindow still mirrors visibility to the model.
        page_view = Gui.getMainWindow().findChild(QtWidgets.QWidget, self.page.Name)
        self.assertIsNotNone(page_view)
        self.assertIsNotNone(page_view.parentWidget())
        page_view.parentWidget().close()
        QtCore.QCoreApplication.processEvents()
        self.assertFalse(self.page.Visibility)
        self._show_page()
        self.assertTrue(self.page.Visibility)

        close_document(self.doc)
        self.doc = None
        text = self.report.toPlainText()[self.report_start:]
        self.assertNotIn("Unhandled Base::Exception caught in GUIApplication::notify", text)

class ProviderReplayRedrawTest(unittest.TestCase):
    """Count actual dimension and section updates during a provider replay."""

    def setUp(self):
        import TechDrawGui
        from TDTest.TechDrawTestUtilities import createPageWithSVGTemplate, waitForHLR

        self.techdraw_gui = TechDrawGui
        if not hasattr(TechDrawGui, "_testViewUpdateCount"):
            self.skipTest("TechDraw developer test API is unavailable")
        self.preferences = App.ParamGet("User parameter:BaseApp/Preferences/Mod/TechDraw/General")
        self.previous_global_update = self.preferences.GetBool("GlobalUpdateDrawings", True)
        self.preferences.SetBool("GlobalUpdateDrawings", True)
        self.addCleanup(self.preferences.SetBool, "GlobalUpdateDrawings", self.previous_global_update)
        self.doc = App.newDocument("TDProviderReplay")
        self.addCleanup(close_document, self.doc)
        box = self.doc.addObject("Part::Box", "Box")
        self.page = createPageWithSVGTemplate(self.doc)
        self.page.KeepUpdated = True
        view = self.doc.addObject("TechDraw::DrawViewPart", "View")
        self.page.addView(view)
        view.Source = [box]
        recompute_document(self.doc)
        waitForHLR(view)
        self.dimension = self.doc.addObject("TechDraw::DrawViewDimension", "Dimension")
        self.page.addView(self.dimension)
        self.dimension.Type = "Distance"
        self.dimension.References2D = [(view, "Edge1")]
        self.section = self.doc.addObject("TechDraw::DrawViewSection", "Section")
        self.page.addView(self.section)
        self.section.Source = [box]
        self.section.BaseView = view
        self.section.Direction = (0.0, 1.0, 0.0)
        self.section.SectionNormal = (0.0, 1.0, 0.0)
        self.section.SectionOrigin = (5.0, 5.0, 5.0)
        recompute_document(self.doc)
        waitForHLR(self.section)
        self.page.ViewObject.show()
        QtCore.QCoreApplication.processEvents()
        self.assertTrue(self.section.getVisibleEdges())
        # The private accessor must reject objects without a drawing scene item.
        with self.assertRaises(TypeError):
            TechDrawGui._testViewUpdateCount(None)
        with self.assertRaises(ValueError):
            TechDrawGui._testViewUpdateCount(box)
        # Fail setup if the page did not create actual QGI views.
        TechDrawGui._testViewUpdateCount(self.dimension)
        TechDrawGui._testViewUpdateCount(self.section)

    def test_dimension_and_section_replay_respect_page_updates(self):
        count = self.techdraw_gui._testViewUpdateCount
        for view in (self.dimension, self.section):
            with self.subTest(view=view.Name, page="updating"):
                before = count(view)
                view.ViewObject.update()
                self.assertEqual(count(view) - before, 1)

        self.page.KeepUpdated = False
        for view in (self.dimension, self.section):
            with self.subTest(view=view.Name, page="paused"):
                before = count(view)
                view.ViewObject.update()
                self.assertEqual(count(view) - before, 0)

        before = count(self.dimension)
        self.dimension.X = self.dimension.X.Value + 1.0
        self.assertEqual(count(self.dimension) - before, 1)
        before = count(self.section)
        self.section.HatchScale = self.section.HatchScale + 0.25
        self.assertEqual(count(self.section) - before, 1)
