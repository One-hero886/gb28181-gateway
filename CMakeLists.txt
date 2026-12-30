cmake_minimum_required(VERSION 3.16)
project(gb28181_gateway VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# CONTEXT.md §6: ASan/UBSan enabled by default during development
option(ENABLE_ASAN "Enable AddressSanitizer and UndefinedBehaviorSanitizer" ON)

add_library(gw_compile_options INTERFACE)
target_compile_options(gw_compile_options INTERFACE -Wall -Wextra -Wpedantic)
if(ENABLE_ASAN)
    target_compile_options(gw_compile_options INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
    target_link_options(gw_compile_options INTERFACE -fsanitize=address,undefined)
endif()

add_library(gw_reactor STATIC
    src/reactor/event_loop.cpp
)
target_include_directories(gw_reactor PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(gw_reactor PUBLIC gw_compile_options)

add_library(gw_rtp STATIC
    src/rtp/port_pool.cpp
    src/rtp/rtp_reorder.cpp
    src/rtp/rtp_udp_receiver.cpp
)
target_include_directories(gw_rtp PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(gw_rtp PUBLIC gw_reactor gw_compile_options)

enable_testing()

add_executable(test_rtp_packet tests/test_rtp_packet.cpp)
target_link_libraries(test_rtp_packet PRIVATE gw_rtp)
add_test(NAME rtp_packet COMMAND test_rtp_packet)

add_executable(test_rtp_reorder tests/test_rtp_reorder.cpp)
target_link_libraries(test_rtp_reorder PRIVATE gw_rtp)
add_test(NAME rtp_reorder COMMAND test_rtp_reorder)

add_executable(test_event_loop_rtp tests/test_event_loop_rtp.cpp)
target_link_libraries(test_event_loop_rtp PRIVATE gw_rtp gw_reactor)
add_test(NAME event_loop_rtp COMMAND test_event_loop_rtp)
