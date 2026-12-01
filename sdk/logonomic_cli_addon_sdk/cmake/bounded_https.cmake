# Only providers using direct quota HTTP opt into this component. The ordinary
# SDK and its tools do not acquire a curl dependency.
function(logonomic_cli_addon_add_bounded_https)
    if(NOT WIN32)
        # Also expose the imported runtime target in each caller directory;
        # provider package recipes use it when collecting their runtime closure.
        find_package(CURL REQUIRED)
    endif()
    if(TARGET logonomic_cli_addon_sdk::bounded_https)
        return()
    endif()
    get_target_property(https_sdk_source logonomic_cli_addon_sdk::sdk SOURCE_DIR)
    add_library(logonomic_cli_addon_bounded_https STATIC
        "${https_sdk_source}/src/bounded_https.cpp")
    add_library(logonomic_cli_addon_sdk::bounded_https ALIAS logonomic_cli_addon_bounded_https)
    target_link_libraries(logonomic_cli_addon_bounded_https PUBLIC logonomic_cli_addon_sdk::headers)
    logonomic_cli_addon_sdk_configure_target(logonomic_cli_addon_bounded_https)
    if(WIN32)
        target_link_libraries(logonomic_cli_addon_bounded_https PRIVATE winhttp)
    else()
        target_link_libraries(logonomic_cli_addon_bounded_https PRIVATE CURL::libcurl)
    endif()
endfunction()
