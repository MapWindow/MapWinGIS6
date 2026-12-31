# SPDX-License-Identifier: MPL-2.0
#
# Native GoogleTest suite for the Core API.

find_package(GDAL CONFIG REQUIRED)
find_package(GTest CONFIG REQUIRED)
include(GoogleTest)

# vcpkg marks GoogleTest headers as system, conflicting with /external:W4.
set_property(TARGET GTest::gtest PROPERTY INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "")

set(MWG_CORE_TEST_HEADERS
    TestData.h
)

set(MWG_CORE_TEST_SOURCES
    CategoryTests.cpp
    GdalAlgorithmRunnerTests.cpp
    GdalEnvironmentTests.cpp
    GdalModernCapabilitiesTests.cpp
    GdalRuntimeTests.cpp
    GdalTypedOptionsTests.cpp
    GdalUtilsTests.cpp
    Main.cpp
    MapRenderSceneTests.cpp
    MapTests.cpp
    MapViewTests.cpp
    PerformanceDiagnosticsTests.cpp
    PolygonTriangulationTests.cpp
    ProjectionTests.cpp
    TestData.cpp
    TileCacheTests.cpp
    TileLayerTests.cpp
    TileManagerTests.cpp
    TileProviderTests.cpp
    VectorDatasetTests.cpp
    VectorLayerTests.cpp
    VectorRenderSceneTests.cpp
    ViewportTests.cpp
)

add_executable(MapWinGIS.Core.Tests)
target_sources(MapWinGIS.Core.Tests PRIVATE
    ${MWG_CORE_TEST_HEADERS}
    ${MWG_CORE_TEST_SOURCES}
)
source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}" FILES
    ${MWG_CORE_TEST_HEADERS}
    ${MWG_CORE_TEST_SOURCES}
)

target_link_libraries(MapWinGIS.Core.Tests PRIVATE
    MapWinGIS::Core
    GDAL::GDAL
    GTest::gtest
)

if("full-drivers" IN_LIST VCPKG_MANIFEST_FEATURES)
    target_compile_definitions(MapWinGIS.Core.Tests PRIVATE MWG_TEST_FULL_DRIVERS)
endif()

mwg_apply_common_options(MapWinGIS.Core.Tests)
target_include_directories(MapWinGIS.Core.Tests PRIVATE
    "${PROJECT_SOURCE_DIR}/src/MapWinGIS.Core/src")
target_link_options(MapWinGIS.Core.Tests PRIVATE /SUBSYSTEM:CONSOLE)
set_target_properties(MapWinGIS.Core.Tests PROPERTIES FOLDER "tests")

add_dependencies(MapWinGIS.Core.Tests MapWinGIS.RuntimeData)
mwg_deploy_runtime_dlls(MapWinGIS.Core.Tests)

file(MAKE_DIRECTORY "${PROJECT_BINARY_DIR}/test-results")
gtest_discover_tests(MapWinGIS.Core.Tests
    DISCOVERY_MODE PRE_TEST
    DISCOVERY_TIMEOUT 120
    WORKING_DIRECTORY "${MWG_RUNTIME_DIR}"
    XML_OUTPUT_DIR "${PROJECT_BINARY_DIR}/test-results"
)


# First-call initialization needs a fresh process because GDAL's error handler
# and data paths are process-wide and GdalEnvironment initializes only once.
add_executable(MapWinGIS.Core.GdalInitialization.Tests
    GdalInitializationTests.cpp
    Main.cpp
)
target_link_libraries(MapWinGIS.Core.GdalInitialization.Tests PRIVATE
    MapWinGIS::Core
    GDAL::GDAL
    GTest::gtest
)
mwg_apply_common_options(MapWinGIS.Core.GdalInitialization.Tests)
target_link_options(MapWinGIS.Core.GdalInitialization.Tests PRIVATE /SUBSYSTEM:CONSOLE)
set_target_properties(MapWinGIS.Core.GdalInitialization.Tests PROPERTIES FOLDER "tests")
mwg_deploy_runtime_dlls(MapWinGIS.Core.GdalInitialization.Tests)
gtest_discover_tests(MapWinGIS.Core.GdalInitialization.Tests
    DISCOVERY_MODE PRE_TEST
    DISCOVERY_TIMEOUT 120
    WORKING_DIRECTORY "${MWG_RUNTIME_DIR}"
    XML_OUTPUT_DIR "${PROJECT_BINARY_DIR}/test-results"
)
