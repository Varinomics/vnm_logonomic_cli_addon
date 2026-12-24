include_guard(GLOBAL)
cmake_policy(PUSH)
cmake_policy(VERSION 3.21)
# The bundle and the package repositories a build fetches are populated in
# place, without a sub-build per repository. FetchContent_Declare reads this
# policy from the functions below, which record it where they are defined.
if(POLICY CMP0168)
    cmake_policy(SET CMP0168 NEW)
endif()
include(FetchContent)

# The provider packages of a development build, for every application that
# embeds them (docs/package_contract.md, "Embedded build"). The application
# names no provider: the list is development-packages.json in the bundle
# repository, and the repositories it names are data here.
#
# Sources follow the owned-dependency rule: the local checkout when there is
# one, uncommitted changes included, otherwise master fetched from its remote.

# The directory holding the canonical checkouts. A linked worktree's common
# Git directory is the canonical checkout's .git, so a worktree anywhere and
# the canonical checkout itself both resolve to the directory that holds it.
# It is the parent of source_dir when that is not a Git checkout.
function(logonomic_cli_addon_default_workspace source_dir out_var)
    find_package(Git QUIET)
    set(_common_directory "")
    if(GIT_EXECUTABLE)
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" -C "${source_dir}"
                rev-parse --path-format=absolute --git-common-dir
            RESULT_VARIABLE _result
            OUTPUT_VARIABLE _common_directory
            ERROR_QUIET
            OUTPUT_STRIP_TRAILING_WHITESPACE)
        if(NOT _result EQUAL 0)
            set(_common_directory "")
        endif()
    endif()
    if(_common_directory MATCHES "^(.+)/\\.git$")
        get_filename_component(_workspace "${CMAKE_MATCH_1}" DIRECTORY)
    else()
        get_filename_component(_workspace "${source_dir}" DIRECTORY)
    endif()
    set(${out_var} "${_workspace}" PARENT_SCOPE)
endfunction()

# Declares a repository: its checkout in the workspace when that holds
# required_file, otherwise its master.
function(_logonomic_cli_addon_declare workspace repository url required_file)
    if(EXISTS "${workspace}/${repository}/${required_file}")
        FetchContent_Declare(${repository} SOURCE_DIR "${workspace}/${repository}")
    else()
        FetchContent_Declare(${repository}
            GIT_REPOSITORY "${url}"
            GIT_TAG        master
            GIT_SHALLOW    FALSE)
    endif()
endfunction()

# Reads development-packages.json (the bundle's README, "Development package
# list"): version 1, a non-empty array of {repository, url}. Each repository
# names a checkout directory and a FetchContent name, which FetchContent
# lowercases, so it must be a plain directory name unique ignoring case; each
# url is the https fallback.
function(_logonomic_cli_addon_read_development_list list_file out_repositories out_urls)
    if(NOT EXISTS "${list_file}" OR IS_DIRECTORY "${list_file}")
        message(FATAL_ERROR
            "The CLI add-on development package list does not exist: ${list_file}")
    endif()
    file(READ "${list_file}" _json)
    string(JSON _version ERROR_VARIABLE _error
        GET "${_json}" development_package_list_version)
    if(_error OR NOT _version STREQUAL "1")
        message(FATAL_ERROR
            "${list_file} is not a version 1 development package list.")
    endif()
    string(JSON _members LENGTH "${_json}")
    string(JSON _count ERROR_VARIABLE _error LENGTH "${_json}" packages)
    if(NOT _members EQUAL 2 OR _error OR _count LESS 1)
        message(FATAL_ERROR
            "${list_file} must hold exactly development_package_list_version "
            "and a non-empty packages array.")
    endif()
    set(_repositories "")
    set(_names "")
    set(_urls "")
    math(EXPR _last "${_count} - 1")
    foreach(_index RANGE 0 ${_last})
        string(JSON _entry_members ERROR_VARIABLE _error
            LENGTH "${_json}" packages ${_index})
        string(JSON _repository ERROR_VARIABLE _repository_error
            GET "${_json}" packages ${_index} repository)
        string(JSON _url ERROR_VARIABLE _url_error
            GET "${_json}" packages ${_index} url)
        string(LENGTH "${_repository}" _repository_length)
        if(_error OR _repository_error OR _url_error OR NOT _entry_members EQUAL 2 OR
           NOT _repository MATCHES "^[A-Za-z0-9._-]+$" OR
           _repository MATCHES "^\\.\\.?$" OR _repository_length GREATER 100 OR
           NOT _url MATCHES "^https://[^ ]+$")
            message(FATAL_ERROR
                "${list_file}: package entry ${_index} must be exactly "
                "{\"repository\": <directory name>, \"url\": <https Git URL>}.")
        endif()
        string(TOLOWER "${_repository}" _name)
        if(_name IN_LIST _names)
            message(FATAL_ERROR "${list_file} names ${_repository} twice.")
        endif()
        list(APPEND _names "${_name}")
        list(APPEND _repositories "${_repository}")
        list(APPEND _urls "${_url}")
    endforeach()
    set(${out_repositories} "${_repositories}" PARENT_SCOPE)
    set(${out_urls} "${_urls}" PARENT_SCOPE)
endfunction()

# "<revision> on <branch>", with "with uncommitted changes" for a dirty
# checkout, for the one configure line each package source gets. Git walks up
# from a directory, so a plain copy inside some other work tree would answer
# for that tree: only a work-tree root, one with an empty prefix, counts.
function(_logonomic_cli_addon_describe_checkout source_dir out_var)
    set(_description "not a Git checkout")
    find_package(Git QUIET)
    if(NOT GIT_EXECUTABLE)
        set(${out_var} "${_description}" PARENT_SCOPE)
        return()
    endif()
    set(_git "${GIT_EXECUTABLE}" -C "${source_dir}")
    execute_process(COMMAND ${_git} rev-parse --show-prefix
        RESULT_VARIABLE _result OUTPUT_VARIABLE _prefix
        ERROR_QUIET OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(_result EQUAL 0 AND _prefix STREQUAL "")
        execute_process(COMMAND ${_git} rev-parse --short HEAD
            OUTPUT_VARIABLE _revision ERROR_QUIET OUTPUT_STRIP_TRAILING_WHITESPACE)
        execute_process(COMMAND ${_git} rev-parse --abbrev-ref HEAD
            OUTPUT_VARIABLE _branch ERROR_QUIET OUTPUT_STRIP_TRAILING_WHITESPACE)
        execute_process(COMMAND ${_git} status --porcelain --untracked-files=normal
            OUTPUT_VARIABLE _status ERROR_QUIET OUTPUT_STRIP_TRAILING_WHITESPACE)
        set(_description "${_revision} on ${_branch}")
        if(NOT _status STREQUAL "")
            string(APPEND _description ", with uncommitted changes")
        endif()
    endif()
    set(${out_var} "${_description}" PARENT_SCOPE)
endfunction()

# Adds one repository as an embedded package project, or takes it as an
# earlier call of this build added it. The switch and the settings below are
# normal variables of this function's scope: they reach the package's
# directories and nothing the application adds afterwards.
function(_logonomic_cli_addon_add_repository workspace repository url out_packages out_source)
    set(_property "LOGONOMIC_CLI_ADDON_REPOSITORY_${repository}")
    get_property(_added GLOBAL PROPERTY "${_property}" SET)
    if(NOT _added)
        set(LOGONOMIC_CLI_ADDON_EMBEDDED ON)
        # The application's Qt code generators are its own. A package links no
        # Qt, and AUTOMOC would add a generated source to each of its targets.
        set(CMAKE_AUTOMOC OFF)
        set(CMAKE_AUTOUIC OFF)
        set(CMAKE_AUTORCC OFF)
        # A package's programs run from the host's custody copy of the package
        # directory, where nothing supplies MinGW's C++ runtime DLLs, so a
        # MinGW build links that runtime into each of them.
        if(MINGW)
            string(APPEND CMAKE_EXE_LINKER_FLAGS " -static")
        endif()

        _logonomic_cli_addon_declare("${workspace}" ${repository} "${url}" CMakeLists.txt)
        get_property(_before GLOBAL PROPERTY LOGONOMIC_CLI_ADDON_EMBEDDED_PACKAGES)
        FetchContent_MakeAvailable(${repository})
        get_property(_packages GLOBAL PROPERTY LOGONOMIC_CLI_ADDON_EMBEDDED_PACKAGES)
        list(LENGTH _before _before_count)
        list(LENGTH _packages _count)
        if(NOT _count GREATER _before_count)
            message(FATAL_ERROR
                "${repository} registered no CLI add-on package when this build "
                "added it. An embeddable package guards its standalone-only "
                "setup and calls logonomic_cli_addon_install_package(<directory> "
                "<id> TARGET <assembly target>) (the SDK's "
                "docs/package_contract.md, \"Embedded build\").")
        endif()
        list(SUBLIST _packages ${_before_count} -1 _packages)

        FetchContent_GetProperties(${repository} SOURCE_DIR _source)
        set(_canonical "${workspace}/${repository}")
        string(TOUPPER "${repository}" _override)
        if(NOT "${FETCHCONTENT_SOURCE_DIR_${_override}}" STREQUAL "")
            set(_origin "FETCHCONTENT_SOURCE_DIR_${_override}")
        elseif(EXISTS "${_canonical}/CMakeLists.txt")
            set(_origin "local checkout")
        else()
            set(_origin "fetched from ${url}")
        endif()
        _logonomic_cli_addon_describe_checkout("${_source}" _checkout)
        message(STATUS
            "CLI add-on package ${repository}: ${_source} (${_origin}; ${_checkout})")
        set_property(GLOBAL PROPERTY "${_property}" "${_packages}")
        set_property(GLOBAL PROPERTY "${_property}_SOURCE" "${repository}|${_source}|${_canonical}")
    endif()
    get_property(_packages GLOBAL PROPERTY "${_property}")
    get_property(_source GLOBAL PROPERTY "${_property}_SOURCE")
    set(${out_packages} "${_packages}" PARENT_SCOPE)
    set(${out_source} "${_source}" PARENT_SCOPE)
endfunction()

# logonomic_cli_addon_add_development_packages(WORKSPACE <directory>
#     [BUNDLE <directory>] [LIST <file>] [REPOSITORIES <name>...]
#     DIRECTORIES <out> TARGETS <out> [IDS <out>] [SOURCES <out>])
#
# Adds the packages that the development list names to the build and returns,
# in the same order, their assembled directories, the targets that assemble
# them and their IDs. Staging them belongs to the application.
#
# - The list is LIST, otherwise development-packages.json in the bundle
#   checkout. Editing it regenerates the build.
# - REPOSITORIES leaves out every repository it does not name. A name that the
#   list does not hold is an error.
# - The bundle is BUNDLE, and it and each repository are otherwise
#   <workspace>/<repository> when that holds the list or a CMakeLists.txt, and
#   their master fetched when it does not. Only the exact name matches, so a
#   sibling worktree such as <repository>-<topic> is never picked up.
#   FetchContent's own FETCHCONTENT_SOURCE_DIR_<NAME> selects another checkout
#   for one repository.
# - SOURCES returns where everything came from, the list first, each as
#   <name>|<source directory>|<canonical directory>. The canonical directory of
#   a list given by LIST is empty.
function(logonomic_cli_addon_add_development_packages)
    cmake_parse_arguments(PARSE_ARGV 0 arg ""
        "WORKSPACE;BUNDLE;LIST;IDS;DIRECTORIES;TARGETS;SOURCES" "REPOSITORIES")
    if(NOT arg_WORKSPACE OR NOT arg_DIRECTORIES OR NOT arg_TARGETS OR arg_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR
            "logonomic_cli_addon_add_development_packages requires WORKSPACE, DIRECTORIES and TARGETS.")
    endif()
    if(arg_LIST)
        set(_list "${arg_LIST}")
        get_filename_component(_list_directory "${_list}" DIRECTORY)
        set(_sources "cli_addon_development_list|${_list_directory}|")
    else()
        set(_bundle "${arg_BUNDLE}")
        set(_bundle_name vnm_logonomic_cli_bundle)
        if(NOT _bundle)
            # It is no CMake project, so this only populates it.
            _logonomic_cli_addon_declare("${arg_WORKSPACE}" ${_bundle_name}
                "https://github.com/Varinomics/${_bundle_name}.git" development-packages.json)
            FetchContent_MakeAvailable(${_bundle_name})
            FetchContent_GetProperties(${_bundle_name} SOURCE_DIR _bundle)
        endif()
        set(_list "${_bundle}/development-packages.json")
        set(_sources "${_bundle_name}|${_bundle}|${arg_WORKSPACE}/${_bundle_name}")
    endif()
    message(STATUS "CLI add-on development package list: ${_list}")
    _logonomic_cli_addon_read_development_list("${_list}" _repositories _urls)
    # The list decides which packages the build contains, as a CMakeLists.txt
    # decides its targets.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_list}")
    foreach(_repository IN LISTS arg_REPOSITORIES)
        if(NOT _repository IN_LIST _repositories)
            message(FATAL_ERROR "${_list} does not name ${_repository}.")
        endif()
    endforeach()

    set(_ids "")
    set(_directories "")
    set(_targets "")
    foreach(_repository _url IN ZIP_LISTS _repositories _urls)
        if(arg_REPOSITORIES AND NOT _repository IN_LIST arg_REPOSITORIES)
            continue()
        endif()
        _logonomic_cli_addon_add_repository(
            "${arg_WORKSPACE}" "${_repository}" "${_url}" _packages _source)
        list(APPEND _sources "${_source}")
        # Each package is <id>|<directory>|<target>. The ID and the target name
        # hold no '|', so the directory is everything between the first and the
        # last one.
        foreach(_package IN LISTS _packages)
            string(FIND "${_package}" "|" _first)
            string(FIND "${_package}" "|" _last REVERSE)
            math(EXPR _directory_start "${_first} + 1")
            math(EXPR _directory_length "${_last} - ${_directory_start}")
            math(EXPR _target_start "${_last} + 1")
            string(SUBSTRING "${_package}" 0 ${_first} _id)
            string(SUBSTRING "${_package}" ${_directory_start} ${_directory_length} _directory)
            string(SUBSTRING "${_package}" ${_target_start} -1 _target)
            if(_id IN_LIST _ids)
                message(FATAL_ERROR
                    "Two repositories of the CLI add-on development package list "
                    "register the package ${_id}.")
            endif()
            list(APPEND _ids "${_id}")
            list(APPEND _directories "${_directory}")
            list(APPEND _targets "${_target}")
        endforeach()
    endforeach()
    list(LENGTH _ids _count)
    list(JOIN _ids ", " _names)
    message(STATUS "CLI add-on packages this build compiles and stages (${_count}): ${_names}")

    set(${arg_DIRECTORIES} "${_directories}" PARENT_SCOPE)
    set(${arg_TARGETS} "${_targets}" PARENT_SCOPE)
    if(arg_IDS)
        set(${arg_IDS} "${_ids}" PARENT_SCOPE)
    endif()
    if(arg_SOURCES)
        set(${arg_SOURCES} "${_sources}" PARENT_SCOPE)
    endif()
endfunction()

cmake_policy(POP)
