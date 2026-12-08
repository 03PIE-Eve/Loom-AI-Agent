set(archive "${CMAKE_CURRENT_SOURCE_DIR}/wuwe-1.0.0.tar.gz")
set(expected_sha256 "95c164db633976756ce38c37a6cf9b3cbe46c249e7742379baa02b90f4c3d764")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${archive}")
file(SHA256 "${archive}" actual_sha256)
if(NOT actual_sha256 STREQUAL expected_sha256)
    message(FATAL_ERROR "Unexpected Wuwe source archive digest: ${actual_sha256}")
endif()

# Use a fresh source tree whenever the pinned archive changes.
string(SUBSTRING "${expected_sha256}" 0 12 source_id)
set(upstream "${CMAKE_CURRENT_BINARY_DIR}/src-${source_id}")
if(NOT EXISTS "${upstream}/.extracted")
    file(ARCHIVE_EXTRACT INPUT "${archive}" DESTINATION "${upstream}")
    file(TOUCH "${upstream}/.extracted")
endif()

add_library(loom_wuwe_runner STATIC
    "${upstream}/src/agent/llm/llm_error.cpp"
    "${upstream}/src/agent/llm/tool_output_projection.cpp")
target_compile_features(loom_wuwe_runner PUBLIC cxx_std_20)
target_compile_options(loom_wuwe_runner PRIVATE /bigobj /Zc:__cplusplus)
target_include_directories(loom_wuwe_runner SYSTEM PUBLIC
    "${upstream}/include" "${upstream}/third_party")
