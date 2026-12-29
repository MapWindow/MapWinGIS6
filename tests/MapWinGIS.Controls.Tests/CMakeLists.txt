# SPDX-License-Identifier: MPL-2.0

if(NOT TARGET build_mapwingis_controls)
    return()
endif()

set(_mwg_controls_tests_project
    "${CMAKE_CURRENT_SOURCE_DIR}/MapWinGIS.Controls.Tests.csproj")

add_custom_target(build_mapwingis_controls_tests ALL
    COMMAND "${MWG_DOTNET_EXECUTABLE}" build "${_mwg_controls_tests_project}"
        --configuration "$<CONFIG>"
        "-p:Platform=${MWG_PLATFORM}"
        "-p:OutputPath=${MWG_RUNTIME_DIR}/"
        -p:MwgCMakeBuild=true
        -p:BuildProjectReferences=false
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    USES_TERMINAL
    VERBATIM
)
add_dependencies(
    build_mapwingis_controls_tests
    build_mapwingis_controls
)

add_test(
    NAME MapWinGIS.Controls.Tests
    COMMAND "${MWG_DOTNET_EXECUTABLE}" test "${_mwg_controls_tests_project}"
        --configuration "$<CONFIG>"
        --no-build
        --no-restore
        "-p:Platform=${MWG_PLATFORM}"
        "-p:OutputPath=${MWG_RUNTIME_DIR}/"
        -p:MwgCMakeBuild=true
)
set_tests_properties(
    MapWinGIS.Controls.Tests
    PROPERTIES LABELS "managed"
)
