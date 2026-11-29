find_program(AXENT_NODE_EXECUTABLE node)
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
    add_executable(axentd_info_routing_test info_routing_test.cpp)
    target_include_directories(axentd_info_routing_test PRIVATE "${PROJECT_SOURCE_DIR}/apps/axentd")
    target_link_libraries(axentd_info_routing_test PRIVATE axentd_device_info axent::libaxent axent::client)
    axent_enable_warnings(axentd_info_routing_test)
    add_test(NAME axentd_info_routing_test COMMAND axentd_info_routing_test)
    set_tests_properties(axentd_info_routing_test PROPERTIES TIMEOUT 30)
endif()

if(TARGET axent::client AND TARGET axent::axtp_adapter_test_support)
    add_executable(axentd_session_cache_test session_cache_test.cpp)
    target_include_directories(axentd_session_cache_test PRIVATE "${PROJECT_SOURCE_DIR}/apps/axentd")
    target_link_libraries(axentd_session_cache_test PRIVATE axentd_device_info axent::client axent::axtp_adapter_test_support)
    axent_enable_warnings(axentd_session_cache_test)
    add_test(NAME axentd_session_cache_test COMMAND axentd_session_cache_test)
    set_tests_properties(axentd_session_cache_test PROPERTIES TIMEOUT 40)
endif()
