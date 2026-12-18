execute_process(COMMAND git describe --always --tags --dirty
                OUTPUT_VARIABLE ADF_VER
                OUTPUT_STRIP_TRAILING_WHITESPACE
                WORKING_DIRECTORY ${CMAKE_CURRENT_LIST_DIR})
add_definitions(-DADF_VER=\"${ADF_VER}\")

if(NOT DEFINED ENV{IDF_PATH})
set(ENV{IDF_PATH} "$ENV{ADF_PATH}/esp-idf/")
endif()
set(EXTRA_COMPONENT_DIRS ${EXTRA_COMPONENT_DIRS} $ENV{ADF_PATH}/components)

# Oneye SDKs live outside ESP-ADF as top-level submodules of the superproject.
# The directory names use underscores, so the ESP-IDF component names are
# oneye_dev_sdk / oneye_link_sdk (not the old hyphenated names).
foreach(_oneye_sdk oneye_dev_sdk oneye_link_sdk)
    if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/../${_oneye_sdk}/CMakeLists.txt")
        list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../${_oneye_sdk}")
    endif()
endforeach()
