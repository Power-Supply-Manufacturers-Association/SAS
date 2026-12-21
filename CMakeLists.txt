cmake_minimum_required(VERSION 3.15)
project(SAS LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if (NOT CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()

include(FetchContent)
FetchContent_Declare(json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG tags/v3.11.3)
FetchContent_MakeAvailable(json)

find_program(QUICKTYPE quicktype REQUIRED)
set(SAS_HPP "${CMAKE_CURRENT_BINARY_DIR}/SAS.hpp")
set(PEAS_SCHEMAS "${CMAKE_CURRENT_SOURCE_DIR}/../PEAS/schemas")
# Every schema quicktype reads: SAS.json is the top-level source, the rest are fed with -S. The same
# list is the custom command's DEPENDS, so editing any one of them regenerates SAS.hpp (a file quicktype
# reads but DEPENDS omits leaves the header stale). It is the full transitive $ref closure of SAS.json.
set(SAS_QT_TOP_SCHEMA "${CMAKE_CURRENT_SOURCE_DIR}/schemas/SAS.json")
set(SAS_QT_EXTRA_SCHEMAS
    "${CMAKE_CURRENT_SOURCE_DIR}/schemas/mosfet.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/schemas/diode.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/schemas/igbt.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/schemas/bjt.json"
    # thyristor/jfet/optocoupler are also referenced by designRequirements.json (the
    # thyristorType/channel/outputType anchors -> <kind>.json#/$defs/subType); sourced for the
    # same Windows $id-resolution reason as module.json below.
    "${CMAKE_CURRENT_SOURCE_DIR}/schemas/thyristor.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/schemas/jfet.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/schemas/optocoupler.json"
    # led.json: designRequirements.json anchors its LED emission on led.json#/$defs/emission.
    "${CMAKE_CURRENT_SOURCE_DIR}/schemas/led.json"
    # rfTransistor.json: designRequirements.json anchors allowedStructures / outputPowerKind on
    # rfTransistor.json#/$defs/subType and #/$defs/powerKind (same Windows $id-resolution reason).
    "${CMAKE_CURRENT_SOURCE_DIR}/schemas/rfTransistor.json"
    # module.json is referenced by designRequirements.json (allowedSwitchTechnologies ->
    # module.json#/$defs/switchTechnology); feed it as a source so Windows quicktype resolves
    # the ref by $id (it fails to fetch the relative file $ref on Windows, unlike Linux).
    "${CMAKE_CURRENT_SOURCE_DIR}/schemas/module.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/schemas/inputs.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/schemas/inputs/designRequirements.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/schemas/outputs.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/schemas/utils.json"
    "${PEAS_SCHEMAS}/utils.json"
    "${PEAS_SCHEMAS}/inputs/twoTerminalOperatingPoint.json"
    "${PEAS_SCHEMAS}/inputs/multiPortOperatingPoint.json"
    "${PEAS_SCHEMAS}/inputs/operatingConditions.json"
    "${PEAS_SCHEMAS}/inputs/operatingPointExcitation.json"
    "${PEAS_SCHEMAS}/outputs/outputBase.json"
    "${PEAS_SCHEMAS}/outputs/measurementCondition.json"
    "${PEAS_SCHEMAS}/outputs/insulationCoordination.json")
set(SAS_QT_SOURCE_ARGS "")
foreach(schema IN LISTS SAS_QT_EXTRA_SCHEMAS)
    list(APPEND SAS_QT_SOURCE_ARGS -S "${schema}")
endforeach()
add_custom_command(
    OUTPUT "${SAS_HPP}"
    COMMAND "${QUICKTYPE}" -l c++ -s schema
            "${SAS_QT_TOP_SCHEMA}"
            ${SAS_QT_SOURCE_ARGS}
            -o "${SAS_HPP}"
            --namespace SAS --source-style single-source --type-style pascal-case
            --member-style underscore-case --enumerator-style upper-underscore-case --no-boost
    DEPENDS "${SAS_QT_TOP_SCHEMA}" ${SAS_QT_EXTRA_SCHEMAS}
    COMMENT "Generating SAS.hpp via quicktype"
    VERBATIM)
add_custom_target(sas_generated_header DEPENDS "${SAS_HPP}")

add_library(SAS STATIC src/SasConverter.cpp)
add_dependencies(SAS sas_generated_header)
target_include_directories(SAS PUBLIC
    src
    "${CMAKE_CURRENT_BINARY_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../PEAS/src")
target_link_libraries(SAS PUBLIC nlohmann_json::nlohmann_json)
target_include_directories(SAS PRIVATE "${json_SOURCE_DIR}/include/nlohmann")

if (NOT EMSCRIPTEN)
    option(SAS_BUILD_TESTS "Build SAS unit tests" ON)
    if (SAS_BUILD_TESTS)
        enable_testing()
        FetchContent_Declare(Catch2
            GIT_REPOSITORY https://github.com/catchorg/Catch2.git GIT_TAG v3.8.1)
        FetchContent_MakeAvailable(Catch2)
        # The sibling CIAS library, test-only: the leaves are checked against their real consumer
        # (validate_cias_structure + netlist emission), not just their JSON shape. Same pattern as CTAS.
        if (NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../CIAS/CMakeLists.txt")
            message(FATAL_ERROR "CIAS sibling repo not found next to SAS — the PSMA workspace layout is required for sas_tests")
        endif()
        set(CIAS_BUILD_PYBIND OFF CACHE BOOL "" FORCE)
        set(CIAS_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../CIAS" cias)
        add_executable(sas_tests tests/test_sas.cpp tests/test_diode_card.cpp)
        target_link_libraries(sas_tests PRIVATE SAS CIAS Catch2::Catch2WithMain)
        add_test(NAME sas_tests COMMAND sas_tests)
    endif()

    option(SAS_BUILD_PYBIND "Build the PySAS pybind11 module" ON)
    if (SAS_BUILD_PYBIND)
        FetchContent_Declare(pybind11
            GIT_REPOSITORY https://github.com/pybind/pybind11.git GIT_TAG v2.13.6)
        FetchContent_Declare(pybind11_json
            GIT_REPOSITORY https://github.com/pybind/pybind11_json.git)
        FetchContent_MakeAvailable(pybind11 pybind11_json)
        pybind11_add_module(PySAS src/bindings.cpp)
        add_dependencies(PySAS sas_generated_header)
        target_include_directories(PySAS PRIVATE
            src "${CMAKE_CURRENT_SOURCE_DIR}/../PEAS/src"
            "${pybind11_json_SOURCE_DIR}/include")
        target_link_libraries(PySAS PRIVATE SAS)
    endif()
else()
    add_executable(libSAS src/libSAS.cpp)
    add_dependencies(libSAS sas_generated_header)
    target_include_directories(libSAS PRIVATE
        src "${CMAKE_CURRENT_SOURCE_DIR}/../PEAS/src")
    target_link_libraries(libSAS PRIVATE SAS)
    set_target_properties(libSAS PROPERTIES SUFFIX ".wasm.js")
    target_compile_options(libSAS PRIVATE -fwasm-exceptions)
    target_link_options(libSAS PRIVATE
        -fwasm-exceptions -sWASM=1 -sALLOW_MEMORY_GROWTH -sEXPORT_ES6=1
        -sMODULARIZE=1 -sENVIRONMENT=web,node --bind)
endif()
