# SPDX-License-Identifier: LGPL-2.1-or-later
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

"""Unit tests for BIM IFC import and export."""

import math
import os
import shutil
import tempfile
import unittest

import Arch
import Draft
import FreeCAD as App
from bimtests import TestArchBase
from draftutils import params

# The IFC exporter needs ifcopenshell, which is an optional dependency
try:
    import ifcopenshell
    import ifcopenshell.api
    from importers import exportIFC
    from nativeifc import ifc_tools

    _HAS_IFCOPENSHELL = True
except ImportError:
    _HAS_IFCOPENSHELL = False


class _SiteProxy:
    """Minimal proxy reporting Draft type 'Site' without ArchSite properties."""

    Type = "Site"


class _LegacyFloorProxy:
    """Minimal proxy reporting Draft type 'Floor' without ArchFloor properties."""

    Type = "Floor"


class _LegacyBuildingProxy:
    """Minimal proxy reporting Draft type 'Building' without ArchBuilding properties."""

    Type = "Building"


def _make_wall_file():
    """Returns an in-memory IFC4 file containing one wall with a body representation"""

    run = ifcopenshell.api.run
    model = run("project.create_file", version="IFC4")
    project = run("root.create_entity", model, ifc_class="IfcProject", name="Project")
    run("unit.assign_unit", model)
    ctx = run("context.add_context", model, context_type="Model")
    body = run(
        "context.add_context",
        model,
        context_type="Model",
        context_identifier="Body",
        target_view="MODEL_VIEW",
        parent=ctx,
    )
    site = run("root.create_entity", model, ifc_class="IfcSite")
    building = run("root.create_entity", model, ifc_class="IfcBuilding")
    storey = run("root.create_entity", model, ifc_class="IfcBuildingStorey")
    run("aggregate.assign_object", model, relating_object=project, products=[site])
    run("aggregate.assign_object", model, relating_object=site, products=[building])
    run("aggregate.assign_object", model, relating_object=building, products=[storey])
    wall = run("root.create_entity", model, ifc_class="IfcWall", name="TestWall")
    rep = run(
        "geometry.add_wall_representation",
        model,
        context=body,
        length=5,
        height=3,
        thickness=0.2,
    )
    run("geometry.assign_representation", model, product=wall, representation=rep)
    run("spatial.assign_container", model, relating_structure=storey, products=[wall])
    return model, wall


class TestArchIfc(TestArchBase.TestArchBase):

    def setUp(self):
        super().setUp()
        self.temp_dir = tempfile.mkdtemp(prefix="fc_test_arch_ifc_")

    def tearDown(self):
        shutil.rmtree(self.temp_dir, ignore_errors=True)
        super().tearDown()

    def _temp_ifc_path(self, name):
        return os.path.join(self.temp_dir, name)

    @unittest.skipUnless(_HAS_IFCOPENSHELL, "ifcopenshell not available")
    def test_export_structure_as_site(self):
        """Exporting an Arch Structure typed as Site succeeds without site properties."""
        obj = Arch.makeStructure()
        obj.IfcType = "Site"
        self.document.recompute()

        expected_schema = exportIFC.getPreferences()["SCHEMA"]
        ifc_path = self._temp_ifc_path("structure_site.ifc")
        exportIFC.export([obj], ifc_path)

        ifc_file = ifcopenshell.open(ifc_path)
        self.assertEqual(ifc_file.schema, expected_schema)
        sites = ifc_file.by_type("IfcSite")
        self.assertEqual(len(sites), 1)
        site = sites[0]
        self.assertEqual(site.Name, obj.Label)
        self.assertEqual(site.CompositionType, obj.CompositionType)
        self.assertIsNone(site.RefLatitude)
        self.assertIsNone(site.RefLongitude)
        self.assertIsNone(site.RefElevation)
        self.assertIsNone(site.SiteAddress)

    @unittest.skipUnless(_HAS_IFCOPENSHELL, "ifcopenshell not available")
    def test_export_feature_python_as_site_ifc2x3(self):
        """Exporting a non-ArchSite Site object under IFC2X3 keeps schema and omits missing fields."""
        obj = self.document.addObject("App::FeaturePython", "SiteIFC2X3")
        obj.addProperty("App::PropertyString", "IfcType", "IFC", "IFC type")
        obj.IfcType = "Site"
        self.document.recompute()

        prefs = exportIFC.getPreferences()
        prefs["SCHEMA"] = "IFC2X3"
        ifc_path = self._temp_ifc_path("site_ifc2x3.ifc")
        exportIFC.export([obj], ifc_path, preferences=prefs)

        ifc_file = ifcopenshell.open(ifc_path)
        self.assertEqual(ifc_file.schema, "IFC2X3")
        sites = ifc_file.by_type("IfcSite")
        self.assertEqual(len(sites), 1)
        site = sites[0]
        self.assertEqual(site.Name, obj.Label)
        self.assertEqual(site.CompositionType, "ELEMENT")
        self.assertIsNone(site.RefLatitude)
        self.assertIsNone(site.RefLongitude)
        self.assertIsNone(site.RefElevation)
        self.assertIsNone(site.SiteAddress)

    @unittest.skipUnless(_HAS_IFCOPENSHELL, "ifcopenshell not available")
    def test_export_plain_feature_python_as_site(self):
        """Exporting a plain App::FeaturePython with IfcType='Site' succeeds."""
        obj = self.document.addObject("App::FeaturePython", "PlainSite")
        obj.addProperty("App::PropertyString", "IfcType", "IFC", "IFC type")
        obj.IfcType = "Site"
        self.document.recompute()

        ifc_path = self._temp_ifc_path("plain_site.ifc")
        exportIFC.export([obj], ifc_path)

        ifc_file = ifcopenshell.open(ifc_path)
        sites = ifc_file.by_type("IfcSite")
        self.assertEqual(len(sites), 1)
        site = sites[0]
        self.assertEqual(site.Name, obj.Label)
        self.assertIsNone(site.RefLatitude)
        self.assertIsNone(site.RefLongitude)
        self.assertIsNone(site.RefElevation)
        self.assertIsNone(site.SiteAddress)

    @unittest.skipUnless(_HAS_IFCOPENSHELL, "ifcopenshell not available")
    def test_export_proxy_site_without_declination(self):
        """Exporting a proxy Site object without Declination or site properties succeeds."""
        obj = self.document.addObject("App::FeaturePython", "ProxySite")
        obj.Proxy = _SiteProxy()
        obj.addProperty("App::PropertyString", "IfcType", "IFC", "IFC type")
        obj.IfcType = "Site"
        self.document.recompute()

        ifc_path = self._temp_ifc_path("proxy_site.ifc")
        exportIFC.export([obj], ifc_path)

        ifc_file = ifcopenshell.open(ifc_path)
        sites = ifc_file.by_type("IfcSite")
        self.assertEqual(len(sites), 1)
        site = sites[0]
        self.assertEqual(site.Name, obj.Label)
        self.assertIsNone(site.RefLatitude)
        self.assertIsNone(site.RefLongitude)
        self.assertIsNone(site.RefElevation)
        self.assertIsNone(site.SiteAddress)

    @unittest.skipUnless(_HAS_IFCOPENSHELL, "ifcopenshell not available")
    def test_export_site_with_numeric_elevation_declination_and_partial_address(self):
        """Exporting a Site with numeric Elevation/Declination and partial address succeeds."""
        obj = self.document.addObject("App::FeaturePython", "NumericSite")
        obj.Proxy = _SiteProxy()
        obj.addProperty("App::PropertyString", "IfcType", "IFC", "IFC type")
        obj.addProperty("App::PropertyFloat", "Latitude", "Site", "Latitude")
        obj.addProperty("App::PropertyFloat", "Longitude", "Site", "Longitude")
        obj.addProperty("App::PropertyFloat", "Elevation", "Site", "Elevation")
        obj.addProperty("App::PropertyFloat", "Declination", "Site", "Declination")
        obj.addProperty("App::PropertyString", "City", "Site", "City")
        obj.IfcType = "Site"
        obj.Latitude = 52.3676
        obj.Longitude = 4.9041
        obj.Elevation = 2500.0
        obj.Declination = 30.0
        obj.City = "Amsterdam"
        self.document.recompute()

        ifc_path = self._temp_ifc_path("numeric_site.ifc")
        exportIFC.export([obj], ifc_path)

        ifc_file = ifcopenshell.open(ifc_path)
        sites = ifc_file.by_type("IfcSite")
        self.assertEqual(len(sites), 1)
        site = sites[0]
        self.assertEqual(site.RefLatitude, (52, 22, 3))
        self.assertEqual(site.RefLongitude, (4, 54, 14))
        self.assertAlmostEqual(site.RefElevation, 2.5, places=6)
        self.assertIsNotNone(site.SiteAddress)
        self.assertIsNone(site.SiteAddress.AddressLines)
        self.assertEqual(site.SiteAddress.Town, "Amsterdam")
        self.assertIsNone(site.SiteAddress.PostalCode)
        self.assertIsNone(site.SiteAddress.Region)
        self.assertIsNone(site.SiteAddress.Country)

        contexts = ifc_file.by_type("IfcGeometricRepresentationContext", include_subtypes=False)
        self.assertEqual(len(contexts), 1)
        true_north = contexts[0].TrueNorth.DirectionRatios
        expected_angle = math.radians(30.0) + math.pi / 2
        self.assertAlmostEqual(true_north[0], math.cos(expected_angle), places=6)
        self.assertAlmostEqual(true_north[1], math.sin(expected_angle), places=6)

    @unittest.skipUnless(_HAS_IFCOPENSHELL, "ifcopenshell not available")
    def test_export_arch_site_quantity_and_address(self):
        """Exporting an ArchSite preserves Quantity Elevation/Declination and partial or full address."""
        site_obj = Arch.makeSite()
        site_obj.Latitude = 50.75
        site_obj.Longitude = 4.25
        site_obj.Elevation = App.Units.Quantity("1500 mm")
        site_obj.Declination = App.Units.Quantity("45 deg")
        site_obj.Address = ""
        site_obj.PostalCode = "1000"
        site_obj.City = "Brussels"
        site_obj.Region = "Brussels-Capital"
        site_obj.Country = "BE"
        self.document.recompute()

        # First export with empty Address but other address fields set
        ifc_path_partial = self._temp_ifc_path("arch_site_partial_addr.ifc")
        exportIFC.export([site_obj], ifc_path_partial)

        ifc_partial = ifcopenshell.open(ifc_path_partial)
        sites = ifc_partial.by_type("IfcSite")
        self.assertEqual(len(sites), 1)
        site = sites[0]
        self.assertEqual(site.RefLatitude, (50, 45, 0))
        self.assertEqual(site.RefLongitude, (4, 15, 0))
        self.assertAlmostEqual(site.RefElevation, 1.5, places=6)
        self.assertIsNotNone(site.SiteAddress)
        self.assertIsNone(site.SiteAddress.AddressLines)
        self.assertEqual(site.SiteAddress.Town, "Brussels")
        self.assertEqual(site.SiteAddress.Region, "Brussels-Capital")
        self.assertEqual(site.SiteAddress.PostalCode, "1000")
        self.assertEqual(site.SiteAddress.Country, "BE")

        contexts = ifc_partial.by_type("IfcGeometricRepresentationContext", include_subtypes=False)
        true_north = contexts[0].TrueNorth.DirectionRatios
        expected_angle = math.radians(45.0) + math.pi / 2
        self.assertAlmostEqual(true_north[0], math.cos(expected_angle), places=6)
        self.assertAlmostEqual(true_north[1], math.sin(expected_angle), places=6)

        # Export again with Street Address populated
        site_obj.Address = "10 Main St"
        self.document.recompute()
        ifc_path_full = self._temp_ifc_path("arch_site_full_addr.ifc")
        exportIFC.export([site_obj], ifc_path_full)

        ifc_full = ifcopenshell.open(ifc_path_full)
        site_full = ifc_full.by_type("IfcSite")[0]
        self.assertIsNotNone(site_full.SiteAddress)
        self.assertEqual(site_full.SiteAddress.AddressLines, ("10 Main St",))
        self.assertEqual(site_full.SiteAddress.Town, "Brussels")

    @unittest.skipUnless(_HAS_IFCOPENSHELL, "ifcopenshell not available")
    def test_build_address_missing_and_partial_properties(self):
        """buildAddress tolerates missing address properties and omits empty AddressLines."""
        ifc_file = ifcopenshell.file(schema="IFC4")

        empty_obj = self.document.addObject("App::FeaturePython", "NoAddr")
        self.assertIsNone(exportIFC.buildAddress(empty_obj, ifc_file))

        city_only = self.document.addObject("App::FeaturePython", "CityOnly")
        city_only.addProperty("App::PropertyString", "City", "Site", "City")
        city_only.City = "Paris"
        addr_city = exportIFC.buildAddress(city_only, ifc_file)
        self.assertIsNotNone(addr_city)
        self.assertIsNone(addr_city.AddressLines)
        self.assertEqual(addr_city.Town, "Paris")

        street_only = self.document.addObject("App::FeaturePython", "StreetOnly")
        street_only.addProperty("App::PropertyString", "Address", "Site", "Address")
        street_only.Address = "1 Rue de Rivoli"
        addr_street = exportIFC.buildAddress(street_only, ifc_file)
        self.assertIsNotNone(addr_street)
        self.assertEqual(addr_street.AddressLines, ("1 Rue de Rivoli",))
        self.assertIsNone(addr_street.Town)

    @staticmethod
    def _aggregates_for(ifc_file, relating_obj):
        rels = [
            rel
            for rel in ifc_file.by_type("IfcRelAggregates")
            if rel.RelatingObject == relating_obj
        ]
        related = [obj for rel in rels for obj in rel.RelatedObjects]
        return rels, related

    @staticmethod
    def _contained_in(ifc_file, relating_structure):
        return [
            elem
            for rel in ifc_file.by_type("IfcRelContainedInSpatialStructure")
            if rel.RelatingStructure == relating_structure
            for elem in rel.RelatedElements
        ]

    @unittest.skipUnless(_HAS_IFCOPENSHELL, "ifcopenshell not available")
    def test_export_two_buildings_each_with_storey(self):
        """Each exported IfcBuilding aggregates only its own IfcBuildingStorey."""
        box_a = self.document.addObject("Part::Box", "BoxA")
        space_box_a = self.document.addObject("Part::Box", "SpaceBoxA")
        space_a = Arch.makeSpace([space_box_a], name="SpaceA")
        floor_a = Arch.makeFloor([box_a, space_a], name="FloorA")

        direct_box_a = self.document.addObject("Part::Box", "DirectBoxA")
        direct_space_box_a = self.document.addObject("Part::Box", "DirectSpaceBoxA")
        direct_space_a = Arch.makeSpace([direct_space_box_a], name="DirectSpaceA")
        building_a = Arch.makeBuilding([floor_a, direct_box_a, direct_space_a], name="BuildingA")

        box_b = self.document.addObject("Part::Box", "BoxB")
        floor_b = Arch.makeFloor([box_b], name="FloorB")
        building_b = Arch.makeBuilding([floor_b], name="BuildingB")
        self.document.recompute()

        ifc_path = self._temp_ifc_path("two_buildings.ifc")
        exportIFC.export([building_a, building_b], ifc_path)

        ifc_file = ifcopenshell.open(ifc_path)
        buildings = {b.Name: b for b in ifc_file.by_type("IfcBuilding")}
        storeys = {s.Name: s for s in ifc_file.by_type("IfcBuildingStorey")}
        self.assertEqual(set(buildings), {"BuildingA", "BuildingB"})
        self.assertEqual(set(storeys), {"FloorA", "FloorB"})

        rels_a, children_a = self._aggregates_for(ifc_file, buildings["BuildingA"])
        self.assertEqual(len(rels_a), 1)
        self.assertEqual({c.Name for c in children_a}, {"FloorA", "DirectSpaceA"})
        self.assertEqual(
            [c.Name for c in children_a if c.is_a("IfcBuildingStorey")], ["FloorA"]
        )

        rels_b, children_b = self._aggregates_for(ifc_file, buildings["BuildingB"])
        self.assertEqual(len(rels_b), 1)
        self.assertEqual({c.Name for c in children_b}, {"FloorB"})
        self.assertEqual(
            [c.Name for c in children_b if c.is_a("IfcBuildingStorey")], ["FloorB"]
        )

        self.assertEqual(len(storeys["FloorA"].Decomposes), 1)
        self.assertEqual(storeys["FloorA"].Decomposes[0].RelatingObject, buildings["BuildingA"])
        self.assertEqual(len(storeys["FloorB"].Decomposes), 1)
        self.assertEqual(storeys["FloorB"].Decomposes[0].RelatingObject, buildings["BuildingB"])

        self.assertEqual({e.Name for e in self._contained_in(ifc_file, storeys["FloorA"])}, {"BoxA"})
        self.assertEqual({e.Name for e in self._contained_in(ifc_file, storeys["FloorB"])}, {"BoxB"})
        self.assertEqual(
            {e.Name for e in self._contained_in(ifc_file, buildings["BuildingA"])}, {"DirectBoxA"}
        )
        _, floor_a_spaces = self._aggregates_for(ifc_file, storeys["FloorA"])
        self.assertEqual({s.Name for s in floor_a_spaces}, {"SpaceA"})

    @unittest.skipUnless(_HAS_IFCOPENSHELL, "ifcopenshell not available")
    def test_export_legacy_floors_and_grouped_storeys(self):
        """Legacy Building/Floor objects and storeys inside std groups stay under their building."""
        legacy_floor = self.document.addObject("App::DocumentObjectGroupPython", "LegacyFloor")
        legacy_floor.Proxy = _LegacyFloorProxy()
        legacy_floor.addProperty("App::PropertyString", "IfcType", "IFC", "IFC type")
        legacy_floor.IfcType = "Building Storey"
        legacy_floor.addProperty("App::PropertyPlacement", "Placement", "Base", "Placement")
        grouped_floor = Arch.makeFloor(name="GroupedFloor")
        std_group = self.document.addObject("App::DocumentObjectGroup", "StoreyGroup")
        std_group.addObject(grouped_floor)
        legacy_building = self.document.addObject("App::DocumentObjectGroupPython", "LegacyBldg")
        legacy_building.Proxy = _LegacyBuildingProxy()
        legacy_building.addProperty("App::PropertyString", "IfcType", "IFC", "IFC type")
        legacy_building.IfcType = "Building"
        legacy_building.Group = [legacy_floor, std_group]

        modern_floor = Arch.makeFloor(name="ModernFloor")
        modern_building = Arch.makeBuilding([modern_floor], name="ModernBldg")

        # Non-group InList reference to modern_floor must not confuse parent resolution.
        ref_obj = self.document.addObject("App::FeaturePython", "FloorRef")
        ref_obj.addProperty("App::PropertyLink", "Target", "Ref", "Referenced floor")
        ref_obj.Target = modern_floor
        self.document.recompute()

        ifc_path = self._temp_ifc_path("legacy_and_grouped_storeys.ifc")
        exportIFC.export([legacy_building, modern_building], ifc_path)

        ifc_file = ifcopenshell.open(ifc_path)
        buildings = {b.Name: b for b in ifc_file.by_type("IfcBuilding")}
        self.assertEqual(set(buildings), {"LegacyBldg", "ModernBldg"})

        rels_legacy, children_legacy = self._aggregates_for(ifc_file, buildings["LegacyBldg"])
        self.assertEqual(len(rels_legacy), 1)
        self.assertEqual({c.Name for c in children_legacy}, {"LegacyFloor", "GroupedFloor"})

        rels_modern, children_modern = self._aggregates_for(ifc_file, buildings["ModernBldg"])
        self.assertEqual(len(rels_modern), 1)
        self.assertEqual({c.Name for c in children_modern}, {"ModernFloor"})

    @unittest.skipUnless(_HAS_IFCOPENSHELL, "ifcopenshell not available")
    def test_export_unparented_floor_falls_back_to_first_building(self):
        """Floors without a parent building fall back to buildings[0] while parented ones stay put."""
        single_building = Arch.makeBuilding(name="SingleBldg")
        standalone_floor = Arch.makeFloor(name="StandaloneFloor")
        self.document.recompute()

        single_path = self._temp_ifc_path("single_building_unparented_floor.ifc")
        exportIFC.export([single_building, standalone_floor], single_path)
        single_ifc = ifcopenshell.open(single_path)
        single_bldg = single_ifc.by_type("IfcBuilding")[0]
        rels_single, children_single = self._aggregates_for(single_ifc, single_bldg)
        self.assertEqual(len(rels_single), 1)
        self.assertEqual({c.Name for c in children_single}, {"StandaloneFloor"})

        floor_one = Arch.makeFloor(name="FloorOne")
        bldg_one = Arch.makeBuilding([floor_one], name="BldgOne")
        floor_two = Arch.makeFloor(name="FloorTwo")
        bldg_two = Arch.makeBuilding([floor_two], name="BldgTwo")
        orphan_floor = Arch.makeFloor(name="OrphanFloor")
        self.document.recompute()

        mixed_path = self._temp_ifc_path("two_buildings_with_orphan_floor.ifc")
        exportIFC.export([bldg_one, bldg_two, orphan_floor], mixed_path)

        mixed_ifc = ifcopenshell.open(mixed_path)
        buildings = {b.Name: b for b in mixed_ifc.by_type("IfcBuilding")}
        rels_one, children_one = self._aggregates_for(mixed_ifc, buildings["BldgOne"])
        self.assertEqual(len(rels_one), 1)
        self.assertEqual({c.Name for c in children_one}, {"FloorOne", "OrphanFloor"})

        rels_two, children_two = self._aggregates_for(mixed_ifc, buildings["BldgTwo"])
        self.assertEqual(len(rels_two), 1)
        self.assertEqual({c.Name for c in children_two}, {"FloorTwo"})

    @unittest.skipUnless(_HAS_IFCOPENSHELL, "ifcopenshell not available")
    def test_export_buildings_aggregated_under_parent_sites(self):
        """Buildings are aggregated under their containing IfcSite, with orphan fallback to sites[0]."""
        floor_a = Arch.makeFloor(name="SiteAFloor")
        bldg_a = Arch.makeBuilding([floor_a], name="SiteABldg")
        site_a = Arch.makeBuildingPart([bldg_a], name="SiteA")
        site_a.IfcType = "Site"

        floor_b = Arch.makeFloor(name="SiteBFloor")
        bldg_b = Arch.makeBuilding([floor_b], name="SiteBBldg")
        site_b = Arch.makeBuildingPart([bldg_b], name="SiteB")
        site_b.IfcType = "Site"

        bldg_orphan = Arch.makeBuilding(name="OrphanBldg")
        self.document.recompute()

        multi_site_path = self._temp_ifc_path("two_sites_buildings.ifc")
        exportIFC.export([site_a, site_b, bldg_orphan], multi_site_path)

        ifc_file = ifcopenshell.open(multi_site_path)
        project = ifc_file.by_type("IfcProject")[0]
        sites = {s.Name: s for s in ifc_file.by_type("IfcSite")}
        buildings = {b.Name: b for b in ifc_file.by_type("IfcBuilding")}
        self.assertEqual(set(sites), {"SiteA", "SiteB"})
        self.assertEqual(set(buildings), {"SiteABldg", "SiteBBldg", "OrphanBldg"})

        _, project_children = self._aggregates_for(ifc_file, project)
        self.assertEqual({c.Name for c in project_children}, {"SiteA", "SiteB"})

        rels_site_a, children_site_a = self._aggregates_for(ifc_file, sites["SiteA"])
        self.assertEqual(len(rels_site_a), 1)
        self.assertEqual({c.Name for c in children_site_a}, {"SiteABldg", "OrphanBldg"})

        rels_site_b, children_site_b = self._aggregates_for(ifc_file, sites["SiteB"])
        self.assertEqual(len(rels_site_b), 1)
        self.assertEqual({c.Name for c in children_site_b}, {"SiteBBldg"})

        rels_bldg_a, children_bldg_a = self._aggregates_for(ifc_file, buildings["SiteABldg"])
        self.assertEqual(len(rels_bldg_a), 1)
        self.assertEqual({c.Name for c in children_bldg_a}, {"SiteAFloor"})

        rels_bldg_b, children_bldg_b = self._aggregates_for(ifc_file, buildings["SiteBBldg"])
        self.assertEqual(len(rels_bldg_b), 1)
        self.assertEqual({c.Name for c in children_bldg_b}, {"SiteBFloor"})

        rels_orphan, _ = self._aggregates_for(ifc_file, buildings["OrphanBldg"])
        self.assertEqual(rels_orphan, [])

        # Also verify a standard ArchSite containing two buildings with their own storeys.
        arch_floor_1 = Arch.makeFloor(name="ArchFloor1")
        arch_bldg_1 = Arch.makeBuilding([arch_floor_1], name="ArchBldg1")
        arch_floor_2 = Arch.makeFloor(name="ArchFloor2")
        arch_bldg_2 = Arch.makeBuilding([arch_floor_2], name="ArchBldg2")
        arch_site = Arch.makeSite([arch_bldg_1, arch_bldg_2], name="MainSite")
        self.document.recompute()

        single_site_path = self._temp_ifc_path("single_arch_site_two_buildings.ifc")
        exportIFC.export([arch_site], single_site_path)
        site_ifc = ifcopenshell.open(single_site_path)
        main_site = site_ifc.by_type("IfcSite")[0]
        rels_main, main_buildings = self._aggregates_for(site_ifc, main_site)
        self.assertEqual(len(rels_main), 1)
        self.assertEqual({b.Name for b in main_buildings}, {"ArchBldg1", "ArchBldg2"})
        arch_buildings = {b.Name: b for b in site_ifc.by_type("IfcBuilding")}
        _, f1 = self._aggregates_for(site_ifc, arch_buildings["ArchBldg1"])
        _, f2 = self._aggregates_for(site_ifc, arch_buildings["ArchBldg2"])
        self.assertEqual({f.Name for f in f1}, {"ArchFloor1"})
        self.assertEqual({f.Name for f in f2}, {"ArchFloor2"})

    @unittest.skipUnless(_HAS_IFCOPENSHELL, "ifcopenshell not available")
    def test_export_empty_first_building_does_not_steal_second_building_storey(self):
        """An empty first building emits no IfcRelAggregates and does not steal another building's storey."""
        empty_bldg = Arch.makeBuilding(name="EmptyBldg")
        tower_floor = Arch.makeFloor(name="TowerFloor")
        tower_bldg = Arch.makeBuilding([tower_floor], name="TowerBldg")
        self.document.recompute()

        prefs = exportIFC.getPreferences()
        prefs["ADD_DEFAULT_SITE"] = False
        prefs["ADD_DEFAULT_STOREY"] = False

        ifc_path = self._temp_ifc_path("empty_first_building.ifc")
        exportIFC.export([empty_bldg, tower_bldg], ifc_path, preferences=prefs)

        ifc_file = ifcopenshell.open(ifc_path)
        self.assertEqual(ifc_file.by_type("IfcSite"), [])
        buildings = {b.Name: b for b in ifc_file.by_type("IfcBuilding")}
        self.assertEqual(set(buildings), {"EmptyBldg", "TowerBldg"})

        rels_empty, _ = self._aggregates_for(ifc_file, buildings["EmptyBldg"])
        self.assertEqual(rels_empty, [])

        rels_tower, children_tower = self._aggregates_for(ifc_file, buildings["TowerBldg"])
        self.assertEqual(len(rels_tower), 1)
        self.assertEqual({c.Name for c in children_tower}, {"TowerFloor"})

        # Exporting an empty building with a loose object and ADD_DEFAULT_STOREY=False uses the building as host.
        loose_box = self.document.addObject("Part::Box", "LooseBox")
        self.document.recompute()
        loose_path = self._temp_ifc_path("building_default_host.ifc")
        exportIFC.export([empty_bldg, loose_box], loose_path, preferences=prefs)
        loose_ifc = ifcopenshell.open(loose_path)
        host_bldg = loose_ifc.by_type("IfcBuilding")[0]
        self.assertEqual({e.Name for e in self._contained_in(loose_ifc, host_bldg)}, {"LooseBox"})

    @unittest.skipUnless(_HAS_IFCOPENSHELL, "ifcopenshell not available")
    def test_ifc_version_preference_export_and_native_create(self):
        """Mod/Arch IfcVersion preference controls exportIFC schema and create_ifcfile schema."""
        arch_grp = App.ParamGet("User parameter:BaseApp/Preferences/Mod/Arch")
        bim_grp = App.ParamGet("User parameter:BaseApp/Preferences/Mod/BIM")
        had_ifc_version = arch_grp.GetInt("IfcVersion", -999) != -999
        old_ifc_version = params.get_param_arch("IfcVersion")
        had_default_export = (
            bim_grp.GetString("DefaultIfcExportVersion", "__ABSENT__") != "__ABSENT__"
        )
        old_default_export = bim_grp.GetString("DefaultIfcExportVersion", "")
        had_schema_ident = hasattr(ifcopenshell, "schema_identifier")
        old_schema_ident = getattr(ifcopenshell, "schema_identifier", None)

        try:
            # Obsolete DefaultIfcExportVersion under Mod/BIM must not override Mod/Arch IfcVersion.
            bim_grp.SetString("DefaultIfcExportVersion", "IFC4")
            params.set_param_arch("IfcVersion", 1)  # IFC2X3

            self.assertEqual(exportIFC.getPreferences()["SCHEMA"], "IFC2X3")

            # A schema_identifier attribute on ifcopenshell must not override the user preference.
            ifcopenshell.schema_identifier = "IFC4"
            self.assertEqual(exportIFC.getPreferences()["SCHEMA"], "IFC2X3")
            if not had_schema_ident:
                delattr(ifcopenshell, "schema_identifier")
            else:
                ifcopenshell.schema_identifier = old_schema_ident

            wall = Arch.makeWall(None, length=1000, width=200, height=3000)
            self.document.recompute()
            ifc_path = self._temp_ifc_path("pref_ifc2x3_export.ifc")
            exportIFC.export([wall], ifc_path)
            exported_file = ifcopenshell.open(ifc_path)
            self.assertEqual(exported_file.schema, "IFC2X3")

            native_file = ifc_tools.create_ifcfile()
            self.assertEqual(ifc_tools.ifc_schema_name(native_file), "IFC2X3")
            projects = native_file.by_type("IfcProject")
            self.assertEqual(len(projects), 1)
            self.assertIsNotNone(projects[0].OwnerHistory)

            # Switching back to 0 (IFC4) and out-of-range fallback must both yield IFC4.
            params.set_param_arch("IfcVersion", 0)
            self.assertEqual(exportIFC.getPreferences()["SCHEMA"], "IFC4")
            ifc4_file = ifc_tools.create_ifcfile()
            self.assertEqual(ifc_tools.ifc_schema_name(ifc4_file), "IFC4")

            params.set_param_arch("IfcVersion", 99)
            self.assertEqual(exportIFC.getPreferences()["SCHEMA"], "IFC4")
            fallback_file = ifc_tools.create_ifcfile()
            self.assertEqual(ifc_tools.ifc_schema_name(fallback_file), "IFC4")
        finally:
            if had_schema_ident:
                ifcopenshell.schema_identifier = old_schema_ident
            elif hasattr(ifcopenshell, "schema_identifier"):
                delattr(ifcopenshell, "schema_identifier")
            if had_ifc_version:
                arch_grp.SetInt("IfcVersion", old_ifc_version)
            else:
                arch_grp.RemInt("IfcVersion")
            if had_default_export:
                bim_grp.SetString("DefaultIfcExportVersion", old_default_export)
            else:
                bim_grp.RemString("DefaultIfcExportVersion")

    @unittest.skipUnless(_HAS_IFCOPENSHELL, "ifcopenshell not available")
    def test_ifc_version_preference_native_project_and_save(self):
        """NativeIFC project creation, locked conversion, and save honor Mod/Arch IfcVersion."""
        arch_grp = App.ParamGet("User parameter:BaseApp/Preferences/Mod/Arch")
        doc_grp = App.ParamGet("User parameter:BaseApp/Preferences/Document")
        had_ifc_version = arch_grp.GetInt("IfcVersion", -999) != -999
        old_ifc_version = params.get_param_arch("IfcVersion")
        had_author = doc_grp.GetString("prefAuthor", "__ABSENT__") != "__ABSENT__"
        old_author = doc_grp.GetString("prefAuthor", "")
        had_company = doc_grp.GetString("prefCompany", "__ABSENT__") != "__ABSENT__"
        old_company = doc_grp.GetString("prefCompany", "")
        locked_doc = None

        try:
            params.set_param_arch("IfcVersion", 1)  # IFC2X3

            # All author/company combinations must produce a valid IFC2X3 file with owner history.
            for author, company in (
                ("", ""),
                ("Alice <alice@example.com>", ""),
                ("", "Acme Corp"),
                ("Alice", "Acme Corp"),
            ):
                doc_grp.SetString("prefAuthor", author)
                doc_grp.SetString("prefCompany", company)
                ifc_file = ifc_tools.create_ifcfile()
                self.assertEqual(ifc_tools.ifc_schema_name(ifc_file), "IFC2X3")
                projects = ifc_file.by_type("IfcProject")
                self.assertEqual(len(projects), 1)
                self.assertIsNotNone(projects[0].OwnerHistory)

            # Unlocked NativeIFC project object and save_ifc()
            doc_grp.SetString("prefAuthor", "")
            doc_grp.SetString("prefCompany", "")
            project = ifc_tools.create_document_object(self.document, silent=True)
            self.assertEqual(project.Schema, "IFC2X3")
            self.assertEqual(ifc_tools.ifc_schema_name(project.Proxy.ifcfile), "IFC2X3")

            saved_path = self._temp_ifc_path("native_project_ifc2x3.ifc")
            ifc_tools.save_ifc(project, saved_path)
            reopened = ifcopenshell.open(saved_path)
            self.assertEqual(reopened.schema, "IFC2X3")

            # save_ifc() fallback when no ifcfile is attached yet
            dummy = self.document.addObject("App::FeaturePython", "EmptyIfcSave")
            fallback_path = self._temp_ifc_path("native_fallback_ifc2x3.ifc")
            ifc_tools.save_ifc(dummy, fallback_path)
            reopened_fallback = ifcopenshell.open(fallback_path)
            self.assertEqual(reopened_fallback.schema, "IFC2X3")

            # Locked NativeIFC document conversion
            locked_doc = App.newDocument("TestArchIfcLockedIFC2X3")
            ifc_tools.convert_document(locked_doc, silent=True)
            self.assertEqual(locked_doc.Schema, "IFC2X3")
            self.assertEqual(ifc_tools.ifc_schema_name(locked_doc.Proxy.ifcfile), "IFC2X3")
        finally:
            if locked_doc is not None:
                App.closeDocument(locked_doc.Name)
            if had_ifc_version:
                arch_grp.SetInt("IfcVersion", old_ifc_version)
            else:
                arch_grp.RemInt("IfcVersion")
            if had_author:
                doc_grp.SetString("prefAuthor", old_author)
            else:
                doc_grp.RemString("prefAuthor")
            if had_company:
                doc_grp.SetString("prefCompany", old_company)
            else:
                doc_grp.RemString("prefCompany")

    def _export_axis_curves(self, objs, name, schema):
        """Export objs with the given schema and return (file, axis curve items)."""
        prefs = exportIFC.getPreferences()
        prefs["SCHEMA"] = schema
        ifc_path = self._temp_ifc_path(name)
        exportIFC.export(objs, ifc_path, preferences=prefs)
        ifc_file = ifcopenshell.open(ifc_path)
        items = []
        for rep in ifc_file.by_type("IfcShapeRepresentation"):
            if rep.RepresentationIdentifier == "Axis":
                items.extend(rep.Items)
        return ifc_file, items

    def _make_axis_objects(self):
        line = Draft.makeLine(App.Vector(0, 0, 0), App.Vector(2000, 0, 0))
        wall = Arch.makeWall(line, width=200, height=3000)
        beam = Arch.makeStructure(length=2000, width=200, height=300)
        beam.Nodes = [App.Vector(0, 1000, 0), App.Vector(2000, 1000, 0)]
        self.document.recompute()
        return wall, beam

    @unittest.skipUnless(_HAS_IFCOPENSHELL, "ifcopenshell not available")
    def test_export_ifc2x3_axis_curves_are_polylines(self):
        """IFC2X3 export of a wall on a line and a beam writes IfcPolyline axes only."""
        wall, beam = self._make_axis_objects()

        ifc_file, items = self._export_axis_curves([wall, beam], "axis_ifc2x3.ifc", "IFC2X3")

        self.assertEqual(ifc_file.schema, "IFC2X3")
        self.assertEqual(len(ifc_file.by_type("IfcWall")) + len(ifc_file.by_type("IfcBeam")), 2)
        self.assertGreaterEqual(len(items), 2)
        for item in items:
            self.assertTrue(item.is_a("IfcPolyline"), item.is_a())
            self.assertEqual(len(item.Points), 2)
            self.assertEqual(len(item.Points[0].Coordinates), 3)

    @unittest.skipUnless(_HAS_IFCOPENSHELL, "ifcopenshell not available")
    def test_export_ifc4_axis_curves_stay_indexed_poly_curves(self):
        """IFC4 export keeps writing IfcIndexedPolyCurve for axis curves."""
        wall, beam = self._make_axis_objects()

        ifc_file, items = self._export_axis_curves([wall, beam], "axis_ifc4.ifc", "IFC4")

        self.assertEqual(ifc_file.schema, "IFC4")
        self.assertGreaterEqual(len(items), 2)
        for item in items:
            self.assertTrue(item.is_a("IfcIndexedPolyCurve"), item.is_a())
        self.assertEqual(ifc_file.by_type("IfcPolyline"), [])

    @unittest.skipUnless(_HAS_IFCOPENSHELL, "ifcopenshell not available")
    def test_create_curve_closed_wire_ifc2x3_repeats_first_point(self):
        """A closed 2D wire becomes a closed IfcPolyline under IFC2X3."""
        import Part

        wire = Part.makePolygon(
            [App.Vector(0, 0, 0), App.Vector(1, 0, 0), App.Vector(1, 1, 0), App.Vector(0, 0, 0)]
        )
        ifc2 = ifcopenshell.file(schema="IFC2X3")
        curve2 = exportIFC.createCurve(ifc2, wire)
        self.assertTrue(curve2.is_a("IfcPolyline"))
        self.assertEqual(len(curve2.Points), 4)
        self.assertEqual(curve2.Points[0].Coordinates, curve2.Points[-1].Coordinates)

        ifc4 = ifcopenshell.file(schema="IFC4")
        curve4 = exportIFC.createCurve(ifc4, wire)
        self.assertTrue(curve4.is_a("IfcIndexedPolyCurve"))

    @unittest.skipUnless(_HAS_IFCOPENSHELL, "ifcopenshell not available")
    def test_export_pipe_switched_to_ifc2x3_uses_proxy(self):
        """A pipe created for IFC4 exports as IfcBuildingElementProxy in IFC2X3."""
        arch_grp = App.ParamGet("User parameter:BaseApp/Preferences/Mod/Arch")
        had_ifc_version = arch_grp.GetInt("IfcVersion", -999) != -999
        old_ifc_version = params.get_param_arch("IfcVersion")

        try:
            params.set_param_arch("IfcVersion", 1)  # IFC2X3
            pipe = Arch.makePipe(diameter=200, length=1000, name="IFC2X3Pipe")
            # A pipe created while IFC4 was active has IfcType "Pipe Segment".
            pipe.IfcType = "Pipe Segment"
            self.document.recompute()

            ifc_path = self._temp_ifc_path("pipe_ifc2x3.ifc")
            exportIFC.export([pipe], ifc_path)
            exported_file = ifcopenshell.open(ifc_path)
            self.assertEqual(exported_file.schema, "IFC2X3")
            proxies = exported_file.by_type("IfcBuildingElementProxy")
            self.assertEqual([proxy.Name for proxy in proxies], [pipe.Label])

            product = exportIFC.createProduct(
                exported_file,
                pipe,
                "IfcPipeSegment",
                ifcopenshell.guid.new(),
                exported_file.by_type("IfcOwnerHistory")[0],
                pipe.Label,
                "",
                None,
                None,
                exportIFC.getPreferences(),
            )
            self.assertTrue(product.is_a("IfcBuildingElementProxy"))
        finally:
            if had_ifc_version:
                arch_grp.SetInt("IfcVersion", old_ifc_version)
            else:
                arch_grp.RemInt("IfcVersion")

    @unittest.skipUnless(_HAS_IFCOPENSHELL, "ifcopenshell not available")
    def test_lock_ifc4x3_project_with_loose_objects_uses_ifc4_products(self):
        """Locking an IFC4X3 project with loose objects falls back to the IFC4 products table."""
        from nativeifc import ifc_status

        ifc_file = ifcopenshell.api.run("project.create_file", version="IFC4X3")
        ifcopenshell.api.run(
            "root.create_entity", ifc_file, ifc_class="IfcProject", name="IFC4X3Project"
        )
        ifc_path = self._temp_ifc_path("ifc4x3_project.ifc")
        ifc_file.write(ifc_path)

        project = ifc_tools.create_document_object(self.document, filename=ifc_path, silent=True)
        schema = ifc_tools.ifc_schema_name(project.Proxy.ifcfile)
        self.assertTrue(schema.startswith("IFC4X3"), schema)
        loose = Arch.makeWall(None, length=1000, width=200, height=3000, name="LooseWall")
        loose_label = loose.Label
        self.document.recompute()

        ifc_status.lock_document()

        self.assertEqual(self.document.Schema, schema)
        locked_file = self.document.Proxy.ifcfile
        self.assertEqual(ifc_tools.ifc_schema_name(locked_file), schema)
        walls = locked_file.by_type("IfcWall")
        self.assertEqual([wall.Name for wall in walls], [loose_label])
        if App.GuiUp:
            styled_items = locked_file.by_type("IfcStyledItem")
            self.assertTrue(styled_items)
            self.assertTrue(
                any(style.is_a("IfcSurfaceStyle") for item in styled_items for style in item.Styles)
            )

    def _check_imported_wall(self):
        walls = [o for o in self.document.Objects if o.Label == "TestWall"]
        self.assertEqual(len(walls), 1, "the IFC wall was not imported")
        self.assertFalse(walls[0].Shape.isNull())
        self.assertAlmostEqual(walls[0].Shape.Volume, 5000 * 3000 * 200, delta=1)

    @unittest.skipUnless(_HAS_IFCOPENSHELL, "ifcopenshell not available")
    def test_legacy_import_multicore(self):
        """The legacy (non-native) IFC importer must work with IfcOpenShell 0.8.
        https://github.com/FreeCAD/FreeCAD/issues/33854"""
        from importers import importIFC, importIFCHelper

        model, _ = _make_wall_file()
        path = self._temp_ifc_path("legacy_import.ifc")
        model.write(path)
        prefs = importIFCHelper.getPreferences()
        importIFC.insert(path, self.document.Name, preferences=prefs)
        self._check_imported_wall()

    @unittest.skipUnless(_HAS_IFCOPENSHELL, "ifcopenshell not available")
    def test_legacy_import_singlecore(self):
        """Same as above, through the single-core code path of importIFC.insert.
        https://github.com/FreeCAD/FreeCAD/issues/33854"""
        from importers import importIFC, importIFCHelper

        model, _ = _make_wall_file()
        prefs = importIFCHelper.getPreferences()
        importIFC.insert(model, self.document.Name, preferences=prefs)
        self._check_imported_wall()
