# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: 2026 The FreeCAD project association AISBL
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

__title__ = "FEM App security unit tests"
__title__ = "FEM App post processing unit tests"

import os
import shutil
import tempfile
import unittest

import FreeCAD

from .support_utils import fcc_print


class TestPostPipeline(unittest.TestCase):
    """Data flow of Fem::FemPostPipeline: frames, inputs of the filters and the placement."""

    fcc_print("import TestPostPipeline")

    def setUp(self):
        if "BUILD_FEM_VTK" not in FreeCAD.__cmake__:
            self.skipTest("FEM was built without VTK")
        self.working_dir = tempfile.mkdtemp(prefix="fem_post_")
        self.addCleanup(shutil.rmtree, self.working_dir, ignore_errors=True)
        self.document = FreeCAD.newDocument("post_pipeline")
        self.addCleanup(lambda: FreeCAD.closeDocument(self.document.Name))
        self.pipeline = self.document.addObject("Fem::FemPostPipeline", "Pipeline")

    def femmesh(self, height=1.0):
        """A single tetrahedron whose highest node is at the given height."""
        import Fem

        mesh = Fem.FemMesh()
        mesh.addNode(0.0, 0.0, 0.0, 1)
        mesh.addNode(1.0, 0.0, 0.0, 2)
        mesh.addNode(0.0, 1.0, 0.0, 3)
        mesh.addNode(0.0, 0.0, height, 4)
        mesh.addVolume([1, 2, 3, 4], 1)
        return mesh

    def result(self, height):
        import ObjectsFem

        result = ObjectsFem.makeResultMechanical(self.document)
        result.Mesh = ObjectsFem.makeMeshResult(self.document)
        result.Mesh.FemMesh = self.femmesh(height)
        return result

    def vtk_data_model(self):
        if "BUILD_FEM_VTK_PYTHON" not in FreeCAD.__cmake__:
            self.skipTest("FEM was built without the VTK Python bindings")
        try:
            from vtkmodules import vtkCommonDataModel
        except ImportError:
            self.skipTest("the VTK Python modules are not importable")
        return vtkCommonDataModel

    def frame_heights(self):
        """The height of the pipeline's data for every frame."""
        heights = []
        for frame in self.pipeline.getEnumerationsOfProperty("Frame"):
            self.pipeline.Frame = frame
            self.document.recompute()
            heights.append(round(self.pipeline.getDataSet().GetBounds()[5], 6))
        return heights

    def test_frames_from_files(self):
        self.vtk_data_model()
        files = []
        for height in (1.0, 2.0, 3.0):
            files.append(os.path.join(self.working_dir, "height{}.vtu".format(height)))
            self.femmesh(height).write(files[-1])

        self.pipeline.read(files, [0.5, 1.5, 2.5], FreeCAD.Units.TimeSpan, "Time")

        frames = self.pipeline.getEnumerationsOfProperty("Frame")
        self.assertEqual([FreeCAD.Units.Quantity(f).Value for f in frames], [0.5, 1.5, 2.5])
        self.assertEqual(self.frame_heights(), [1.0, 2.0, 3.0])

    def test_frames_from_results(self):
        self.vtk_data_model()
        results = [self.result(1.0), self.result(2.0)]

        self.pipeline.load(results, [1.0, 2.0], FreeCAD.Units.TimeSpan, "Time")

        self.assertEqual(len(self.pipeline.getEnumerationsOfProperty("Frame")), 2)
        self.assertEqual(self.frame_heights(), [1.0, 2.0])

    def test_frames_need_one_unique_finite_value_per_result(self):
        results = [self.result(1.0), self.result(2.0)]
        for values in ([1.0], [1.0, 1.0], [1.0, float("inf")]):
            with self.subTest(values=values):
                with self.assertRaises(ValueError):
                    self.pipeline.load(results, values, FreeCAD.Units.TimeSpan, "Time")

    def test_mesh_is_read_from_vtk_files(self):
        import Fem

        for extension in ("vtu", "vtk"):
            with self.subTest(extension=extension):
                path = os.path.join(self.working_dir, "mesh." + extension)
                self.femmesh(2.0).write(path)
                mesh = Fem.read(path)
                self.assertEqual(mesh.NodeCount, 4)
                self.assertEqual(mesh.VolumeCount, 1)
                self.assertEqual(mesh.BoundBox.ZMax, 2.0)

    def test_filter_input_data(self):
        """A filter returns a copy of the pipeline's data, whatever kind of data set that is."""
        model = self.vtk_data_model()
        from vtkmodules.vtkCommonCore import vtkDoubleArray, vtkPoints

        points = vtkPoints()
        temperature = vtkDoubleArray()
        temperature.SetName("Temperature")
        for point in ((0.0, 0.0, 0.0), (1.0, 0.0, 0.0), (0.0, 1.0, 0.0)):
            points.InsertNextPoint(point)
            temperature.InsertNextValue(20.0)

        for kind in (model.vtkUnstructuredGrid, model.vtkPolyData):
            with self.subTest(kind=kind.__name__):
                dataset = kind()
                dataset.SetPoints(points)
                dataset.GetPointData().AddArray(temperature)
                # a pipeline of its own: a second filter would get the output of the first one
                pipeline = self.document.addObject("Fem::FemPostPipeline", "Pipeline")
                pipeline.Data = dataset
                clip = self.document.addObject("Fem::FemPostScalarClipFilter", "Clip")
                pipeline.addObject(clip)

                data = clip.getInputData()
                self.assertIsInstance(data, kind)
                self.assertEqual(data.GetNumberOfPoints(), 3)

                # changing the copy must not change the data of the pipeline
                data.Initialize()
                self.assertEqual(clip.getInputData().GetNumberOfPoints(), 3)

    def test_placement_moves_the_data(self):
        self.vtk_data_model()
        self.pipeline.load(self.result(1.0))
        self.pipeline.Placement = FreeCAD.Placement(
            FreeCAD.Vector(0.0, 0.0, 10.0), FreeCAD.Rotation()
        )
        self.document.recompute()

        bounds = self.pipeline.getDataSet().GetBounds()
        self.assertAlmostEqual(bounds[4], 10.0, places=5)
        self.assertAlmostEqual(bounds[5], 11.0, places=5)

    def test_data_property_document_roundtrip(self):
        model = self.vtk_data_model()
        from vtkmodules.vtkCommonCore import vtkPoints

        points = vtkPoints()
        points.InsertNextPoint(0.0, 0.0, 2.0)
        dataset = model.vtkUnstructuredGrid()
        dataset.SetPoints(points)
        self.pipeline.Data = dataset
        self.assertAlmostEqual(self.pipeline.Data.GetBounds()[5], 2.0)
        path = os.path.join(self.working_dir, "post.FCStd")
        self.document.saveAs(path)
        pipeline_name = self.pipeline.Name
        FreeCAD.closeDocument(self.document.Name)
        self.document = FreeCAD.openDocument(path)
        self.assertAlmostEqual(self.document.getObject(pipeline_name).Data.GetBounds()[5], 2.0)

    def test_pipeline_without_data(self):
        """Without a result the pipeline has to stay usable and to offer no frame or field."""
        clip = self.document.addObject("Fem::FemPostScalarClipFilter", "Clip")
        self.pipeline.addObject(clip)
        self.document.recompute()

        self.assertNotIn("Invalid", self.pipeline.State)
        self.assertEqual(clip.getEnumerationsOfProperty("Scalars") or [], [])
