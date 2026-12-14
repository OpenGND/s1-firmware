cmake_minimum_required(VERSION 3.16)

# Include shared OpenGND components (opengnd_board_power, opengnd_fw_switcher, opengnd_lcd_hil, opengnd_utf8_font, opengnd_webota, opengnd_skin_runtime)
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../components")
set(PROJECT_VER "1.1.1")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(opengnd_offline_recorder)

# Work around GCC 15 -Werror=restrict false-positive on shared component buffer offsets without modifying components/
if(TARGET __idf_opengnd_lcd_hil)
    target_compile_options(__idf_opengnd_lcd_hil PRIVATE -Wno-error=restrict)
endif()
