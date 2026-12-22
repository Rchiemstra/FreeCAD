# Some resources
# https://github.com/dev-cafe/cmake-cookbook
# https://cmake.org/cmake/help/v3.8/manual/cmake-compile-features.7.html

function(_freecad_find_conda_prefix_above _path _out_var)
    set(${_out_var} "" PARENT_SCOPE)
    set(_current "${_path}")
    if(NOT IS_DIRECTORY "${_current}")
        get_filename_component(_current "${_current}" DIRECTORY)
    endif()
    while(_current)
        if(IS_DIRECTORY "${_current}/conda-meta")
            if(EXISTS "${_current}/lib/libstdc++.so")
                set(${_out_var} "${_current}" PARENT_SCOPE)
            endif()
            return()
        endif()
        get_filename_component(_parent "${_current}" DIRECTORY)
        if(_parent STREQUAL _current)
            break()
        endif()
        set(_current "${_parent}")
    endwhile()
endfunction()

function(_freecad_find_conda_cxx_runtime_prefix _path _out_var)
    set(${_out_var} "" PARENT_SCOPE)
    if(NOT _path OR NOT EXISTS "${_path}")
        return()
    endif()
    get_filename_component(_abs "${_path}" ABSOLUTE)
    _freecad_find_conda_prefix_above("${_abs}" _found)
    if(NOT _found)
        get_filename_component(_real "${_path}" REALPATH)
        if(_real AND NOT _real STREQUAL _abs)
            _freecad_find_conda_prefix_above("${_real}" _found)
        endif()
    endif()
    set(${_out_var} "${_found}" PARENT_SCOPE)
endfunction()

function(freecad_prefer_conda_cxx_runtime)
    if(NOT (CMAKE_SYSTEM_NAME STREQUAL "Linux"
            AND (CMAKE_COMPILER_IS_GNUCXX OR CMAKE_COMPILER_IS_CLANGXX
                 OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")))
        return()
    endif()

    set(_candidates "")

    # Prefer the dependency/target Conda prefix (e.g. Qt6 or CMAKE_PREFIX_PATH)
    # over the compiler's own prefix so wrapped, symlinked, split build/host, or
    # host compilers select the C++ runtime matching Qt and other Conda libraries.
    if(TARGET Qt6::Core)
        get_target_property(_qt_imported Qt6::Core IMPORTED)
        if(_qt_imported)
            get_target_property(_qt_loc Qt6::Core IMPORTED_LOCATION)
            if(_qt_loc)
                list(APPEND _candidates "${_qt_loc}")
            endif()
            get_target_property(_qt_configs Qt6::Core IMPORTED_CONFIGURATIONS)
            if(_qt_configs)
                foreach(_cfg IN LISTS _qt_configs)
                    get_target_property(_qt_cfg_loc Qt6::Core IMPORTED_LOCATION_${_cfg})
                    if(_qt_cfg_loc)
                        list(APPEND _candidates "${_qt_cfg_loc}")
                    endif()
                endforeach()
            endif()
        endif()
    endif()

    foreach(_var IN ITEMS Qt6Core_DIR Qt6_DIR QT_HOST_PATH)
        if(${_var})
            list(APPEND _candidates "${${_var}}")
        endif()
    endforeach()

    if(CMAKE_PREFIX_PATH)
        list(APPEND _candidates ${CMAKE_PREFIX_PATH})
    endif()
    if(DEFINED ENV{CMAKE_PREFIX_PATH} AND NOT "$ENV{CMAKE_PREFIX_PATH}" STREQUAL "")
        string(REPLACE ":" ";" _env_prefix_path "$ENV{CMAKE_PREFIX_PATH}")
        list(APPEND _candidates ${_env_prefix_path})
    endif()
    if(BUILD_WITH_CONDA AND DEFINED ENV{CONDA_PREFIX} AND NOT "$ENV{CONDA_PREFIX}" STREQUAL "")
        list(APPEND _candidates "$ENV{CONDA_PREFIX}")
    endif()

    if(CMAKE_CXX_COMPILER)
        list(APPEND _candidates "${CMAKE_CXX_COMPILER}")
    endif()
    if(CMAKE_CXX_COMPILER_ARG1)
        string(STRIP "${CMAKE_CXX_COMPILER_ARG1}" _compiler_arg1)
        if(_compiler_arg1 AND NOT _compiler_arg1 MATCHES "^-")
            list(APPEND _candidates "${_compiler_arg1}")
        endif()
    endif()
    if(CMAKE_CXX_IMPLICIT_LINK_DIRECTORIES)
        list(APPEND _candidates ${CMAKE_CXX_IMPLICIT_LINK_DIRECTORIES})
    endif()

    set(_conda_prefix "")
    foreach(_candidate IN LISTS _candidates)
        _freecad_find_conda_cxx_runtime_prefix("${_candidate}" _conda_prefix)
        if(_conda_prefix)
            break()
        endif()
    endforeach()

    if(NOT _conda_prefix)
        return()
    endif()

    set(_conda_lib "${_conda_prefix}/lib")
    get_filename_component(_conda_lib_real "${_conda_lib}" REALPATH)
    get_property(_added_real_dirs DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        PROPERTY _FREECAD_CONDA_CXX_RUNTIME_LINK_DIRS)
    if(_conda_lib_real IN_LIST _added_real_dirs)
        return()
    endif()

    # Conda dependencies can require a newer runtime than the compiler's
    # private GCC copy. Search the environment runtime before that copy.
    set(_link_flag "-L${_conda_lib}")
    get_directory_property(_existing_link_options LINK_OPTIONS)
    if(_existing_link_options)
        list(REMOVE_ITEM _existing_link_options "${_link_flag}")
        list(PREPEND _existing_link_options "${_link_flag}")
        set_directory_properties(PROPERTIES LINK_OPTIONS "${_existing_link_options}")
    else()
        add_link_options("${_link_flag}")
    endif()
    set_property(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" APPEND
        PROPERTY _FREECAD_CONDA_CXX_RUNTIME_LINK_DIRS "${_conda_lib_real}")
endfunction()

macro(CompilerChecksAndSetups)
    if (${CMAKE_CXX_COMPILER_ID} MATCHES "Clang")
        set(CMAKE_COMPILER_IS_CLANGXX TRUE)
    endif (${CMAKE_CXX_COMPILER_ID} MATCHES "Clang")

    freecad_prefer_conda_cxx_runtime()

    # ================================================================================

    # Use a heuristic of 1 GiB of RAM needed per compiler job and limit to
    # a single link job. Modern linkers are multithreaded and running them concurrently
    # can exhaust resources.
    cmake_host_system_information(RESULT avail_mem_MiB QUERY TOTAL_PHYSICAL_MEMORY)
    math(EXPR max_compile_procs "${avail_mem_MiB} / 1024")
    set_property(GLOBAL PROPERTY JOB_POOLS compile_jobs=${max_compile_procs} link_jobs=1)

    # Allow developers to use Boost < 1.74
    if (NOT BOOST_MIN_VERSION)
        set(BOOST_MIN_VERSION 1.74)
    endif()

    # For older cmake versions the variable 'CMAKE_CXX_COMPILER_VERSION' is missing
    if(CMAKE_COMPILER_IS_GNUCXX AND NOT CMAKE_CXX_COMPILER_VERSION)
        execute_process(COMMAND ${CMAKE_C_COMPILER} -dumpversion
                        OUTPUT_VARIABLE CMAKE_CXX_COMPILER_VERSION)
    endif(CMAKE_COMPILER_IS_GNUCXX AND NOT CMAKE_CXX_COMPILER_VERSION)

    # Enabled C++23 for Freecad 26.3 and later
    add_definitions(-DMINIMUM_CPLUSPLUS_VERSION=202302L)

    if (CMAKE_COMPILER_IS_GNUCXX AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 13.3)
        message(FATAL_ERROR "FreeCAD 26.3 and later requires C++23.  G++ must be 13.3 or later, the used version is ${CMAKE_CXX_COMPILER_VERSION}")
    elseif(CMAKE_COMPILER_IS_CLANGXX AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 18.0)
        message(FATAL_ERROR "FreeCAD 26.3 and later requires C++23.  Clang must be 18.0 or later, the used version is ${CMAKE_CXX_COMPILER_VERSION}")
    endif()

    set(CMAKE_CXX_STANDARD 23)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)

    # Log the compiler and version
    message(STATUS "Compiler: ${CMAKE_CXX_COMPILER_ID}, version: ${CMAKE_CXX_COMPILER_VERSION}")

    if(CMAKE_COMPILER_IS_GNUCXX OR CMAKE_COMPILER_IS_CLANGXX)
        include(${CMAKE_SOURCE_DIR}/cMake/ConfigureChecks.cmake)
        configure_file(${CMAKE_SOURCE_DIR}/src/config.h.cmake ${CMAKE_CURRENT_BINARY_DIR}/config.h)
        add_definitions(-DHAVE_CONFIG_H)

        set(CMAKE_CXX_FLAGS "-fdiagnostics-color ${CMAKE_CXX_FLAGS}")

        # For now only set pedantic option for clang
        if(CMAKE_COMPILER_IS_CLANGXX)
            set(CMAKE_CXX_FLAGS "-Wall -Wextra -Wpedantic -Wno-write-strings ${CMAKE_CXX_FLAGS}")
        else()
            set(CMAKE_CXX_FLAGS "-Wall -Wextra -Wno-write-strings ${CMAKE_CXX_FLAGS}")
        endif()
        include_directories(${CMAKE_CURRENT_BINARY_DIR})

        # get linker errors as soon as possible and not at runtime e.g. for modules
        if(BUILD_DYNAMIC_LINK_PYTHON)
            if(${CMAKE_SYSTEM_NAME} MATCHES "Darwin")
                set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -Wl,-undefined,error")
            elseif(UNIX)
                set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -Wl,--no-undefined")
            endif()
        else(BUILD_DYNAMIC_LINK_PYTHON)
            if(CMAKE_COMPILER_IS_CLANGXX)
                if(APPLE)
                    set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -Wl,-undefined,dynamic_lookup")
                elseif(UNIX)
                    set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -Wl,--undefined,dynamic_lookup")
                endif()
            endif()
        endif(BUILD_DYNAMIC_LINK_PYTHON)

        if(BUILD_USE_LIBCXX)
            set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -stdlib=libc++")
        endif()

        if(BUILD_ENABLE_TIME_TRACE)
            set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -ftime-trace")
            set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -ftime-trace")
        endif()
    endif(CMAKE_COMPILER_IS_GNUCXX OR CMAKE_COMPILER_IS_CLANGXX)

    if(CMAKE_COMPILER_IS_CLANGXX)
        # Disable warning about potentially uninstantiated static members
        # because it leads to a lot of false-positives.
        #
        # https://en.wikipedia.org/wiki/Xcode#Latest_versions
        if (APPLE)
            set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wno-undefined-var-template")
            add_definitions(-DGL_SILENCE_DEPRECATION)
        elseif (UNIX)
            set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wno-undefined-var-template")
        endif()

        # boost.preprocessor 1.74 and earlier turns off variadics for clang regardless of version, even though they
        # work in all versions of clang that we support. Manually force variadic macro support until our oldest
        # supported version of boost is 1.75 or higher.
        add_definitions(-DBOOST_PP_VARIADICS=1)
        message(STATUS "Force BOOST_PP_VARIADICS=1 for clang")
    endif()

    set (COMPILE_DEFINITIONS ${COMPILE_DEFINITIONS} BOOST_NO_CXX98_FUNCTION_BASE)

endmacro(CompilerChecksAndSetups)
