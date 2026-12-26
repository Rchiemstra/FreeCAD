# SPDX-License-Identifier: LGPL-2.1-or-later

add_executable(Part_tests_run
        Attacher.cpp
        AttachExtension.cpp
        BRepMesh.cpp
        BooleanParallel.cpp
        CollaborativeBooleanOperation.cpp
        CollaborativeBooleanPreparation.cpp
        CollaborativeSweepFilletOperations.cpp
        BSplineCurveBiArcs.cpp
        FaceMakerBullseye.cpp
        FaceMakerUnified.cpp
        FeatureChamfer.cpp
        FeatureCompound.cpp
        FeatureExtrusion.cpp
        FeatureFillet.cpp
        FeatureMirroring.cpp
        FeatureOffset.cpp
        FeaturePartBoolean.cpp
        FeaturePartCommon.cpp
        FeaturePartCut.cpp
        FeaturePartFuse.cpp
        FeatureRevolution.cpp
        FuzzyBoolean.cpp
        Geometry.cpp
        InterferenceDetection.cpp
        LinkArrayPolar.cpp
        ModelRefine.cpp
        PartFeature.cpp
        PartFeatures.cpp
        PartTestHelpers.cpp
        PreviewExtension.cpp
        PropertyLinkElementReferences.cpp
        PropertyTopoShape.cpp
        ShapeCacheIsolatedRecompute.cpp
        SignalHandlerRestore.cpp
        SignalException.cpp
        Tools.cpp
        TopoDS_Shape.cpp
        TopoShape.cpp
        TopoShapeCache.cpp
        TopoShapeExpansion.cpp
        TopoShapeMakeElementRefine.cpp
        TopoShapeMakeShapeWithElementMap.cpp
        TopoShapeMapper.cpp
        TopoShapeMakeShape.cpp
        WireJoiner.cpp
)

set(PartTestData_Files
        brepfiles/countersink_cone.brep
        brepfiles/cylinder1.brep
        brepfiles/helix1.brep
        brepfiles/interference25158-body.brep
        brepfiles/interference25158-tool.brep
        brepfiles/unorientableSolid.brep
)

ADD_CUSTOM_TARGET(PartTestData ALL
        SOURCES ${PartTestData_Files}
)

fc_target_copy_resource(PartTestData
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_BINARY_DIR}/tests
        ${PartTestData_Files})
