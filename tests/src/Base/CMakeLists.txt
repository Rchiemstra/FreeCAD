set(FASTSIGNALS_UNIT_TEST_DIR "${CMAKE_SOURCE_DIR}/src/3rdParty/FastSignals/tests/libfastsignals_unit_tests")
add_executable(FastSignals_tests_run
    "${FASTSIGNALS_UNIT_TEST_DIR}/bind_weak_tests.cpp"
    "${FASTSIGNALS_UNIT_TEST_DIR}/Function_tests.cpp"
    "${FASTSIGNALS_UNIT_TEST_DIR}/signal_tests.cpp"
)
target_include_directories(FastSignals_tests_run PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/FastSignalsCatch2"
)
target_link_libraries(FastSignals_tests_run PRIVATE
    GTest::gmock_main
    libfastsignals
)
set_source_files_properties(
    "${FASTSIGNALS_UNIT_TEST_DIR}/bind_weak_tests.cpp"
    PROPERTIES COMPILE_DEFINITIONS "FASTSIGNALS_TEST_SUITE=FastSignalsBindWeak"
)
set_source_files_properties(
    "${FASTSIGNALS_UNIT_TEST_DIR}/Function_tests.cpp"
    PROPERTIES COMPILE_DEFINITIONS "FASTSIGNALS_TEST_SUITE=FastSignalsFunction"
)
set_source_files_properties(
    "${FASTSIGNALS_UNIT_TEST_DIR}/signal_tests.cpp"
    PROPERTIES COMPILE_DEFINITIONS "FASTSIGNALS_TEST_SUITE=FastSignalsSignal"
)

add_executable(Base_tests_run
        Axis.cpp
        Base64.cpp
        ByteBuffer.cpp
        Bitmask.cpp
        BoundBox.cpp
        Builder3D.cpp
        Color.cpp
        Console.cpp
        CoordinateSystem.cpp
        CrashReporter_tests.cpp
        DualNumber.cpp
        DualQuaternion.cpp
        Exception.cpp
        FileLock.cpp
        Factory.cpp
        FileInfo.cpp
        InputSource.cpp
        Interpreter.cpp
        Handle.cpp
        Interpreter.cpp
        Matrix.cpp
        NumericFormatting.cpp
        NumericInput.cpp
        OkLch.cpp
        Parameter.cpp
        ParameterObserver.cpp
        Placement.cpp
        Persistence.cpp
        PyException.cpp
        Quantity.cpp
        Reader.cpp
        Rotation.cpp
        SchemaTests.cpp
        ServiceProvider.cpp
        Sha1.cpp
        Stream.cpp
        StringUtils.cpp
        TimeInfo.cpp
        Tools.cpp
        Tools2D.cpp
        Tools3D.cpp
        Translation.cpp
        Translate.cpp
        UnlimitedUnsigned.cpp
        UniqueNameManager.cpp
        Unit.cpp
        UnitsApi.cpp
        Uuid.cpp
        UnitsSchemaFormat.cpp
        Vector3D.cpp
        ViewProj.cpp
        Writer.cpp
        XMLParser.cpp
        XMLTools.cpp
)

setup_qt_test(InventorBuilder)

target_link_libraries(Base_tests_run PRIVATE
    GTest::gmock_main
    FreeCADApp
    ${Python3_LIBRARIES}
    ICU::uc ICU::i18n
)

# The FileInfo tests create an AF_UNIX socket, which needs Winsock on Windows.
if(WIN32)
    target_link_libraries(Base_tests_run PRIVATE ws2_32)
endif()

# CrashReporter_tests decides what the Reader inside FreeCADBase is capable of from this define,
# so the two targets have to agree on it. FreeCADBase sets it PRIVATE, which does not propagate.
if(cpptrace_FOUND)
    target_compile_definitions(Base_tests_run PRIVATE FC_HAVE_CPPTRACE)
endif()
