# Auracast receiver. Empty unless CONFIG_LE_AUDIO_BIS: every board builds
# this directory, and only the S3 with Bluetooth can use it. Requirements
# are fixed (they are resolved before Kconfig is), only the sources vary.
set(srcs)
if(CONFIG_LE_AUDIO_BIS)
  set(srcs "bis.c" "base.c" "sdu.c" "hci.c" "bis_ctrl.c" "bis_sink.c"
           "bis_crypt.c" "playout.c")
endif()
idf_component_register(SRCS ${srcs}
                       INCLUDE_DIRS "include"
                       REQUIRES bt esp_timer mbedtls
                       PRIV_REQUIRES liblc3 esp_hw_support heap)
if(NOT CONFIG_LE_AUDIO_BIS)
  return()
endif()

# The hooks replace calls between objects of libbtdm_app_flash.a, which go
# through the linker, so --wrap puts bis_ctrl.c in front of them.
target_link_libraries(${COMPONENT_LIB} INTERFACE
                      "-Wl,--wrap=r_lld_sync_start_eco"
                      "-Wl,--wrap=r_lld_rxdesc_check_hack"
                      "-Wl,--wrap=r_ke_msg_send"
                      "-Wl,--wrap=r_sch_prog_push")

# The offsets in bis_ctrl.c were read from one build of the controller;
# refuse any other.
idf_build_get_property(idf_path IDF_PATH)
set(btdm_lib
    "${idf_path}/components/bt/controller/lib_esp32c3_family/esp32s3/libbtdm_app_flash.a")
file(SHA256 "${btdm_lib}" btdm_sha)
set(btdm_expected_sha "871abb1796687e85d01abd10a8d9672d901ce3beae09665b992d644dc5687181")
if(NOT btdm_sha STREQUAL btdm_expected_sha)
  message(FATAL_ERROR
    "le_audio_bis: ${btdm_lib} is not the controller its hooks were written "
    "for (SHA-256 ${btdm_sha}). Re-check bis_ctrl.c against it first.")
endif()
