add_library(axent_client STATIC src/client.cpp src/rpc_session.cpp src/local_activation.cpp src/start_installed_service.cpp)
if(WIN32)
    target_sources(axent_client PRIVATE src/local_process_windows.cpp)
    target_link_libraries(axent_client PRIVATE ws2_32 advapi32)
else()
    target_sources(axent_client PRIVATE src/local_process_posix.cpp)
endif()
target_include_directories(axent_client PRIVATE "${PROJECT_SOURCE_DIR}/common")
add_library(axent::client ALIAS axent_client)
target_compile_features(axent_client PUBLIC cxx_std_17)
target_include_directories(axent_client PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_link_libraries(axent_client PRIVATE axent::control_contract axtp::sdk ixwebsocket::ixwebsocket)
axent_enable_warnings(axent_client)

if(AXENT_BUILD_TESTING)
    add_executable(axent_local_client_test ../tests/client/local_client_test.cpp)
    target_link_libraries(axent_local_client_test PRIVATE axent::client ixwebsocket::ixwebsocket nlohmann_json::nlohmann_json)
    add_test(NAME axent_local_client_test COMMAND axent_local_client_test)

    add_executable(axent_multiplex_client_test ../tests/client/multiplex_test.cpp)
    target_link_libraries(axent_multiplex_client_test PRIVATE axent::client ixwebsocket::ixwebsocket nlohmann_json::nlohmann_json)
    add_test(NAME axent_multiplex_client_test COMMAND axent_multiplex_client_test)

    add_executable(axent_client_test ../tests/client/client_test.cpp)
    target_link_libraries(axent_client_test PRIVATE axent::client ixwebsocket::ixwebsocket nlohmann_json::nlohmann_json)
    add_test(NAME axent_client_test COMMAND axent_client_test)
endif()
