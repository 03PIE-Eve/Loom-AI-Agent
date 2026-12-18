cmake_minimum_required(VERSION 3.21)
project(LoomAiAgent VERSION 0.26.0 LANGUAGES C CXX)
if(MSVC AND PLUGIN_RUNTIME_MSVC_SHOWINCLUDES_PREFIX)
    set(CMAKE_CL_SHOWINCLUDES_PREFIX "${PLUGIN_RUNTIME_MSVC_SHOWINCLUDES_PREFIX}")
endif()
find_package(PluginRuntime 1.0.0 EXACT CONFIG REQUIRED COMPONENTS QtPluginSdk)
find_package(LoomAiContracts 3.2.0 EXACT CONFIG REQUIRED)
add_compile_options(/utf-8 "$<$<COMPILE_LANGUAGE:CXX>:/permissive->")
add_subdirectory(third_party/wuwe)
add_subdirectory(third_party/sqlite)
add_library(loom_ai_agent_engine STATIC src/wuwe_engine.cpp src/material_workflow.cpp src/delegated_review.cpp src/team_text_engine.cpp src/skills_catalog.cpp
    src/plan_review_engine.cpp src/user_question_engine.cpp src/coverage_review_template.cpp src/coverage_review_engine.cpp
    src/goal_control_engine.cpp)
target_compile_options(loom_ai_agent_engine PRIVATE /bigobj /Zc:__cplusplus)
set_source_files_properties(src/user_question_engine.cpp PROPERTIES COMPILE_DEFINITIONS WUWE_HAS_SQLITE=1)
target_link_libraries(loom_ai_agent_engine PRIVATE loom_wuwe_runner loom_ai_agent_sqlite LoomAi::Contracts)
add_library(loom_ai_agent_service STATIC src/service.cpp src/orchestration.cpp src/goal_service.cpp src/reminder_service.cpp src/workflow_ports.cpp
    src/plan_review_service.cpp src/user_question_service.cpp src/workflow_template_service.cpp src/delegated_review_receipt.cpp
    src/team_text_service.cpp src/team_text_receipt.cpp src/local_data_uninstall.cpp)
target_link_libraries(loom_ai_agent_service PUBLIC LoomAi::Contracts PRIVATE loom_ai_agent_engine loom_ai_agent_sqlite)
target_include_directories(loom_ai_agent_service PUBLIC src)
plugin_runtime_add_qt_plugin(loom_ai_agent SOURCE src/plugin.cpp MODULE_ID org.loom.ai.agent
    PLUGIN_ID loom.ai.agent MODULE_VERSION ${PROJECT_VERSION} DATA_UNINSTALL)
target_link_libraries(loom_ai_agent PRIVATE loom_ai_agent_service)
plugin_runtime_add_extension_package(loom_ai_agent RELEASE PACKAGE_JSON package.json README README.md CHANGELOG CHANGELOG.md
    LICENSE third_party/wuwe/THIRD_PARTY_LICENSES.txt)
include(CTest)
if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
