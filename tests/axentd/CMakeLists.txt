find_program(AXENT_NODE_EXECUTABLE node)
add_executable(axentd_discovery_scheduler_test discovery_scheduler_test.cpp)
target_link_libraries(axentd_discovery_scheduler_test PRIVATE axentd_discovery)
axent_enable_warnings(axentd_discovery_scheduler_test)
add_test(NAME axentd_discovery_scheduler_test
    COMMAND axentd_discovery_scheduler_test "${CMAKE_CURRENT_BINARY_DIR}/discovery-config-test")
set_tests_properties(axentd_discovery_scheduler_test PROPERTIES TIMEOUT 15)

if(AXENT_NODE_EXECUTABLE)
    execute_process(
        COMMAND "${AXENT_NODE_EXECUTABLE}" -p "typeof WebSocket"
        OUTPUT_VARIABLE axent_node_websocket
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    if(axent_node_websocket STREQUAL "function")
        add_test(NAME axentd_device_info_ws
            COMMAND "${AXENT_NODE_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/device_info_ws.mjs"
                    "$<TARGET_FILE:axentd>")
        set_tests_properties(axentd_device_info_ws PROPERTIES TIMEOUT 40)
    endif()
endif()

if(TARGET axent::client)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(TARGET axent::axdp_usb AND Python3_Interpreter_FOUND)
        set(api_catalog "${PROJECT_SOURCE_DIR}/adapters/axdp/api_catalog.json")
        set(reference_cases "${CMAKE_CURRENT_BINARY_DIR}/sdk_reference_cases.inc")
        add_custom_command(OUTPUT "${reference_cases}"
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/generate_sdk_reference.py" "${api_catalog}" "${reference_cases}"
            DEPENDS "${api_catalog}" generate_sdk_reference.py VERBATIM)
        add_executable(axentd_axdp_api_matrix axdp_api_matrix.cpp sdk_reference_frames.cpp "${reference_cases}")
        get_target_property(reference_includes axent_axdp_sdk INCLUDE_DIRECTORIES)
        target_include_directories(axentd_axdp_api_matrix SYSTEM PRIVATE "${CMAKE_CURRENT_BINARY_DIR}" ${reference_includes})
        target_compile_definitions(axentd_axdp_api_matrix PRIVATE AXDP_API=)
        target_include_directories(axentd_axdp_api_matrix PRIVATE
            "${PROJECT_SOURCE_DIR}/apps/axentd" "${PROJECT_SOURCE_DIR}/adapters/axdp")
        target_link_libraries(axentd_axdp_api_matrix PRIVATE axentd_device_info axent::client
            axent::axdp_usb axent::transport_hidapi)
        axent_enable_warnings(axentd_axdp_api_matrix)
        add_test(NAME axentd_axdp_api_matrix COMMAND axentd_axdp_api_matrix
            "${api_catalog}" "${CMAKE_CURRENT_BINARY_DIR}/api-matrix-devices.csv")
        set_tests_properties(axentd_axdp_api_matrix PROPERTIES TIMEOUT 120)
    endif()
    add_executable(axentd_multibinding_test multibinding_control_test.cpp)
    target_include_directories(axentd_multibinding_test PRIVATE "${PROJECT_SOURCE_DIR}/apps/axentd")
    target_link_libraries(axentd_multibinding_test PRIVATE axentd_device_info axent::libaxent axent::client ixwebsocket::ixwebsocket)
    axent_enable_warnings(axentd_multibinding_test)
    add_test(NAME axentd_multibinding_test COMMAND axentd_multibinding_test)
    set_tests_properties(axentd_multibinding_test PROPERTIES TIMEOUT 25)

    add_executable(axentd_info_routing_test info_routing_test.cpp)
    target_include_directories(axentd_info_routing_test PRIVATE "${PROJECT_SOURCE_DIR}/apps/axentd")
    target_link_libraries(axentd_info_routing_test PRIVATE axentd_device_info axent::libaxent axent::client)
    axent_enable_warnings(axentd_info_routing_test)
    add_test(NAME axentd_info_routing_test COMMAND axentd_info_routing_test)
    set_tests_properties(axentd_info_routing_test PROPERTIES TIMEOUT 30)
endif()

if(TARGET axent::client AND TARGET axent::axtp_adapter_test_support)
    if(TARGET axent::axdp_usb)
        add_executable(axentd_dual_sdk_test dual_sdk_control_test.cpp)
        target_include_directories(axentd_dual_sdk_test PRIVATE
            "${PROJECT_SOURCE_DIR}/apps/axentd" "${PROJECT_SOURCE_DIR}/adapters/axdp")
        target_link_libraries(axentd_dual_sdk_test PRIVATE axentd_device_info axent::client
            axent::axdp_usb axent::axtp_adapter_test_support axent::transport_hidapi)
        axent_enable_warnings(axentd_dual_sdk_test)
        add_test(NAME axentd_dual_sdk_test
            COMMAND axentd_dual_sdk_test "${CMAKE_CURRENT_BINARY_DIR}/dual-sdk-devices.csv")
        set_tests_properties(axentd_dual_sdk_test PROPERTIES TIMEOUT 20)
    endif()

    add_executable(axentd_session_cache_test session_cache_test.cpp)
    target_include_directories(axentd_session_cache_test PRIVATE "${PROJECT_SOURCE_DIR}/apps/axentd")
    target_link_libraries(axentd_session_cache_test PRIVATE axentd_device_info axent::client axent::axtp_adapter_test_support)
    axent_enable_warnings(axentd_session_cache_test)
    add_test(NAME axentd_session_cache_test COMMAND axentd_session_cache_test)
    set_tests_properties(axentd_session_cache_test PROPERTIES TIMEOUT 40)
endif()

if(TARGET axent::axdp_usb)
    add_executable(axentd_discovery_usb_test discovery_usb_test.cpp)
    target_link_libraries(axentd_discovery_usb_test PRIVATE
        axentd_discovery axent::axdp_usb axent::transport_hidapi)
    axent_enable_warnings(axentd_discovery_usb_test)
    add_test(NAME axentd_discovery_usb_test
        COMMAND axentd_discovery_usb_test "${CMAKE_CURRENT_BINARY_DIR}/discovery-usb-test.csv")
    set_tests_properties(axentd_discovery_usb_test PROPERTIES TIMEOUT 15)

    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME axentd_discovery_process
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/discovery_process_test.py"
                    "$<TARGET_FILE:axentd>")
        set_tests_properties(axentd_discovery_process PROPERTIES TIMEOUT 30)
    endif()
endif()


add_executable(axentd_generic_call_test generic_call_test.cpp)
target_include_directories(axentd_generic_call_test PRIVATE "${PROJECT_SOURCE_DIR}/apps/axentd")
target_link_libraries(axentd_generic_call_test PRIVATE axentd_device_info axent::libaxent ixwebsocket::ixwebsocket)
axent_enable_warnings(axentd_generic_call_test)
add_test(NAME axentd_generic_call_test COMMAND axentd_generic_call_test)
add_test(NAME axentd_admission_test COMMAND axentd_generic_call_test --admission)
set_tests_properties(axentd_generic_call_test axentd_admission_test PROPERTIES TIMEOUT 20)

if(TARGET axctl)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME axentd_device_groups_process
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/device_groups_process.py"
                    "$<TARGET_FILE:axentd>" "$<TARGET_FILE:axctl>")
        set_tests_properties(axentd_device_groups_process PROPERTIES TIMEOUT 20)
    endif()
endif()
