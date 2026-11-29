add_executable(axctl main.cpp session.cpp)
target_compile_features(axctl PRIVATE cxx_std_17)
target_link_libraries(axctl PRIVATE axent::client nlohmann_json::nlohmann_json)
if(NOT DEFINED CMAKE_RUNTIME_OUTPUT_DIRECTORY)
    set_target_properties(axctl PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
endif()
axent_enable_warnings(axctl)

if(AXENT_BUILD_TESTING AND TARGET axentd)
    add_executable(axctl_session_test ../../tests/axctl/session_test.cpp session.cpp)
    target_include_directories(axctl_session_test PRIVATE .)
    target_link_libraries(axctl_session_test PRIVATE axent::client nlohmann_json::nlohmann_json)
    axent_enable_warnings(axctl_session_test)
    add_test(NAME axctl_session_test COMMAND axctl_session_test)
    set_tests_properties(axctl_session_test PROPERTIES TIMEOUT 15)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME axctl_catalog_session_e2e
            COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/axctl/catalog_session_e2e.py"
                    "$<TARGET_FILE:axentd>" "$<TARGET_FILE:axctl>")
        set_tests_properties(axctl_catalog_session_e2e PROPERTIES TIMEOUT 60)
        add_test(NAME axctl_device_info_e2e
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/axctl/device_info_e2e.py"
                    "$<TARGET_FILE:axentd>" "$<TARGET_FILE:axctl>")
        set_tests_properties(axctl_device_info_e2e PROPERTIES TIMEOUT 65)
        add_test(NAME axctl_local_activation_e2e
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/axctl/local_activation_e2e.py"
                    "$<TARGET_FILE:axentd>" "$<TARGET_FILE:axctl>")
        set_tests_properties(axctl_local_activation_e2e PROPERTIES TIMEOUT 65)
    endif()
endif()
