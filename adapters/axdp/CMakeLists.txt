# Build the shipped SDK runtime only. Its standalone project also builds its
# own HID library and device-selection tools; Axent supplies the exact carrier.
enable_language(C)
get_filename_component(axent_root "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(sdk "${AXENT_AXDP_ROOT}")
set(sdk_sources axdp_utils bin_parser device_accessor_impl dfu_helper fbf_helper hid_device
    human_interface_handler message_engine message_receiver message_recv_handler
    message_send_handler message_send_handler_ex message_sender protocol_message)
list(TRANSFORM sdk_sources PREPEND "${sdk}/src/")
list(TRANSFORM sdk_sources APPEND ".cpp")
add_library(axent_axdp_sdk STATIC ${sdk_sources}
    "${sdk}/third_party/crc/src/crcccitt.c" "${sdk}/third_party/md5/src/md5.c"
    "${sdk}/third_party/md5/src/md5++.cpp")
target_compile_features(axent_axdp_sdk PRIVATE cxx_std_17)
set(sdk_includes "${sdk}/include" "${sdk}/src" "${sdk}/common"
    "${sdk}/third_party/crc/include" "${sdk}/third_party/md5/include" "${sdk}" "${axent_root}")
target_include_directories(axent_axdp_sdk PRIVATE ${sdk_includes})
# An embedder may already link its own libaxdp/libcrc/MD5. Hidden visibility
# alone does not isolate static archive symbols at final link time.
target_compile_definitions(axent_axdp_sdk PRIVATE AXDP_API= axdp=axent_bundled_axdp
    FbfHelper=AxentBundledAxdpFbfHelper)
foreach(symbol awxlog crc_ccitt_1d0f crc_ccitt_ffff crc_xmodem crc_xmodem_update
        update_crc_ccitt update_crc_ccitt_string MD5Init MD5Update MD5Final MD5Transform
        md5_calc md52str str2md5)
    target_compile_definitions(axent_axdp_sdk PRIVATE ${symbol}=axent_bundled_axdp_${symbol})
endforeach()
target_link_libraries(axent_axdp_sdk PRIVATE hidapi::hidapi)
set_target_properties(axent_axdp_sdk PROPERTIES CXX_VISIBILITY_PRESET hidden
    C_VISIBILITY_PRESET hidden POSITION_INDEPENDENT_CODE ON)
add_library(axent_axdp_usb STATIC axdp_usb.cpp usb_catalog.cpp native_channel.cpp sdk_codec.cpp exchange.cpp)
add_library(axent::axdp_usb ALIAS axent_axdp_usb)
target_compile_features(axent_axdp_usb PUBLIC cxx_std_17)
target_include_directories(axent_axdp_usb PUBLIC include)
target_include_directories(axent_axdp_usb SYSTEM PRIVATE ${sdk_includes})
target_link_libraries(axent_axdp_usb PUBLIC axent::libaxent PRIVATE axent::transport_hidapi axent::control_contract axent_axdp_sdk)
target_compile_definitions(axent_axdp_usb PRIVATE AXDP_API=)
axent_enable_warnings(axent_axdp_usb)
if(AXENT_BUILD_TESTING)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME axdp_sdk_api_inventory
            COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/adapters/axdp/sdk_api_inventory_test.py")
    endif()
    add_executable(axdp_sdk_api_args_test ../../tests/adapters/axdp/sdk_api_args_test.cpp)
    target_include_directories(axdp_sdk_api_args_test PRIVATE .)
    target_link_libraries(axdp_sdk_api_args_test PRIVATE axent::axdp_usb axent::transport_hidapi)
    add_test(NAME axdp_sdk_api_args_test COMMAND axdp_sdk_api_args_test)
    add_executable(axdp_sdk_carrier_test ../../tests/adapters/axdp/sdk_carrier_test.cpp)
    target_include_directories(axdp_sdk_carrier_test PRIVATE .)
    target_link_libraries(axdp_sdk_carrier_test PRIVATE axent::axdp_usb axent::transport_hidapi)
    add_test(NAME axdp_sdk_carrier_test COMMAND axdp_sdk_carrier_test)
    add_executable(axdp_usb_provider_test ../../tests/adapters/axdp/usb_provider_test.cpp)
    target_include_directories(axdp_usb_provider_test PRIVATE .)
    target_link_libraries(axdp_usb_provider_test PRIVATE axent::axdp_usb axent::transport_hidapi)
    add_test(NAME axdp_usb_provider_test COMMAND axdp_usb_provider_test)
endif()
