cmake_minimum_required(VERSION 3.25)

# These are indexed layout-document fixtures, not native executable or loader
# checks. Full provider package validation supplies the actual runtime evidence.
if(NOT WORK OR NOT IS_ABSOLUTE "${WORK}")
    message(FATAL_ERROR "Qt runtime layout fixtures require an absolute WORK directory.")
endif()
set(checker "${CMAKE_CURRENT_LIST_DIR}/../cmake/qt_runtime_layout_check.cmake")

function(check_layout name adapter_kind helper_kind helper_path include_helper expected_error)
    set(package "${WORK}/${name}")
    file(MAKE_DIRECTORY "${package}/adapter" "${package}/helpers"
        "${package}/assets" "${package}/provenance")
    file(WRITE "${package}/adapter/tool" "adapter layout fixture\n")
    file(WRITE "${package}/${helper_path}" "helper layout fixture\n")
    file(WRITE "${package}/adapter/libQt6Core.so.6" "runtime layout fixture\n")
    file(SHA256 "${package}/adapter/tool" adapter_sha256)
    file(SHA256 "${package}/${helper_path}" helper_sha256)
    file(SHA256 "${package}/adapter/libQt6Core.so.6" runtime_sha256)

    set(helper_entry "")
    if(include_helper)
        set(helper_entry
            ",{\"path\":\"${helper_path}\",\"resource\":{\"kind\":\"${helper_kind}\"}}")
    endif()
    file(WRITE "${package}/package.files.json"
        "{\"files\":["
        "{\"path\":\"adapter/tool\",\"resource\":{\"kind\":\"${adapter_kind}\"}}"
        "${helper_entry},"
        "{\"path\":\"adapter/libQt6Core.so.6\",\"resource\":{\"kind\":\"executable\","
        "\"provenance\":\"provenance/linux-runtime.json\"}}]}\n")
    file(WRITE "${package}/provenance/linux-runtime.json"
        "{\"files\":["
        "{\"path\":\"adapter/tool\",\"owner\":\"controlled\",\"sha256\":\"${adapter_sha256}\"},"
        "{\"path\":\"${helper_path}\",\"owner\":\"controlled\",\"sha256\":\"${helper_sha256}\"},"
        "{\"path\":\"adapter/libQt6Core.so.6\",\"owner\":\"supplied-runtime\",\"sha256\":\"${runtime_sha256}\"}]}\n")

    execute_process(COMMAND "${CMAKE_COMMAND}" "-DPACKAGE=${package}"
        "-DEXECUTABLES=adapter/tool;${helper_path}" -P "${checker}"
        RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error TIMEOUT 10)
    if(expected_error STREQUAL "")
        if(NOT status EQUAL 0)
            message(FATAL_ERROR "Valid indexed adapter/helper layout was rejected: ${output}${error}")
        endif()
    elseif(status EQUAL 0 OR NOT "${output}${error}" MATCHES "${expected_error}")
        message(FATAL_ERROR "Layout fixture ${name} did not reject its declared defect: ${status}: ${output}${error}")
    endif()
endfunction()

check_layout(valid executable helper helpers/tool_helper TRUE "")
check_layout(adapter_as_helper helper helper helpers/tool_helper TRUE "incorrect resource classification")
check_layout(helper_as_executable executable executable helpers/tool_helper TRUE "incorrect resource classification")
check_layout(helper_as_asset executable asset helpers/tool_helper TRUE "incorrect resource classification")
check_layout(program_outside_roles executable executable assets/tool_helper TRUE "incorrect resource classification")
check_layout(missing_helper executable helper helpers/tool_helper FALSE "missing programs or their QtCore runtime closure")
message(STATUS "Qt runtime layout program classifications verified.")
