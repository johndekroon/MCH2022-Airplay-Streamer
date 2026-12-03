set( SRC_FILES
    "main.c"
    "alac_magic_cookie.c"
    "settings.c"
    "audio/audio_receiver.c"
    "audio/audio_stream.c"
    "audio/audio_stream_realtime.c"
    "audio/rtp_resend.c"
    "audio/audio_stream_buffered.c"
    "audio/audio_decoder.c"
    "audio/audio_buffer.c"
    "audio/audio_timing.c"
    "audio/audio_epoch.c"
    "audio/audio_clock_map.c"
    "audio/audio_timeline.c"
    "audio/audio_scheduler.c"
    "audio/audio_engine_v2.c"
    "audio/audio_decode_worker.c"
    "audio/audio_crypto.c"
    "audio/audio_resample.c"
    "rtsp/rtsp_server.c"
    "rtsp/rtsp_conn.c"
    "rtsp/rtsp_message.c"
    "rtsp/rtsp_handlers.c"
    "rtsp/rtsp_fairplay.c"
    "rtsp/rtsp_crypto.c"
    "rtsp/rtsp_remote.c"
    "rtsp/rtsp_rsa.c"
    "plist/plist_xml.c"
    "plist/bplist_parser.c"
    "plist/bplist_builder.c"
    "plist/base64.c"
    "hap/hap.c"
    "hap/hap_pair_verify.c"
    "hap/hap_pair_setup.c"
    "hap/hap_crypto.c"
    "hap/srp.c"
    "hap/tlv8.c"
    "network/wifi.c"
    "network/mdns_airplay.c"
    "network/ptp_clock.c"
    "network/ntp_clock.c"
    "network/socket_utils.c"
    "network/web_server.c"
    "network/dns_server.c"
    "network/log_stream.c"
    "playback_control.c"
    "playback_events.c"
    "dacp_client.c"
)

# audio_output_common.c carries weak defaults for the optional entry points.
list(APPEND SRC_FILES "audio/audio_output_common.c")
list(APPEND SRC_FILES "audio/audio_output.c")
list(APPEND SRC_FILES "audio/audio_delay.c")
list(APPEND SRC_FILES "audio/audio_eq.c")

# Bluetooth A2DP sink (only available on ESP32 with Classic BT)
if(CONFIG_BT_A2DP_ENABLE)
    list(APPEND SRC_FILES "audio/a2dp_sink.c")
    list(APPEND SRC_FILES "bt_coex.c")
endif()

# Ethernet: QEMU's OpenCores MAC, for the emulator build
if(CONFIG_ETH_USE_OPENETH)
    list(APPEND SRC_FILES "network/ethernet.c")
endif()

# Sendspin player role (WebSocket + its own playout timeline)
if(CONFIG_SENDSPIN_ENABLE)
    list(APPEND SRC_FILES "sendspin/sendspin.c")
    list(APPEND SRC_FILES "sendspin/sendspin_noise.c")
    list(APPEND SRC_FILES "sendspin/sendspin_psk.c")
    list(APPEND SRC_FILES "sendspin/sendspin_cpace.c")
    list(APPEND SRC_FILES "sendspin/sendspin_time.c")
    list(APPEND SRC_FILES "sendspin/sendspin_player.c")
endif()

set( INC_DIRS
    "." 
    "audio" 
    "rtsp" 
    "plist" 
    "hap" 
    "network"
    "sendspin"
)

set( DEPS
    esp_driver_gpio
    esp_driver_spi
    nvs_flash
    esp_wifi
    esp_netif
    esp_event
    esp_ringbuf
    esp_driver_i2s
    esp_timer
    esp_http_server
    esp_http_client
    app_update
    cjson
    mbedtls
    esp_driver_ledc
    boards
    biquad
    display
    audio-resampler
    esp_eth
    bt
)

idf_component_register(
    SRCS ${SRC_FILES}
    INCLUDE_DIRS ${INC_DIRS}
    PRIV_REQUIRES ${DEPS}
)

# The web UI is served from the firmware itself. Generated while configuring
# rather than as a build step: PlatformIO compiles from CMake's file list and
# never runs custom commands. A changed page re-runs the configuration.
idf_build_get_property(python PYTHON)
file(GLOB www_files "${PROJECT_DIR}/data/www/*")
set(www_gen "${PROJECT_DIR}/scripts/gen_www_embedded.py")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             ${www_files} "${www_gen}")
set(www_c "${CMAKE_CURRENT_BINARY_DIR}/www_embedded.c")
execute_process(
    COMMAND ${python} "${www_gen}" "${PROJECT_DIR}/data/www" "${www_c}"
    RESULT_VARIABLE www_result)
if(NOT www_result EQUAL 0)
    message(FATAL_ERROR "Embedding the web UI failed")
endif()
target_sources(${COMPONENT_LIB} PRIVATE "${www_c}")

# Counts what the mDNS component queues and drops (mdns_airplay_diag()): it
# drops silently when its action queue is full. Also counts its service timer
# runs, and reads its responder state through the private headers.
target_link_libraries(${COMPONENT_LIB} INTERFACE
                      "-Wl,--wrap=mdns_priv_queue_action"
                      "-Wl,--wrap=mdns_priv_send_packets")
idf_component_get_property(mdns_dir espressif__mdns COMPONENT_DIR)
target_include_directories(${COMPONENT_LIB} PRIVATE "${mdns_dir}/private_include")
