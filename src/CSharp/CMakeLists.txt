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
execute_process(
    COMMAND "${MWG_DOTNET_EXECUTABLE}" --version
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/MapWinGIS.Controls"
    RESULT_VARIABLE _mwg_dotnet_version_result
    OUTPUT_VARIABLE _mwg_dotnet_sdk_version
    ERROR_VARIABLE _mwg_dotnet_version_error
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_STRIP_TRAILING_WHITESPACE
)
if(NOT _mwg_dotnet_version_result EQUAL 0)
    message(WARNING
        "Skipping MapWinGIS.Controls: dotnet did not select a compatible .NET "
        "SDK in ${CMAKE_CURRENT_SOURCE_DIR}/MapWinGIS.Controls."
        "\n${_mwg_dotnet_version_error}")
    return()
endif()

string(REGEX MATCH "^[0-9]+" _mwg_dotnet_sdk_major
    "${_mwg_dotnet_sdk_version}")
if(NOT _mwg_dotnet_sdk_major OR
    _mwg_dotnet_sdk_major VERSION_LESS "10")
    message(WARNING
        "Skipping MapWinGIS.Controls: .NET SDK 10 or later is required; "
        "dotnet selected '${_mwg_dotnet_sdk_version}'.")
    return()
endif()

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
