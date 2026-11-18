cmake_minimum_required(VERSION 3.22.1)
# Only the Auracast receiver's own components, not the whole firmware's.
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../components/le_audio_bis"
                         "${CMAKE_CURRENT_LIST_DIR}/../../components/liblc3")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(le_audio_bis_spike)
