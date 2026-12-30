# SPDX-License-Identifier: MPL-2.0
#
# .NET ActiveX host targets. CMake builds the native dependencies separately.

if(NOT TARGET MapWinGIS.ActiveX)
    message(STATUS
        "Skipping ActiveX test-host targets: the MapWinGIS.ActiveX target was not built.")
    return()
endif()

find_program(MWG_DOTNET_EXECUTABLE NAMES dotnet)
if(NOT MWG_DOTNET_EXECUTABLE)
    message(WARNING
        "Skipping ActiveX test-host targets: the .NET SDK (dotnet) was not found.")
    return()
endif()

set(_mwg_host_project "${CMAKE_CURRENT_SOURCE_DIR}/ActiveXTestHost/ActiveXTestHost.csproj")
set(_mwg_host_launcher "${CMAKE_CURRENT_SOURCE_DIR}/ActiveXTestHost/Run-ActiveXTestHost.ps1")

add_custom_target(build_activex_host
    COMMAND "${MWG_DOTNET_EXECUTABLE}" build "${_mwg_host_project}"
        --configuration "$<CONFIG>"
        "-p:Platform=${MWG_PLATFORM}"
        "-p:OutputPath=${MWG_RUNTIME_DIR}/"
        -p:MwgCMakeBuild=true
        -p:BuildProjectReferences=false
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/ActiveXTestHost"
    USES_TERMINAL
    VERBATIM
)
add_dependencies(build_activex_host MapWinGIS.ActiveX MapWinGIS.RuntimeData)
if(TARGET build_mapwingis_controls)
    add_dependencies(build_activex_host build_mapwingis_controls)
endif()

find_program(MWG_PWSH_EXECUTABLE NAMES pwsh)
if(MWG_PWSH_EXECUTABLE)
    add_custom_target(run_activex_host
        COMMAND "${MWG_PWSH_EXECUTABLE}" -NoProfile -File "${_mwg_host_launcher}"
            -Configuration "$<CONFIG>"
            -Platform "${MWG_PLATFORM}"
            -BinDirectory "${MWG_RUNTIME_DIR}"
        USES_TERMINAL
        VERBATIM
    )
    add_dependencies(run_activex_host build_activex_host)

    add_custom_target(run_activex_host_automated
        COMMAND "${MWG_PWSH_EXECUTABLE}" -NoProfile -File "${_mwg_host_launcher}"
            -Configuration "$<CONFIG>"
            -Platform "${MWG_PLATFORM}"
            -BinDirectory "${MWG_RUNTIME_DIR}"
            -Automated
        USES_TERMINAL
        VERBATIM
    )
    add_dependencies(run_activex_host_automated build_activex_host)
else()
    message(STATUS
        "Skipping ActiveX test-host run targets: PowerShell 7 (pwsh) was not found.")
endif()
