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
    src/rtp/rfc4571_framer.cpp
    src/rtp/rtp_reorder.cpp
    src/rtp/rtp_tcp_passive_receiver.cpp
    src/rtp/rtp_udp_receiver.cpp
)
target_include_directories(gw_rtp PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(gw_rtp PUBLIC gw_reactor gw_compile_options)

add_library(gw_demux STATIC
    src/demux/ps_demuxer.cpp
)
target_include_directories(gw_demux PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(gw_demux PUBLIC gw_compile_options)

add_library(gw_common STATIC
    src/common/base64.cpp
    src/common/md5.cpp
    src/common/config.cpp
)
target_include_directories(gw_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(gw_common PUBLIC gw_compile_options)

add_library(gw_sip STATIC
    src/sip/sip_message.cpp
    src/sip/sip_auth.cpp
    src/sip/sdp.cpp
    src/sip/catalog.cpp
    src/sip/device_manager.cpp
    src/sip/sip_server.cpp
)
target_include_directories(gw_sip PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(gw_sip PUBLIC gw_common gw_reactor gw_compile_options)

add_library(gw_media STATIC
    src/media/media_source.cpp
    src/media/stream_session.cpp
    src/media/stream_manager.cpp
)
target_include_directories(gw_media PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(gw_media PUBLIC gw_demux gw_rtp gw_sip gw_reactor gw_compile_options)

add_library(gw_http_flv STATIC
    src/http_flv/flv_muxer.cpp
    src/http_flv/http_codec.cpp
    src/http_flv/http_server.cpp
)
target_include_directories(gw_http_flv PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(gw_http_flv PUBLIC gw_media gw_sip gw_reactor gw_compile_options)

add_library(gw_rtsp STATIC
    src/rtsp/rtsp_sdp.cpp
    src/rtsp/rtsp_codec.cpp
    src/rtsp/h264_rtp_packetizer.cpp
    src/rtsp/h265_rtp_packetizer.cpp
    src/rtsp/g711_rtp_packetizer.cpp
    src/rtsp/rtcp_sr.cpp
    src/rtsp/rtsp_server.cpp
)
target_include_directories(gw_rtsp PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(gw_rtsp PUBLIC gw_common gw_media gw_rtp gw_reactor gw_compile_options)

add_library(gw_sim_core STATIC
    tools/gb_simulator/ps_rtp_packetizer.cpp
    tools/gb_simulator/sim_catalog.cpp
    tools/gb_simulator/gb_simulator.cpp
)
target_include_directories(gw_sim_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/tools/gb_simulator ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(gw_sim_core PUBLIC gw_rtp gw_sip gw_common gw_reactor gw_compile_options)

add_library(gw_app STATIC
    src/app/gateway_app.cpp
)
target_include_directories(gw_app PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(gw_app PUBLIC gw_http_flv gw_rtsp gw_media gw_sip gw_rtp gw_common gw_reactor gw_compile_options)

add_executable(gb28181_gateway src/main.cpp)
target_link_libraries(gb28181_gateway PRIVATE gw_app)

add_executable(gb_simulator tools/gb_simulator/main.cpp)
target_link_libraries(gb_simulator PRIVATE gw_sim_core)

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

add_executable(test_h264_utils tests/test_h264_utils.cpp)
target_link_libraries(test_h264_utils PRIVATE gw_demux)
add_test(NAME h264_utils COMMAND test_h264_utils)

add_executable(test_h265_utils tests/test_h265_utils.cpp)
target_link_libraries(test_h265_utils PRIVATE gw_demux)
add_test(NAME h265_utils COMMAND test_h265_utils)

add_executable(test_ps_demuxer tests/test_ps_demuxer.cpp)
target_link_libraries(test_ps_demuxer PRIVATE gw_demux)
add_test(NAME ps_demuxer COMMAND test_ps_demuxer)

add_executable(test_rtp_to_ps_demux tests/test_rtp_to_ps_demux.cpp)
target_link_libraries(test_rtp_to_ps_demux PRIVATE gw_rtp gw_demux)
add_test(NAME rtp_to_ps_demux COMMAND test_rtp_to_ps_demux)

add_executable(test_common_sip_codec tests/test_common_sip_codec.cpp)
target_link_libraries(test_common_sip_codec PRIVATE gw_common gw_sip)
add_test(NAME common_sip_codec COMMAND test_common_sip_codec)

add_executable(test_device_manager tests/test_device_manager.cpp)
target_link_libraries(test_device_manager PRIVATE gw_common gw_sip)
add_test(NAME device_manager COMMAND test_device_manager)

add_executable(test_sip_server tests/test_sip_server.cpp)
target_link_libraries(test_sip_server PRIVATE gw_common gw_sip gw_reactor)
add_test(NAME sip_server COMMAND test_sip_server)

add_executable(test_sip_invite_dialog tests/test_sip_invite_dialog.cpp)
target_link_libraries(test_sip_invite_dialog PRIVATE gw_common gw_sip gw_reactor)
add_test(NAME sip_invite_dialog COMMAND test_sip_invite_dialog)

add_executable(test_media_source tests/test_media_source.cpp)
target_link_libraries(test_media_source PRIVATE gw_media)
add_test(NAME media_source COMMAND test_media_source)

add_executable(test_stream_manager tests/test_stream_manager.cpp)
target_link_libraries(test_stream_manager PRIVATE gw_media gw_sip gw_rtp gw_demux gw_reactor)
add_test(NAME stream_manager COMMAND test_stream_manager)

add_executable(test_flv_muxer tests/test_flv_muxer.cpp)
target_link_libraries(test_flv_muxer PRIVATE gw_http_flv)
add_test(NAME flv_muxer COMMAND test_flv_muxer)

add_executable(test_http_codec tests/test_http_codec.cpp)
target_link_libraries(test_http_codec PRIVATE gw_http_flv)
add_test(NAME http_codec COMMAND test_http_codec)

add_executable(test_http_flv_server tests/test_http_flv_server.cpp)
target_link_libraries(test_http_flv_server PRIVATE gw_http_flv gw_media gw_sip gw_rtp gw_demux gw_reactor)
add_test(NAME http_flv_server COMMAND test_http_flv_server)

add_executable(test_gb_simulator_rtp tests/test_gb_simulator_rtp.cpp)
target_link_libraries(test_gb_simulator_rtp PRIVATE gw_sim_core gw_rtp)
add_test(NAME gb_simulator_rtp COMMAND test_gb_simulator_rtp)

add_executable(test_gb_simulator_v2 tests/test_gb_simulator_v2.cpp)
target_link_libraries(test_gb_simulator_v2 PRIVATE gw_sim_core gw_sip gw_common)
add_test(NAME gb_simulator_v2 COMMAND test_gb_simulator_v2)

add_executable(test_gateway_e2e tests/test_gateway_e2e.cpp)
target_link_libraries(test_gateway_e2e PRIVATE gw_app gw_sim_core gw_http_flv gw_demux gw_reactor)
add_test(NAME gateway_e2e COMMAND test_gateway_e2e)

add_executable(test_rfc4571_sdp tests/test_rfc4571_sdp.cpp)
target_link_libraries(test_rfc4571_sdp PRIVATE gw_rtp gw_sip gw_http_flv gw_common)
add_test(NAME rfc4571_sdp COMMAND test_rfc4571_sdp)

add_executable(test_rtp_tcp_passive tests/test_rtp_tcp_passive.cpp)
target_link_libraries(test_rtp_tcp_passive PRIVATE gw_rtp gw_reactor)
add_test(NAME rtp_tcp_passive COMMAND test_rtp_tcp_passive)

add_executable(test_tcp_passive_e2e tests/test_tcp_passive_e2e.cpp)
target_link_libraries(test_tcp_passive_e2e PRIVATE gw_app gw_http_flv gw_media gw_sip gw_rtp gw_demux gw_reactor)
add_test(NAME tcp_passive_e2e COMMAND test_tcp_passive_e2e)

add_executable(test_catalog_codec tests/test_catalog_codec.cpp)
target_link_libraries(test_catalog_codec PRIVATE gw_sip gw_common)
add_test(NAME catalog_codec COMMAND test_catalog_codec)

add_executable(test_sip_catalog tests/test_sip_catalog.cpp)
target_link_libraries(test_sip_catalog PRIVATE gw_sip gw_common gw_reactor)
add_test(NAME sip_catalog COMMAND test_sip_catalog)

add_executable(test_catalog_multichannel_e2e tests/test_catalog_multichannel_e2e.cpp)
target_link_libraries(test_catalog_multichannel_e2e PRIVATE gw_app gw_http_flv gw_media gw_sip gw_rtp gw_demux gw_reactor)
add_test(NAME catalog_multichannel_e2e COMMAND test_catalog_multichannel_e2e)

add_executable(test_rtsp_sdp_base64 tests/test_rtsp_sdp_base64.cpp)
target_link_libraries(test_rtsp_sdp_base64 PRIVATE gw_rtsp gw_common gw_media gw_demux)
add_test(NAME rtsp_sdp_base64 COMMAND test_rtsp_sdp_base64)

add_executable(test_rtsp_codec tests/test_rtsp_codec.cpp)
target_link_libraries(test_rtsp_codec PRIVATE gw_rtsp gw_rtp gw_common)
add_test(NAME rtsp_codec COMMAND test_rtsp_codec)

add_executable(test_h264_rtp_packetizer tests/test_h264_rtp_packetizer.cpp)
target_link_libraries(test_h264_rtp_packetizer PRIVATE gw_rtsp gw_media gw_demux gw_rtp gw_common)
add_test(NAME h264_rtp_packetizer COMMAND test_h264_rtp_packetizer)

add_executable(test_h265_rtp_packetizer tests/test_h265_rtp_packetizer.cpp)
target_link_libraries(test_h265_rtp_packetizer PRIVATE gw_rtsp gw_media gw_demux gw_rtp gw_common)
add_test(NAME h265_rtp_packetizer COMMAND test_h265_rtp_packetizer)

add_executable(test_g711_rtp_rtcp tests/test_g711_rtp_rtcp.cpp)
target_link_libraries(test_g711_rtp_rtcp PRIVATE gw_rtsp gw_media gw_rtp gw_common)
add_test(NAME g711_rtp_rtcp COMMAND test_g711_rtp_rtcp)

add_executable(test_rtsp_server tests/test_rtsp_server.cpp)
target_link_libraries(test_rtsp_server PRIVATE gw_app gw_http_flv gw_rtsp gw_media gw_sip gw_rtp gw_demux gw_common gw_reactor)
add_test(NAME rtsp_server COMMAND test_rtsp_server)
