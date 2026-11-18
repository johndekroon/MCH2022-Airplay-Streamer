# Google's liblc3 v1.1.3 (Apache-2.0, see LICENSE), unmodified; only the
# Auracast receiver needs it, so the sources build only with it.
set(srcs)
if(CONFIG_LE_AUDIO_BIS)
  set(srcs "src/attdet.c" "src/bits.c" "src/bwdet.c" "src/energy.c"
           "src/lc3.c" "src/ltpf.c" "src/mdct.c" "src/plc.c" "src/sns.c"
           "src/spec.c" "src/tables.c" "src/tns.c")
endif()
idf_component_register(SRCS ${srcs}
                       INCLUDE_DIRS "include"
                       PRIV_INCLUDE_DIRS "src")
if(CONFIG_LE_AUDIO_BIS)
  target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -Wno-unused-parameter
                         -Wno-sign-compare)
endif()
