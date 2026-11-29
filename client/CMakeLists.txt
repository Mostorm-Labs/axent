add_library(axent_client STATIC src/client.cpp)
add_library(axent::client ALIAS axent_client)
target_compile_features(axent_client PUBLIC cxx_std_17)
target_include_directories(axent_client PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_link_libraries(axent_client PRIVATE axent::control_contract axtp::sdk ixwebsocket::ixwebsocket)
axent_enable_warnings(axent_client)

if(AXENT_BUILD_TESTING)
    add_executable(axent_client_test ../tests/client/client_test.cpp)
    target_link_libraries(axent_client_test PRIVATE axent::client ixwebsocket::ixwebsocket nlohmann_json::nlohmann_json)
    add_test(NAME axent_client_test COMMAND axent_client_test)
endif()
