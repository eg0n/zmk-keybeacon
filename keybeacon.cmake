# Copyright (c) 2026 The TOTEM ZMK Contributors
# SPDX-License-Identifier: MIT
#
# KeyBeacon build snippet. A consuming shield adds exactly one line to its
# CMakeLists.txt:  include(<path-to-kit>/keybeacon.cmake)
# The feature links only for the central role when CONFIG_ZMK_KEYBEACON is set.
#
# v1.1.4+ : probe ZMK revision compatibility before compiling. See
#           cmake/zmk_compat.cmake.

include(${CMAKE_CURRENT_LIST_DIR}/cmake/zmk_compat.cmake)

if(CONFIG_ZMK_KEYBEACON AND CONFIG_ZMK_BLE AND CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    zephyr_library()
    zephyr_library_include_directories(${CMAKE_SOURCE_DIR}/include)
    zephyr_library_sources(${CMAKE_CURRENT_LIST_DIR}/keybeacon.c)
    zephyr_library_sources_ifdef(CONFIG_ZMK_KEYBEACON_USB ${CMAKE_CURRENT_LIST_DIR}/keybeacon_usb.c)
elseif(CONFIG_ZMK_KEYBEACON_USB)
    # Kconfig allows it wherever there is USB, but nothing above was compiled.
    message(WARNING "CONFIG_ZMK_KEYBEACON_USB is set, but KeyBeacon is only built for a split "
                    "central with BLE: this build has no KBP USB interface.")
endif()
