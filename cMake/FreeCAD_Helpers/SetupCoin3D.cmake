macro(SetupCoin3D)
    # -------------------------------- Coin3D --------------------------------

    if (WIN32 AND MINGW)
        find_path(COIN3D_INCLUDE_DIRS Inventor/So.h)
        find_library(COIN3D_LIBRARIES Coin)
    endif ()

    # Try CONFIG mode -- Coin supports very old CMake files, which emits noisy warnings. Silence them.
    set(CMAKE_WARN_DEPRECATED_OLD_STATE ${CMAKE_WARN_DEPRECATED})
    set(CMAKE_WARN_DEPRECATED OFF CACHE BOOL "" FORCE)
    find_package(Coin CONFIG)
    set(CMAKE_WARN_DEPRECATED ${CMAKE_WARN_DEPRECATED_OLD_STATE} CACHE BOOL "" FORCE)
    if (Coin_FOUND)
        set(COIN3D_INCLUDE_DIRS ${Coin_INCLUDE_DIR})
        set(COIN3D_LIBRARIES ${Coin_LIBRARIES})
        set(COIN3D_LIB_DIRS ${Coin_LIB_DIR})
    else ()
        # Try MODULE mode (FindCoin3D.cmake, included by CMake)
        find_package(Coin3D)
        if (NOT COIN3D_FOUND)
            # Ubuntu libcoin-dev often ships coin-config without a CMake package file.
            find_program(COIN_CONFIG_EXECUTABLE coin-config)
            if (COIN_CONFIG_EXECUTABLE)
                execute_process(
                    COMMAND ${COIN_CONFIG_EXECUTABLE} --includedir
                    OUTPUT_VARIABLE _coin_include_dir
                    OUTPUT_STRIP_TRAILING_WHITESPACE
                )
                execute_process(
                    COMMAND ${COIN_CONFIG_EXECUTABLE} --libs
                    OUTPUT_VARIABLE _coin_libs
                    OUTPUT_STRIP_TRAILING_WHITESPACE
                )
                if (_coin_include_dir AND _coin_libs)
                    set(COIN3D_INCLUDE_DIRS "${_coin_include_dir}")
                    set(COIN3D_LIBRARIES "${_coin_libs}")
                    set(COIN3D_FOUND TRUE)
                endif ()
            endif ()
        endif ()
        if (NOT COIN3D_FOUND)
            find_path(COIN3D_INCLUDE_DIRS NAMES Inventor/So.h
                HINTS /usr/include /usr/local/include)
            find_library(COIN3D_LIBRARY NAMES Coin
                HINTS /usr/lib/x86_64-linux-gnu /usr/lib /lib/x86_64-linux-gnu)
            if (COIN3D_INCLUDE_DIRS AND COIN3D_LIBRARY)
                set(COIN3D_LIBRARIES ${COIN3D_LIBRARY})
                set(COIN3D_FOUND TRUE)
            endif ()
        endif ()
        if (NOT COIN3D_FOUND)
            message(FATAL_ERROR "Could not find Coin3D")
        endif ()
        set(COIN3D_INCLUDE_DIRS "${COIN3D_INCLUDE_DIRS}" CACHE PATH "Coin3D include directory" FORCE)
        if (COIN3D_LIBRARIES)
            set(COIN3D_LIBRARIES "${COIN3D_LIBRARIES}" CACHE STRING "Coin3D libraries" FORCE)
        endif ()
    endif ()

    IF (NOT COIN3D_VERSION)
        file(READ "${COIN3D_INCLUDE_DIRS}/Inventor/C/basic.h" _coin3d_basic_h)
        string(REGEX MATCH "define[ \t]+COIN_MAJOR_VERSION[ \t]+([0-9?])" _coin3d_major_version_match "${_coin3d_basic_h}")
        set(COIN3D_MAJOR_VERSION "${CMAKE_MATCH_1}")
        string(REGEX MATCH "define[ \t]+COIN_MINOR_VERSION[ \t]+([0-9?])" _coin3d_minor_version_match "${_coin3d_basic_h}")
        set(COIN3D_MINOR_VERSION "${CMAKE_MATCH_1}")
        string(REGEX MATCH "define[ \t]+COIN_MICRO_VERSION[ \t]+([0-9?]+)" _coin3d_micro_version_match "${_coin3d_basic_h}")
        set(COIN3D_MICRO_VERSION "${CMAKE_MATCH_1}")
        set(COIN3D_VERSION "${COIN3D_MAJOR_VERSION}.${COIN3D_MINOR_VERSION}.${COIN3D_MICRO_VERSION}")
    ENDIF ()
endmacro(SetupCoin3D)

macro(SetupPivy)
    # -------------------------------- Pivy --------------------------------

    IF (FREECAD_CHECK_PIVY) # do not make pivy a host dependency for cross compiling
        IF (NOT PIVY_VERSION)
            message(STATUS "Checking Pivy version by importing it in a Python program...")
            execute_process(
                    COMMAND ${Python3_EXECUTABLE} -c "import pivy as p; print(p.__version__,end='')"
                    OUTPUT_VARIABLE PIVY_VERSION
                    RESULT_VARIABLE RETURN_CODE)
            if (RETURN_CODE EQUAL 0)
                message(STATUS "Found Pivy ${PIVY_VERSION}")
            else ()
                message(FATAL_ERROR "Failed to import Pivy using ${Python3_EXECUTABLE}")
            endif ()
        ENDIF ()

        message(STATUS "Checking Pivy Coin3D version by importing it in a Python program...")
        execute_process(
                COMMAND ${Python3_EXECUTABLE} -c "import pivy as p; print(p.SoDB.getVersion(),end='')"
                OUTPUT_VARIABLE PIVY_COIN_VERSION
                RESULT_VARIABLE RETURN_CODE)
        if (RETURN_CODE EQUAL 0)
            message(STATUS "Found Pivy Coin3D ${PIVY_COIN_VERSION}")
        else ()
            message(FATAL_ERROR "Failed to get Pivy Coin3D version using ${Python3_EXECUTABLE}")
        endif ()

        if (${PIVY_COIN_VERSION} MATCHES "([0-9]+)\\.([0-9]+)\\.([0-9]+)")
            set(PIVY_COIN_MAJOR_VERSION ${CMAKE_MATCH_1})
            set(PIVY_COIN_MINOR_VERSION ${CMAKE_MATCH_2})
            set(PIVY_COIN_MICRO_VERSION ${CMAKE_MATCH_3})
            set(PIVY_COIN_VERSION "${PIVY_COIN_MAJOR_VERSION}.${PIVY_COIN_MINOR_VERSION}.${PIVY_COIN_MICRO_VERSION}")
        else ()
            message(FATAL_ERROR "Failed to match Pivy Coin3D version string output")
        endif ()

        if (NOT (
            (${COIN3D_MAJOR_VERSION} EQUAL ${PIVY_COIN_MAJOR_VERSION}) AND
            (${COIN3D_MINOR_VERSION} EQUAL ${PIVY_COIN_MINOR_VERSION}) AND
            (${COIN3D_MICRO_VERSION} EQUAL ${PIVY_COIN_MICRO_VERSION})))
            message(FATAL_ERROR "Coin3D version ${COIN3D_VERSION} mismatches Pivy Coin3D ${PIVY_COIN_VERSION}.")
        endif ()
    endif(FREECAD_CHECK_PIVY)
endmacro(SetupPivy)

macro(SetupBundledCoinPivy)
    if (NOT EXISTS "${CMAKE_SOURCE_DIR}/src/3rdParty/coin/CMakeLists.txt"
        OR NOT EXISTS "${CMAKE_SOURCE_DIR}/src/3rdParty/pivy/CMakeLists.txt")
        message(FATAL_ERROR
            "Bundled Coin/Pivy git submodules are not available. "
            "Please run:\n"
            "  git submodule update --init --recursive"
        )
    endif ()

    # UBSan rejects the SoPath* to SoFullPath* downcast in SoCompactPathList
    # when the path list holds a plain SoPath. The correction lives in the
    # parent repo and is applied here, before Coin is compiled, so a developer
    # configure and every CI build use the same sources. A fresh submodule
    # checkout does not contain the fix; the patch is idempotent.
    set(_freecad_coin_header "${CMAKE_SOURCE_DIR}/src/3rdParty/coin/include/Inventor/SoPath.h")
    set(_freecad_coin_patch "${CMAKE_SOURCE_DIR}/cMake/patches/coin-so-compact-path-list.patch")
    if (NOT EXISTS "${_freecad_coin_patch}")
        message(FATAL_ERROR "Missing bundled Coin SoPath fix: ${_freecad_coin_patch}")
    endif ()
    file(READ "${_freecad_coin_header}" _freecad_coin_header_text)
    if (NOT _freecad_coin_header_text MATCHES "friend class SoCompactPathList")
        find_program(FREECAD_PATCH_EXECUTABLE patch)
        if (NOT FREECAD_PATCH_EXECUTABLE)
            message(FATAL_ERROR
                "Bundled Coin still downcasts SoPath to SoFullPath, and patch(1) "
                "was not found to apply ${_freecad_coin_patch}")
        endif ()
        execute_process(
            COMMAND "${FREECAD_PATCH_EXECUTABLE}" -d "${CMAKE_SOURCE_DIR}/src/3rdParty/coin"
                    -p1 --forward --input "${_freecad_coin_patch}"
            RESULT_VARIABLE _freecad_coin_patch_rc
        )
        if (NOT _freecad_coin_patch_rc EQUAL 0)
            message(FATAL_ERROR "Failed to apply bundled Coin SoPath fix")
        endif ()
        message(STATUS "Applied bundled Coin SoPath downcast fix")
    else ()
        message(STATUS "Bundled Coin SoPath downcast fix already present")
    endif ()

    find_package(EXPAT QUIET)
    if (EXPAT_FOUND)
        if (DEFINED EXPAT_VERSION_STRING AND NOT EXPAT_VERSION_STRING STREQUAL "")
            set(FREECAD_COIN_EXPAT_SOURCE "external (${EXPAT_VERSION_STRING})")
            set(_freecad_coin_expat_message "Bundled Coin will use system Expat ${EXPAT_VERSION_STRING}")
        else ()
            set(FREECAD_COIN_EXPAT_SOURCE "external")
            set(_freecad_coin_expat_message "Bundled Coin will use system Expat")
        endif ()
        message(STATUS "${_freecad_coin_expat_message}")
    else ()
        set(FREECAD_COIN_EXPAT_SOURCE "bundled fallback")
        message(WARNING
            "Bundled Coin could not find a system Expat. "
            "Coin will fall back to its vendored Expat sources. "
            "This can fail on some platforms; install Expat development files "
            "or make Expat discoverable to CMake."
        )
    endif ()

    set(USE_EXTERNAL_EXPAT ON CACHE BOOL "Use system Expat for bundled Coin" FORCE)
    set(FREETYPE_RUNTIME_LINKING OFF CACHE BOOL "Disable FreeType runtime linking for bundled Coin" FORCE)
    set(COIN_BUILD_TESTS OFF CACHE BOOL "Build bundled Coin tests" FORCE)
    set(COIN_INSTALL OFF CACHE BOOL "Disable standalone install rules for bundled Coin" FORCE)
    add_subdirectory("${CMAKE_SOURCE_DIR}/src/3rdParty/coin" "${CMAKE_BINARY_DIR}/src/3rdParty/coin")
    if (NOT DEFINED COIN_VERSION OR COIN_VERSION STREQUAL "")
        message(FATAL_ERROR "Bundled Coin did not define COIN_VERSION")
    endif ()
    set(COIN3D_VERSION "${COIN_VERSION}")
    # Match external Coin usage: FreeCAD targets should treat Coin headers as third-party headers.
    target_include_directories(Coin
        SYSTEM INTERFACE
        "$<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/src/3rdParty/coin/include>"
        "$<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/src/3rdParty/coin/include>"
    )
    if (UNIX AND NOT APPLE)
        # Coin directly loads sibling libraries such as libEGL.  The RUNPATH of
        # a library that loads Coin is not used to resolve Coin's dependencies.
        # Keep the bundled library relocatable in both Pixi and AppImage installs.
        set_property(TARGET Coin PROPERTY INSTALL_RPATH "$ORIGIN")
    endif ()
    install(TARGETS Coin
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR} NAMELINK_SKIP
    )

    set(PIVY_USE_SOQT OFF CACHE BOOL "Build bundled Pivy SoQt bindings" FORCE)
    set(PIVY_PACKAGE_INSTALL_DIR "Mod/pivy"
        CACHE STRING "Install directory for bundled Pivy inside FreeCAD packages" FORCE)
    cmake_path(APPEND CMAKE_INSTALL_PREFIX "${CMAKE_INSTALL_LIBDIR}" OUTPUT_VARIABLE LIBPATH)
    cmake_path(APPEND CMAKE_INSTALL_PREFIX "${PIVY_PACKAGE_INSTALL_DIR}" OUTPUT_VARIABLE PIVYPATH)
    cmake_path(RELATIVE_PATH LIBPATH BASE_DIRECTORY "${PIVYPATH}" OUTPUT_VARIABLE RPATH)
    set(PIVY_MODULE_INSTALL_RPATH "$<IF:$<PLATFORM_ID:Darwin>,@loader_path,$ORIGIN>/${RPATH}"
        CACHE STRING "RUNPATH for bundled Pivy extension modules in FreeCAD packages" FORCE)
    set(PIVY_PACKAGE_OUTPUT_DIR "${PROJECT_BINARY_DIR}/Mod/pivy"
        CACHE PATH "Build-tree output directory for bundled Pivy" FORCE)
    if (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CONFIGURATION_TYPES)
        option(PIVY_GENERATE_PYI "Generate .pyi stubs with mypy.stubgen when available" ON)
        # Suppress only Pivy's shared-output command, without changing the cache.
        function(_freecad_add_multiconfig_pivy)
            set(PIVY_GENERATE_PYI OFF)
            add_subdirectory("${CMAKE_SOURCE_DIR}/src/3rdParty/pivy" "${CMAKE_BINARY_DIR}/src/3rdParty/pivy")
        endfunction()
        _freecad_add_multiconfig_pivy()
        include("${CMAKE_SOURCE_DIR}/cMake/FreeCAD_Helpers/StageBundledPivy.cmake")
        freecad_stage_bundled_pivy(
            "${CMAKE_SOURCE_DIR}/src/3rdParty/pivy/pivy"
            "${PIVY_PACKAGE_OUTPUT_DIR}" "${PROJECT_BINARY_DIR}")
        if (PIVY_GENERATE_PYI)
            find_program(PIVY_STUBGEN_EXECUTABLE NAMES stubgen)
            if (PIVY_STUBGEN_EXECUTABLE)
                get_directory_property(_pivy_python
                    DIRECTORY "${CMAKE_SOURCE_DIR}/src/3rdParty/pivy" DEFINITION Python_EXECUTABLE)
                freecad_generate_bundled_pivy_stubs(
                    "${CMAKE_SOURCE_DIR}/src/3rdParty/pivy" "${PROJECT_BINARY_DIR}"
                    "${_pivy_python}" "${PIVY_STUBGEN_EXECUTABLE}" "${PIVY_PACKAGE_INSTALL_DIR}")
            else ()
                message(WARNING "stubgen is not available; Pivy .pyi stubs will not be generated")
            endif ()
        endif ()
    else ()
        add_subdirectory("${CMAKE_SOURCE_DIR}/src/3rdParty/pivy" "${CMAKE_BINARY_DIR}/src/3rdParty/pivy")
    endif ()
    set_property(TARGET pivy_coin PROPERTY INSTALL_REMOVE_ENVIRONMENT_RPATH TRUE)
    if (NOT DEFINED PIVY_VERSION OR PIVY_VERSION STREQUAL "")
        message(FATAL_ERROR "Bundled Pivy did not define PIVY_VERSION")
    endif ()
endmacro(SetupBundledCoinPivy)

macro(SetupCoinPivy)
    if (FREECAD_USE_EXTERNAL_COIN_PIVY)
        set(FREECAD_COIN3D_SOURCE "external")
        set(FREECAD_PIVY_SOURCE "external")
        SetupCoin3D()
        SetupPivy()
    else ()
        set(FREECAD_COIN3D_SOURCE "bundled")
        set(FREECAD_PIVY_SOURCE "bundled")
        SetupBundledCoinPivy()
    endif ()
endmacro(SetupCoinPivy)
