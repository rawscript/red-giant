#----------------------------------------------------------------
# Generated CMake target import file for configuration "Debug".
#----------------------------------------------------------------

# Commands may need to know the format version.
set(CMAKE_IMPORT_FILE_VERSION 1)

# Import target "rgtp::rgtp_shared" for configuration "Debug"
set_property(TARGET rgtp::rgtp_shared APPEND PROPERTY IMPORTED_CONFIGURATIONS DEBUG)
set_target_properties(rgtp::rgtp_shared PROPERTIES
  IMPORTED_IMPLIB_DEBUG "${_IMPORT_PREFIX}/lib/rgtp.lib"
  IMPORTED_LOCATION_DEBUG "${_IMPORT_PREFIX}/bin/rgtp.dll"
  )

list(APPEND _cmake_import_check_targets rgtp::rgtp_shared )
list(APPEND _cmake_import_check_files_for_rgtp::rgtp_shared "${_IMPORT_PREFIX}/lib/rgtp.lib" "${_IMPORT_PREFIX}/bin/rgtp.dll" )

# Import target "rgtp::rgtp_static" for configuration "Debug"
set_property(TARGET rgtp::rgtp_static APPEND PROPERTY IMPORTED_CONFIGURATIONS DEBUG)
set_target_properties(rgtp::rgtp_static PROPERTIES
  IMPORTED_LINK_INTERFACE_LANGUAGES_DEBUG "C"
  IMPORTED_LOCATION_DEBUG "${_IMPORT_PREFIX}/lib/rgtp_static.lib"
  )

list(APPEND _cmake_import_check_targets rgtp::rgtp_static )
list(APPEND _cmake_import_check_files_for_rgtp::rgtp_static "${_IMPORT_PREFIX}/lib/rgtp_static.lib" )

# Commands beyond this point should not need to know the version.
set(CMAKE_IMPORT_FILE_VERSION)
