add_executable(axctl main.cpp)
target_compile_features(axctl PRIVATE cxx_std_17)
target_link_libraries(axctl PRIVATE axent::client nlohmann_json::nlohmann_json)
if(NOT DEFINED CMAKE_RUNTIME_OUTPUT_DIRECTORY)
    set_target_properties(axctl PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
endif()
axent_enable_warnings(axctl)

if(AXENT_BUILD_TESTING AND TARGET axentd)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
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
