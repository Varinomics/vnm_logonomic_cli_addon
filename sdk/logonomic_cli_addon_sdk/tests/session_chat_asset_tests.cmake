# Exercise the real package function without a compiler or package build.
cmake_minimum_required(VERSION 3.25)
foreach(required IN ITEMS TEST_ROOT TEST_GENERATOR)
    if(NOT DEFINED ${required} OR "${${required}}" STREQUAL "")
        message(FATAL_ERROR "${required} is required for session-chat asset fixtures")
    endif()
endforeach()

set(source "${TEST_ROOT}/source")
set(package_helper "${CMAKE_CURRENT_LIST_DIR}/../cmake/package.cmake")
set(project_source [=[
cmake_minimum_required(VERSION 3.25)
project(session_chat_asset_fixture LANGUAGES NONE)
include("@package_helper@")
add_executable(fixture_adapter IMPORTED GLOBAL)
set_target_properties(fixture_adapter PROPERTIES IMPORTED_LOCATION "${CMAKE_COMMAND}")
add_custom_target(logonomic_cli_addon_index)
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/generated/logonomic-cli-addon.json" "{}\n")
logonomic_cli_addon_add_package(fixture_package org.example.chat-asset package_directory
    ADAPTER fixture_adapter
    SESSION_CHAT_ASSET "${CHAT_ASSET}"
    FINALIZE_COMMAND "${CMAKE_COMMAND}" -E true)
]=])
string(CONFIGURE "${project_source}" project_source @ONLY)
file(MAKE_DIRECTORY "${source}")
file(WRITE "${source}/CMakeLists.txt" "${project_source}")

function(check_asset asset accepted)
    string(SHA256 identity "${asset}")
    set(generator_arguments -G "${TEST_GENERATOR}")
    if(DEFINED TEST_MAKE_PROGRAM AND NOT TEST_MAKE_PROGRAM STREQUAL "")
        list(APPEND generator_arguments "-DCMAKE_MAKE_PROGRAM=${TEST_MAKE_PROGRAM}")
    endif()
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -S "${source}" -B "${TEST_ROOT}/${identity}"
            ${generator_arguments} "-DCHAT_ASSET:STRING=${asset}"
        RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
    if(accepted)
        if(NOT result EQUAL 0)
            message(FATAL_ERROR "Valid endpoint destination was refused: ${asset}\n${output}\n${error}")
        endif()
    elseif(result EQUAL 0 OR NOT error MATCHES "SESSION_CHAT_ASSET must name the shared endpoint below assets/")
        message(FATAL_ERROR "Invalid endpoint destination was not refused: ${asset}\n${output}\n${error}")
    endif()
endfunction()

foreach(asset IN ITEMS
    assets/session_chat_native_endpoint.mjs
    assets/native-chat/session_chat_native_endpoint.mjs
    assets/copilot-chat/com.github.copilot/extensions/logonomic-chat/session_chat_native_endpoint.mjs)
    check_asset("${asset}" TRUE)
endforeach()
foreach(asset IN ITEMS
    /assets/session_chat_native_endpoint.mjs
    C:/assets/session_chat_native_endpoint.mjs
    elsewhere/session_chat_native_endpoint.mjs
    assets//session_chat_native_endpoint.mjs
    assets/./session_chat_native_endpoint.mjs
    assets/../session_chat_native_endpoint.mjs
    assets/native/../../session_chat_native_endpoint.mjs
    assets/.hidden/session_chat_native_endpoint.mjs
    assets/native./session_chat_native_endpoint.mjs
    assets/native..chat/session_chat_native_endpoint.mjs
    "assets\\native\\session_chat_native_endpoint.mjs"
    assets/native_chat.mjs
    assets/session_chat_native_endpoint.mjs/child)
    check_asset("${asset}" FALSE)
endforeach()
