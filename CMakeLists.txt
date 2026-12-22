cmake_minimum_required(VERSION 3.5)

# Set extension name here
set(TARGET_NAME anofox_similarity)

project(${TARGET_NAME})

set(EXTENSION_NAME ${TARGET_NAME}_extension)
set(LOADABLE_EXTENSION_NAME ${TARGET_NAME}_loadable_extension)

include_directories(src/include)
include_directories(BEFORE compat-anofox/include duckdb-compat/include)

# Detect DuckDB 2.0+ PEG grammar headers from the DuckDB source tree being built
# (never __has_include, which a system DuckDB installation could satisfy).
if(DEFINED DuckDB_SOURCE_DIR)
    set(ANOFOX_SIMILARITY_DUCKDB_SOURCE_DIR "${DuckDB_SOURCE_DIR}")
else()
    set(ANOFOX_SIMILARITY_DUCKDB_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/duckdb")
endif()
if(EXISTS "${ANOFOX_SIMILARITY_DUCKDB_SOURCE_DIR}/src/include/duckdb/parser/grammar_extension.hpp"
   AND EXISTS "${ANOFOX_SIMILARITY_DUCKDB_SOURCE_DIR}/src/include/duckdb/parser/peg/dialect_extension.hpp")
    add_definitions(-DANOFOX_SIMILARITY_HAS_PEG_GRAMMAR=1)
    set_property(GLOBAL PROPERTY ANOFOX_SIMILARITY_HAS_PEG_GRAMMAR 1)
else()
    add_definitions(-DANOFOX_SIMILARITY_HAS_PEG_GRAMMAR=0)
    set_property(GLOBAL PROPERTY ANOFOX_SIMILARITY_HAS_PEG_GRAMMAR 0)
endif()
set_property(GLOBAL PROPERTY ANOFOX_SIMILARITY_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
set_property(GLOBAL PROPERTY ANOFOX_SIMILARITY_DUCKDB_SOURCE_DIR "${ANOFOX_SIMILARITY_DUCKDB_SOURCE_DIR}")

# Optional: Find OpenVINO for textual embeddings support
find_package(OpenVINO QUIET)
if(OpenVINO_FOUND)
    add_compile_definitions(DUCKDB_OPENVINO_AVAILABLE=1)
endif()

find_package(nlohmann_json CONFIG REQUIRED)
# AAS XML reader: tinyxml2, the same library as erpl-odata. AASX packages (zip) use a private
# copy of DuckDB's bundled miniz (src/modules/aas/aasx_miniz.cpp), so no extra dependency.
find_package(tinyxml2 CONFIG REQUIRED)

set(EXTENSION_SOURCES
    src/anofox_similarity_extension.cpp
    src/core/constants.cpp
    src/modules/jaccard_similarity.cpp
    src/modules/similarity_search.cpp
    src/modules/set_measures.cpp
    src/modules/coverage_search.cpp
    src/modules/quantity.cpp
    src/modules/property_tree.cpp
    src/modules/coverage_kernel.cpp
    src/modules/aas/semantic_key.cpp
    src/modules/aas/aas_functions.cpp
    src/modules/aas/aas_model.cpp
    src/modules/aas/aas_values.cpp
    src/modules/aas/aas_json_reader.cpp
    src/modules/aas/aas_xml_reader.cpp
    src/modules/aas/aasx_package.cpp
    src/modules/aas/aasx_miniz.cpp
    src/modules/aas/aas_tree_mapper.cpp
    src/modules/aas/aas_writer.cpp
    src/modules/aas/aas_quality.cpp
    src/modules/pivot_classifier.cpp
    src/modules/vocabulary_review.cpp
    src/modules/evaluation.cpp
    src/modules/recall_accelerators.cpp
    src/modules/entity_clustering.cpp
    src/modules/wl_kernel.cpp
    src/modules/wl_kernel_cpp.cpp
    src/modules/jaccard_cpp.cpp
    src/modules/predecessor_inference.cpp
    src/modules/sap_transformations.cpp
    src/modules/dynamics365_transformations.cpp
    src/modules/vss_integration.cpp
    src/modules/bom_utilities.cpp
    src/modules/statistics_functions.cpp
    src/modules/embedding_statistics.cpp
    src/modules/incremental_updates.cpp
    src/modules/textual_embeddings.cpp
    src/modules/multimodal_fusion.cpp
    src/modules/transactional_embeddings.cpp
    src/modules/universal_schema.cpp
    src/modules/duckpgq_integration.cpp
    src/modules/similarity_grammar.cpp
)

build_static_extension(${TARGET_NAME} ${EXTENSION_SOURCES})
build_loadable_extension(${TARGET_NAME} " " ${EXTENSION_SOURCES})
target_compile_features(${EXTENSION_NAME} PRIVATE cxx_std_17)
target_compile_features(${LOADABLE_EXTENSION_NAME} PRIVATE cxx_std_17)

# Feedback banner (header-only). Telemetry ON so a printed banner counts as a
# banner_shown event through the instance configured below; the include dir is
# carried explicitly because posthog-telemetry's own path is PRIVATE here.
set(DATAZOO_BANNER_TELEMETRY ON CACHE BOOL "" FORCE)
set(DATAZOO_BANNER_TELEMETRY_INCLUDE_DIR
    ${CMAKE_CURRENT_SOURCE_DIR}/posthog-telemetry/include CACHE PATH "" FORCE)
add_subdirectory(datazoo-banner)
target_link_libraries(${EXTENSION_NAME} datazoo_banner)
target_link_libraries(${LOADABLE_EXTENSION_NAME} datazoo_banner)

# --- PostHog Telemetry ---
find_package(OpenSSL REQUIRED)

add_library(posthog_telemetry_obj OBJECT
    ${CMAKE_CURRENT_SOURCE_DIR}/posthog-telemetry/src/telemetry.cpp
)

target_include_directories(posthog_telemetry_obj PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/posthog-telemetry/include
    ${CMAKE_CURRENT_SOURCE_DIR}/duckdb/src/include
    ${CMAKE_CURRENT_SOURCE_DIR}/duckdb/third_party
    ${CMAKE_CURRENT_SOURCE_DIR}/duckdb/third_party/httplib
    ${OPENSSL_INCLUDE_DIR}
)

target_compile_features(posthog_telemetry_obj PUBLIC cxx_std_17)

# Add telemetry objects to extension targets
target_sources(${EXTENSION_NAME} PRIVATE $<TARGET_OBJECTS:posthog_telemetry_obj>)
target_sources(${LOADABLE_EXTENSION_NAME} PRIVATE $<TARGET_OBJECTS:posthog_telemetry_obj>)

target_include_directories(${EXTENSION_NAME} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/posthog-telemetry/include)
target_include_directories(${LOADABLE_EXTENSION_NAME} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/posthog-telemetry/include)

# Link OpenSSL for telemetry
target_link_libraries(${EXTENSION_NAME} OpenSSL::SSL OpenSSL::Crypto)
target_link_libraries(${LOADABLE_EXTENSION_NAME} OpenSSL::SSL OpenSSL::Crypto)

# Link iphlpapi on Windows for GetAdaptersInfo (used by telemetry to get MAC address)
if(WIN32)
    target_link_libraries(${EXTENSION_NAME} iphlpapi)
    target_link_libraries(${LOADABLE_EXTENSION_NAME} iphlpapi)
endif()

# Link IOKit/CoreFoundation on macOS for GetMachineId (used by telemetry for the distinct id)
if(APPLE)
    target_link_libraries(${EXTENSION_NAME} "-framework IOKit" "-framework CoreFoundation" "-framework Security")
    target_link_libraries(${LOADABLE_EXTENSION_NAME} "-framework IOKit" "-framework CoreFoundation" "-framework Security")
endif()

target_link_libraries(${EXTENSION_NAME} nlohmann_json::nlohmann_json)
target_link_libraries(${LOADABLE_EXTENSION_NAME} nlohmann_json::nlohmann_json)
target_link_libraries(${EXTENSION_NAME} tinyxml2::tinyxml2)
target_link_libraries(${LOADABLE_EXTENSION_NAME} tinyxml2::tinyxml2)

# Link OpenVINO if available
if(OpenVINO_FOUND)
    target_link_libraries(${EXTENSION_NAME} openvino::runtime)
    target_link_libraries(${LOADABLE_EXTENSION_NAME} openvino::runtime)
endif()

install(
  TARGETS ${EXTENSION_NAME}
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")

# DuckDB 2.0+ PEG grammar tests live under test/sql_peg/*.test_peg rather than
# test/sql/*.test so DuckDB v1.5.6 auto-discovery (including community-extensions'
# `make test_release`) never runs them where active_grammar_extensions is absent.
# Mirroring anofox-scenario, defer attachment to DuckDB's `unittest` target.
if(NOT EMSCRIPTEN AND NOT CMAKE_VERSION VERSION_LESS "3.19")
    file(GLOB ANOFOX_SIMILARITY_CPP_TESTS ${CMAKE_CURRENT_SOURCE_DIR}/test/cpp/*.cpp)
    set_property(GLOBAL PROPERTY ANOFOX_SIMILARITY_CPP_TESTS ${ANOFOX_SIMILARITY_CPP_TESTS})
    function(anofox_similarity_add_cpp_tests)
        get_property(sources GLOBAL PROPERTY ANOFOX_SIMILARITY_CPP_TESTS)
        get_property(ext_src_dir GLOBAL PROPERTY ANOFOX_SIMILARITY_SOURCE_DIR)
        get_property(duckdb_src_dir GLOBAL PROPERTY ANOFOX_SIMILARITY_DUCKDB_SOURCE_DIR)
        get_property(has_peg GLOBAL PROPERTY ANOFOX_SIMILARITY_HAS_PEG_GRAMMAR)
        if(TARGET unittest AND sources)
            target_sources(unittest PRIVATE ${sources})
            target_include_directories(unittest PRIVATE "${duckdb_src_dir}/test/sqlite")
            target_compile_definitions(unittest PRIVATE
                ANOFOX_SIMILARITY_SOURCE_DIR="${ext_src_dir}"
                ANOFOX_SIMILARITY_HAS_PEG_GRAMMAR=${has_peg})
        endif()
    endfunction()
    cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL anofox_similarity_add_cpp_tests)
endif()
