"""Exercise the public package recipe's selected sidecar source and rebuilds."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile


PROJECT = r"""
cmake_minimum_required(VERSION 3.25)
project(package_capabilities_fixture LANGUAGES CXX)
include("${SDK_SOURCE}/cmake/package.cmake")
add_executable(logonomic_cli_addon_index IMPORTED GLOBAL)
set_target_properties(logonomic_cli_addon_index PROPERTIES IMPORTED_LOCATION "${INDEX_TOOL}")
add_executable(probe probe.cpp)
logonomic_cli_addon_package_platform(package_platform)
configure_file(manifest.json.in generated/logonomic-cli-addon.json @ONLY)
set(package_options)
if(GENERATED_CAPABILITIES)
    set(capabilities "${CMAKE_CURRENT_BINARY_DIR}/generated capabilities")
    file(MAKE_DIRECTORY "${capabilities}")
    configure_file(generated-sidecar.json "${capabilities}/fixture-origin@1.json" COPYONLY)
    list(APPEND package_options CAPABILITIES_DIRECTORY "${capabilities}" PROJECT_LICENSE LICENSE)
else()
    set(capabilities "${CMAKE_CURRENT_SOURCE_DIR}/package/capabilities")
endif()
if(CUSTOM_FINALIZER)
    add_executable(probe_helper probe.cpp)
    logonomic_cli_addon_package_directory(org.example.capabilities-fixture package_directory)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        logonomic_cli_addon_package_indexer(finalizer_index_command finalizer_index_dependencies
            LINUX_RUNTIME CONTROLLED_TARGETS probe probe_helper)
    else()
        logonomic_cli_addon_package_indexer(finalizer_index_command finalizer_index_dependencies)
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
        find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
        logonomic_cli_addon_macos_runtime_deployer(macos_deployer)
        set(finalizer_runtime_command "${Python3_EXECUTABLE}" -B "${macos_deployer}"
            --package "${package_directory}" --configuration "$<CONFIG>"
            --input "$<TARGET_FILE:probe>" adapter/probe --executable adapter/probe
            --input "$<TARGET_FILE:probe_helper>" helpers/probe_helper --executable helpers/probe_helper)
        if(CMAKE_OSX_DEPLOYMENT_TARGET)
            list(APPEND finalizer_runtime_command --minimum-macos "${CMAKE_OSX_DEPLOYMENT_TARGET}")
        endif()
        list(APPEND finalizer_index_dependencies "${macos_deployer}")
    endif()
    configure_file(finalize.cmake.in generated/finalize.cmake.in @ONLY)
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/finalize-$<CONFIG>.cmake"
        INPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/finalize.cmake.in")
    list(APPEND package_options HELPERS probe_helper
        FINALIZE_COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_BINARY_DIR}/finalize-$<CONFIG>.cmake"
        FINALIZE_DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/finalize-$<CONFIG>.cmake"
            "${CMAKE_CURRENT_SOURCE_DIR}/finalizer-resource.txt" ${finalizer_index_dependencies})
endif()
logonomic_cli_addon_add_package(probe_package org.example.capabilities-fixture package_directory
    ADAPTER probe ${package_options})
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/package-path-$<CONFIG>.txt" CONTENT "${package_directory}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/capabilities-path.txt" "${capabilities}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/platform.txt" "${package_platform}")
"""

FINALIZER = r"""
set(package_directory [==[@package_directory@]==])
foreach(relative "adapter/probe@CMAKE_EXECUTABLE_SUFFIX@"
        "helpers/probe_helper@CMAKE_EXECUTABLE_SUFFIX@" "notices/LICENSE")
    if(NOT EXISTS "${package_directory}/${relative}")
        message(FATAL_ERROR "Finalization started before package input ${relative} was copied")
    endif()
endforeach()
file(MAKE_DIRECTORY "${package_directory}/assets")
file(COPY_FILE "@CMAKE_CURRENT_SOURCE_DIR@/finalizer-resource.txt" "${package_directory}/assets/finalizer.txt")
set(runtime_command [==[@finalizer_runtime_command@]==])
if(runtime_command)
    execute_process(COMMAND ${runtime_command} COMMAND_ERROR_IS_FATAL ANY)
endif()
set(index_command [==[@finalizer_index_command@]==])
execute_process(COMMAND ${index_command} "${package_directory}" COMMAND_ERROR_IS_FATAL ANY)
"""

MANIFEST = {
    "bootstrap_version": 1,
    "package_id": "org.example.capabilities-fixture",
    "release_version": "1.0.0",
    "platforms": ["@package_platform@"],
    "adapter": {
        "path": {"@package_platform@": "adapter/probe@CMAKE_EXECUTABLE_SUFFIX@"},
        "argv": [],
        "environment": {},
    },
    "core_protocol_generations": [1],
    "integrity_index": "package.files.json",
}


def sidecar(capability, origin):
    return json.dumps({"capability_id": capability, "version": 1, "payload": {"origin": origin}}).encode()


def run(*arguments):
    subprocess.run([str(argument) for argument in arguments], check=True)


def exercise(options, root, generated, custom_finalizer=False):
    source = root / "source"
    build = root / "build"
    (source / "package/capabilities").mkdir(parents=True)
    (source / "CMakeLists.txt").write_text(PROJECT, encoding="utf-8")
    (source / "probe.cpp").write_text("int main() { return 0; }\n", encoding="utf-8")
    (source / "manifest.json.in").write_text(json.dumps(MANIFEST), encoding="utf-8")
    finalizer_resource = source / "finalizer-resource.txt"
    if custom_finalizer:
        (source / "finalize.cmake.in").write_text(FINALIZER, encoding="utf-8")
        finalizer_resource.write_bytes(b"Caller finalizer input\n")
    project_license = source / "LICENSE"
    project_license.write_bytes(b"Fixture project license\r\nSecond line\r\n")
    vendor_notice = source / "package/notices/vendor.txt"
    vendor_notice.parent.mkdir()
    vendor_notice.write_bytes(b"Fixture vendor terms\n")
    original = source / "package/capabilities/fixture-origin@1.json"
    source_only = source / "package/capabilities/fixture-source-only@1.json"
    template = source / "generated-sidecar.json"
    original.write_bytes(sidecar("fixture-origin", "source"))
    source_only.write_bytes(sidecar("fixture-source-only", "source-only"))
    template.write_bytes(sidecar("fixture-origin", "generated"))

    configure = [options.cmake, "-S", source, "-B", build, "-G", options.generator,
                 "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_FASTBUILD_CAPTURE_SYSTEM_ENV=OFF",
                 f"-DSDK_SOURCE={options.sdk_source}", f"-DINDEX_TOOL={options.index_tool}",
                 f"-DGENERATED_CAPABILITIES={'ON' if generated else 'OFF'}",
                 f"-DCUSTOM_FINALIZER={'ON' if custom_finalizer else 'OFF'}"]
    for name, value in (("CMAKE_MAKE_PROGRAM", options.make_program),
                        ("CMAKE_CXX_COMPILER", options.compiler),
                        ("CMAKE_TOOLCHAIN_FILE", options.toolchain)):
        if value:
            configure.append(f"-D{name}={value}")
    for flag, value in (("-A", options.generator_platform), ("-T", options.generator_toolset)):
        if value:
            configure.extend((flag, value))
    run(*configure)
    package = Path((build / "package-path-Release.txt").read_text(encoding="utf-8"))
    selected = Path((build / "capabilities-path.txt").read_text(encoding="utf-8"))
    platform = (build / "platform.txt").read_text(encoding="utf-8")

    def assemble():
        run(options.cmake, "--build", build, "--config", "Release", "--parallel", "1", "--target", "probe_package")

    def verify(expected):
        actual = {path.name: path.read_bytes() for path in (package / "capabilities").glob("*")}
        if actual != expected:
            raise AssertionError(f"Sidecar source/membership mismatch: {actual!r} != {expected!r}")
        if (package / "notices/vendor.txt").read_bytes() != vendor_notice.read_bytes():
            raise AssertionError("The vendor notice must survive unchanged")
        packaged_license = package / "notices/LICENSE"
        if generated:
            license_bytes = project_license.read_bytes()
            if packaged_license.read_bytes() != license_bytes:
                raise AssertionError("PROJECT_LICENSE must copy the caller's exact bytes")
            files = json.loads((package / "package.files.json").read_bytes())["files"]
            notice = next(entry for entry in files if entry["path"] == "notices/LICENSE")
            if (notice["sha256"] != hashlib.sha256(license_bytes).hexdigest()
                    or notice["resource"] != {"kind": "notice", "origin": "package"}):
                raise AssertionError(f"Incorrect project license index entry: {notice}")
        elif packaged_license.exists():
            raise AssertionError("A root license is packaged only on explicit request")
        if custom_finalizer:
            payload = finalizer_resource.read_bytes()
            if (package / "assets/finalizer.txt").read_bytes() != payload:
                raise AssertionError("The caller finalizer must consume its declared input")
            files = json.loads((package / "package.files.json").read_bytes())["files"]
            resource = next(entry for entry in files if entry["path"] == "assets/finalizer.txt")
            if resource["sha256"] != hashlib.sha256(payload).hexdigest():
                raise AssertionError("The index must seal the caller finalizer's bytes")
        run(options.validate_tool, package, "--platform", platform)

    expected = {"fixture-origin@1.json": template.read_bytes() if generated else original.read_bytes()}
    if not generated:
        expected[source_only.name] = source_only.read_bytes()
    assemble()
    verify(expected)
    index = package / "package.files.json"
    unchanged = (index.stat().st_mtime_ns, index.read_bytes())
    assemble()
    if unchanged != (index.stat().st_mtime_ns, index.read_bytes()):
        raise AssertionError("An unchanged package was unnecessarily reassembled")

    if custom_finalizer:
        finalizer_resource.write_bytes(b"Updated caller finalizer input\n")
        assemble()
        verify(expected)

    project_license.write_bytes(b"Updated fixture project license, with no trailing newline")
    assemble()
    verify(expected)
    if not generated and unchanged != (index.stat().st_mtime_ns, index.read_bytes()):
        raise AssertionError("An unselected root license must not trigger package assembly")

    changed = template if generated else original
    changed.write_bytes(sidecar("fixture-origin", "changed"))
    expected[original.name] = changed.read_bytes()
    assemble()
    verify(expected)

    added = selected / "fixture-added@1.json"
    added.write_bytes(sidecar("fixture-added", "old-timestamp"))
    os.utime(added, ns=(1_000_000_000, 1_000_000_000))
    expected[added.name] = added.read_bytes()
    assemble()
    verify(expected)
    added.write_bytes(sidecar("fixture-added", "edited-after-addition"))
    expected[added.name] = added.read_bytes()
    assemble()
    verify(expected)
    added.unlink()
    del expected[added.name]
    assemble()
    verify(expected)

    if generated:
        unchanged = (index.stat().st_mtime_ns, index.read_bytes())
        source_only.write_bytes(sidecar("fixture-source-only", "unselected-change"))
        assemble()
        verify(expected)
        if unchanged != (index.stat().st_mtime_ns, index.read_bytes()):
            raise AssertionError("The unselected source sidecars still drive package assembly")
    else:
        original.unlink()
        source_only.unlink()
        selected.rmdir()
        assemble()
        verify({})

        assets = source / "package/assets"
        assets.mkdir()
        asset = assets / "OFF"
        asset.write_bytes(b"first authored asset")
        assemble()
        if (package / "assets" / asset.name).read_bytes() != asset.read_bytes():
            raise AssertionError("Adding the first asset must update the indexed package")
        verify({})
    print(f"{'Generated' if generated else 'Default'} capability source and membership passed", flush=True)


def main():
    parser = argparse.ArgumentParser()
    for name in ("cmake", "sdk-source", "index-tool", "validate-tool", "generator"):
        parser.add_argument(f"--{name}", required=True)
    for name in ("make-program", "compiler", "toolchain", "generator-platform", "generator-toolset"):
        parser.add_argument(f"--{name}", default="")
    options = parser.parse_args()
    # Each nested build is serial. The registered CTest PROCESSORS count and
    # its caller's queue lease cover that one compiler job.
    with tempfile.TemporaryDirectory(prefix="cli-package-capabilities-") as directory:
        root = Path(directory)
        exercise(options, root / "default", False)
        exercise(options, root / "generated", True)
        exercise(options, root / "custom-finalizer", True, True)


if __name__ == "__main__":
    main()
