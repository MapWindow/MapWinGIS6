# SPDX-License-Identifier: MPL-2.0

if(NOT TARGET MapWinGIS.ActiveX)
    message(STATUS
        "Skipping MapWinGIS.Controls: the MapWinGIS.ActiveX target was not built.")
    return()
endif()

find_program(MWG_DOTNET_EXECUTABLE NAMES dotnet)
if(NOT MWG_DOTNET_EXECUTABLE)
    message(WARNING
        "Skipping MapWinGIS.Controls: the .NET SDK (dotnet) was not found.")
    return()
endif()

set(_mwg_controls_project
    "${CMAKE_CURRENT_SOURCE_DIR}/MapWinGIS.Controls/MapWinGIS.Controls.csproj")

add_custom_target(build_mapwingis_controls ALL
    COMMAND "${MWG_DOTNET_EXECUTABLE}" build "${_mwg_controls_project}"
        --configuration "$<CONFIG>"
        "-p:Platform=${MWG_PLATFORM}"
        "-p:OutputPath=${MWG_RUNTIME_DIR}/"
        -p:MwgCMakeBuild=true
        -p:BuildProjectReferences=false
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/MapWinGIS.Controls"
    USES_TERMINAL
    VERBATIM
)
add_dependencies(
    build_mapwingis_controls
    MapWinGIS.ActiveX
    MapWinGIS.RuntimeData
)
