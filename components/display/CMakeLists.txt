# Display component
# Supports:
#   - OLED displays (SSD1306, SH1106, SSD1309, SH1107) via u8g2
#   - ST7789 TFT via esp_lcd + LVGL 9 (esp_lvgl_port)
#   - ILI9341 TFT via esp_lcd + u8g2 (MCH2022 badge, no LVGL)
#
# When disabled, only the stub is compiled.

set(ldfragments "")
if(CONFIG_DISPLAY_DRIVER_ST7789 OR CONFIG_DISPLAY_DRIVER_GC9A01)
    list(APPEND ldfragments "lvgl_mem.lf")
endif()

idf_component_register(
    SRCS "display_stub.c"
    INCLUDE_DIRS "include"
    LDFRAGMENTS ${ldfragments}
)

if(CONFIG_DISPLAY_ENABLED)
    if(CONFIG_DISPLAY_DRIVER_GC9A01)
        # Round 240x240 panel (flow3r badge): UI in round_ui.c, rendered with
        # Montserrat through LVGL's Tiny TTF.
        target_sources(${COMPONENT_LIB} PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/display_gc9a01.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/round_ui.c")
        # The font as a C array, written while configuring (see
        # scripts/gen_binary_c.py for why not target_add_binary_data()).
        idf_build_get_property(python PYTHON)
        set(ttf "${CMAKE_CURRENT_SOURCE_DIR}/fonts/Montserrat-Medium.ttf")
        set(ttf_c "${CMAKE_CURRENT_BINARY_DIR}/montserrat_ttf.c")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                     "${ttf}")
        execute_process(
            COMMAND ${python} "${PROJECT_DIR}/scripts/gen_binary_c.py"
                    "${ttf}" "${ttf_c}" montserrat_ttf
            RESULT_VARIABLE ttf_result)
        if(NOT ttf_result EQUAL 0)
            message(FATAL_ERROR "Embedding the display font failed")
        endif()
        target_sources(${COMPONENT_LIB} PRIVATE "${ttf_c}")
        target_link_libraries(${COMPONENT_LIB} PRIVATE
            idf::esp_lcd
            idf::esp_driver_gpio
            idf::esp_driver_spi
            idf::esp_driver_ledc
            idf::esp_timer
            idf::esp_wifi
            idf::esp_app_format
            idf::espressif__esp_lvgl_port)
    elseif(CONFIG_DISPLAY_DRIVER_ILI9341)
        # MCH2022 badge: an RGB565 frame in PSRAM drawn by mch2022/gfx.c and
        # mch2022/ui.c (host-rendered by tests/mch2022_ui), with Saira
        # Condensed from scripts/gen_mch2022_fonts.py embedded as blobs.
        target_sources(${COMPONENT_LIB} PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/display_ili9341.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/mch2022/cover.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/mch2022/eq.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/mch2022/eq_store.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/mch2022/gfx.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/mch2022/menu.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/mch2022/ui.c")
        target_include_directories(${COMPONENT_LIB} PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/mch2022")
        # As C arrays written while configuring, like the flow3r font.
        idf_build_get_property(python PYTHON)
        foreach(font r13 r15 r16 r18 r20 r22 r24 r26 r28 r30 r38 s10 s11 s12 s13
                     m12 l58)
            set(bin "${CMAKE_CURRENT_SOURCE_DIR}/mch2022/fonts/${font}.bin")
            set(bin_c "${CMAKE_CURRENT_BINARY_DIR}/mch2022_font_${font}.c")
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                         "${bin}")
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
            idf::dac_tas58xx
            idf::esp_lcd
            idf::esp_driver_gpio
            idf::esp_driver_spi
            idf::esp_timer
            idf::esp_wifi)
    elseif(CONFIG_DISPLAY_DRIVER_ST7789)
        target_sources(${COMPONENT_LIB} PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/display_st7789.c")
        target_link_libraries(${COMPONENT_LIB} PRIVATE
            idf::esp_lcd
            idf::esp_driver_gpio
            idf::esp_driver_spi
            idf::esp_timer
            idf::espressif__esp_lvgl_port
            idf::spiffs_storage)
    else()
        target_sources(${COMPONENT_LIB} PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/display.c")
        target_link_libraries(${COMPONENT_LIB} PRIVATE
            idf::u8g2
            idf::u8g2-hal-esp-idf
            idf::esp_timer)
    endif()

    target_include_directories(${COMPONENT_LIB} PRIVATE
        "${PROJECT_DIR}/main/rtsp"
        "${PROJECT_DIR}/main/audio"
        "${PROJECT_DIR}/main/network"
        "${PROJECT_DIR}/main/sendspin"
        "${PROJECT_DIR}/main"
        "${PROJECT_DIR}/components/boards"
        "${PROJECT_DIR}/components/board_utils"
        "${CMAKE_CURRENT_SOURCE_DIR}"
    )
endif()
