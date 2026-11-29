add_library(axentd_device_info STATIC device_info_control.cpp)
# The daemon produces cancellable operations for the deferred AXTP handler.
# Keep producer internals private to this in-tree target.
target_include_directories(axentd_device_info PRIVATE "${PROJECT_SOURCE_DIR}/src/core" "${PROJECT_SOURCE_DIR}/common")
target_link_libraries(axentd_device_info PRIVATE axent::libaxent axent::axtp_control_endpoint ixwebsocket::ixwebsocket)
axent_enable_warnings(axentd_device_info)

add_executable(axentd main.cpp)
target_link_libraries(axentd PRIVATE axent_websocket_control axentd_device_info)
if(NOT DEFINED CMAKE_RUNTIME_OUTPUT_DIRECTORY)
    set_target_properties(axentd PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
endif()
axent_enable_warnings(axentd)
