# SPDX-License-Identifier: Apache-2.0
# Also works with toolchains (including vcpkg) without pkg-config.
if(NOT TARGET WirelinkBackend::libusb)
  find_path(WIRELINK_LIBUSB_INCLUDE_DIR libusb.h PATH_SUFFIXES libusb-1.0)
  find_library(WIRELINK_LIBUSB_LIBRARY NAMES usb-1.0 libusb-1.0)
  if(WIRELINK_LIBUSB_INCLUDE_DIR AND WIRELINK_LIBUSB_LIBRARY)
    add_library(WirelinkBackend::libusb UNKNOWN IMPORTED)
    set_target_properties(WirelinkBackend::libusb PROPERTIES
      IMPORTED_LOCATION "${WIRELINK_LIBUSB_LIBRARY}"
      INTERFACE_INCLUDE_DIRECTORIES "${WIRELINK_LIBUSB_INCLUDE_DIR}")
  endif()
endif()
