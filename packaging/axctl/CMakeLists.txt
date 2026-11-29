install(TARGETS axctl axentd RUNTIME DESTINATION bin COMPONENT AxentControl)
if(WIN32)
    install(FILES $<TARGET_RUNTIME_DLLS:axctl> $<TARGET_RUNTIME_DLLS:axentd>
        DESTINATION bin COMPONENT AxentControl)
else()
    # BUILD_SHARED_LIBS is optional. Keep shared-host builds relocatable too.
    foreach(library IN ITEMS libaxent axent_websocket_control)
        get_target_property(kind ${library} TYPE)
        if(kind STREQUAL "SHARED_LIBRARY")
            install(TARGETS ${library} LIBRARY DESTINATION lib COMPONENT AxentControl)
            if(APPLE)
                set_property(TARGET ${library} APPEND PROPERTY INSTALL_RPATH "@loader_path")
                set_property(TARGET axentd APPEND PROPERTY INSTALL_RPATH "@loader_path/../lib")
            else()
                set_property(TARGET ${library} APPEND PROPERTY INSTALL_RPATH "$ORIGIN")
                set_property(TARGET axentd APPEND PROPERTY INSTALL_RPATH "$ORIGIN/../lib")
            endif()
        endif()
    endforeach()
endif()

set(registry_dir "${AXENT_AXTP_SPEC_ROOT}/contract/mcp")
set(runtime_dir "${AXENT_THIRD_PARTY_DIR}/axtp-cpp-runtime")
set(runtime_manifest "${runtime_dir}/generated/axtp_generated_manifest.json")
set(registry_files)
foreach(registry IN ITEMS method_registry schema error_code)
    set(file "${registry_dir}/${registry}.generated.json")
    list(APPEND registry_files "${file}")
    file(SHA256 "${file}" ${registry}_sha256)
endforeach()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${runtime_manifest}" ${registry_files})
file(READ "${runtime_manifest}" metadata)
string(JSON runtime_version GET "${metadata}" runtime version)
string(JSON spec_version GET "${metadata}" axtpSpec version)
string(JSON spec_tag GET "${metadata}" axtpSpec tag)
string(JSON spec_commit GET "${metadata}" axtpSpec commit)
file(SHA256 "${runtime_manifest}" runtime_manifest_sha256)

# The generator records its input/runtime revision before committing its
# outputs. A recursive checkout can also identify the revision actually built.
set(runtime_commit_json null)
find_package(Git QUIET)
if(Git_FOUND AND EXISTS "${runtime_dir}/.git")
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${runtime_dir}" rev-parse --verify HEAD
        RESULT_VARIABLE git_status OUTPUT_VARIABLE runtime_commit OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    # Submodules normally use detached HEAD. Track its change even when an
    # update modifies C++ sources without changing the generated metadata.
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${runtime_dir}" rev-parse --absolute-git-dir
        OUTPUT_VARIABLE runtime_git_dir OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(EXISTS "${runtime_git_dir}/HEAD")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${runtime_git_dir}/HEAD")
    endif()
    if(git_status EQUAL 0 AND runtime_commit MATCHES "^[0-9a-f]+$")
        set(runtime_commit_json "\"${runtime_commit}\"")
    endif()
endif()
configure_file(manifest.json.in manifest.json @ONLY)

install(FILES
    "${PROJECT_SOURCE_DIR}/docs/dev/AXCTL_AGENT_GUIDE.md"
    "${PROJECT_SOURCE_DIR}/docs/dev/axctl-session-v1.schema.json"
    "${PROJECT_SOURCE_DIR}/config/axent.toml"
    "${CMAKE_CURRENT_BINARY_DIR}/manifest.json"
    ${registry_files}
    DESTINATION share/axctl COMPONENT AxentControl)
install(FILES examples/mock.requests.jsonl examples/mock.expected.jsonl
    DESTINATION share/axctl/examples COMPONENT AxentControl)

if(AXENT_BUILD_TESTING)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME axctl_installed_package
            COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/verify_install.py"
                    "${CMAKE_COMMAND}" "${CMAKE_BINARY_DIR}" "$<CONFIG>")
        set_tests_properties(axctl_installed_package PROPERTIES TIMEOUT 90)
    endif()
endif()
