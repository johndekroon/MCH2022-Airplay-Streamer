# The badge's ILI9341: an RGB565 frame in PSRAM drawn by mch2022/gfx.c and
# mch2022/ui.c (host-rendered by tests/mch2022_ui), with Saira Condensed from
# scripts/gen_mch2022_fonts.py embedded as blobs.
idf_component_register(
    SRCS "display_ili9341.c"
         "mch2022/cover.c"
         "mch2022/eq.c"
         "mch2022/eq_store.c"
         "mch2022/gfx.c"
         "mch2022/menu.c"
         "mch2022/ui.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "mch2022"
)

# As C arrays written while configuring (see scripts/gen_binary_c.py for why
# not target_add_binary_data()).
idf_build_get_property(python PYTHON)
foreach(font r13 r15 r16 r18 r20 r22 r24 r26 r28 r30 r38 s10 s11 s12 s13 m12 l58)
    set(bin "${CMAKE_CURRENT_SOURCE_DIR}/mch2022/fonts/${font}.bin")
    set(bin_c "${CMAKE_CURRENT_BINARY_DIR}/mch2022_font_${font}.c")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${bin}")
    execute_process(
        COMMAND ${python} "${PROJECT_DIR}/scripts/gen_binary_c.py"
                "${bin}" "${bin_c}" mch2022_font_${font}
        RESULT_VARIABLE font_result)
    if(NOT font_result EQUAL 0)
        message(FATAL_ERROR "Embedding font ${font} failed")
    endif()
    target_sources(${COMPONENT_LIB} PRIVATE "${bin_c}")
endforeach()

target_link_libraries(${COMPONENT_LIB} PRIVATE
    idf::nvs_flash
    idf::esp_app_format
    idf::esp_http_server
    idf::biquad
    idf::esp_lcd
    idf::esp_driver_gpio
    idf::esp_driver_spi
    idf::esp_timer
    idf::esp_wifi)

target_include_directories(${COMPONENT_LIB} PRIVATE
    "${PROJECT_DIR}/main/rtsp"
    "${PROJECT_DIR}/main/audio"
    "${PROJECT_DIR}/main/network"
    "${PROJECT_DIR}/main/sendspin"
    "${PROJECT_DIR}/main"
    "${PROJECT_DIR}/components/boards"
    "${PROJECT_DIR}/components/boards/mch2022"
)
