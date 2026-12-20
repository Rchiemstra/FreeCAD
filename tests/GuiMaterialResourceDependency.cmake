# SPDX-License-Identifier: LGPL-2.1-or-later
cmake_minimum_required(VERSION 3.16)
foreach(resource MaterialLib FluidMaterialLib AppearanceLib PatternLib MachiningLib
                 MaterialTestLib MaterialModelLib)
    if(NOT resource IN_LIST GUI_DEPENDENCIES)
        message(FATAL_ERROR "FreeCADGui is missing the ${resource} resource target")
    endif()
endforeach()
