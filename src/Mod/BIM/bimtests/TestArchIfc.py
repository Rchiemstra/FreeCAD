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

"""Unit tests for BIM IFC export."""

import math
import os
import shutil
import tempfile
import unittest

import Arch
import FreeCAD as App
from bimtests import TestArchBase

# The IFC exporter needs ifcopenshell, which is an optional dependency
try:
    import ifcopenshell
    from importers import exportIFC

    _HAS_IFCOPENSHELL = True
except ImportError:
    _HAS_IFCOPENSHELL = False


class _SiteProxy:
    """Minimal proxy reporting Draft type 'Site' without ArchSite properties."""

    Type = "Site"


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
