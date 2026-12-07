#----------------------------------------------------------------
# Generated CMake target import file for configuration "RelWithDebInfo".
#----------------------------------------------------------------

# Commands may need to know the format version.
set(CMAKE_IMPORT_FILE_VERSION 1)

# Import target "rgtp::rgtp_shared" for configuration "RelWithDebInfo"
set_property(TARGET rgtp::rgtp_shared APPEND PROPERTY IMPORTED_CONFIGURATIONS RELWITHDEBINFO)
set_target_properties(rgtp::rgtp_shared PROPERTIES
  IMPORTED_IMPLIB_RELWITHDEBINFO "${_IMPORT_PREFIX}/lib/rgtp.lib"
  IMPORTED_LOCATION_RELWITHDEBINFO "${_IMPORT_PREFIX}/bin/rgtp.dll"
  )

list(APPEND _cmake_import_check_targets rgtp::rgtp_shared )
list(APPEND _cmake_import_check_files_for_rgtp::rgtp_shared "${_IMPORT_PREFIX}/lib/rgtp.lib" "${_IMPORT_PREFIX}/bin/rgtp.dll" )

# Import target "rgtp::rgtp_static" for configuration "RelWithDebInfo"
set_property(TARGET rgtp::rgtp_static APPEND PROPERTY IMPORTED_CONFIGURATIONS RELWITHDEBINFO)
set_target_properties(rgtp::rgtp_static PROPERTIES
  IMPORTED_LINK_INTERFACE_LANGUAGES_RELWITHDEBINFO "C"
  IMPORTED_LOCATION_RELWITHDEBINFO "${_IMPORT_PREFIX}/lib/rgtp_static.lib"
  )

list(APPEND _cmake_import_check_targets rgtp::rgtp_static )
list(APPEND _cmake_import_check_files_for_rgtp::rgtp_static "${_IMPORT_PREFIX}/lib/rgtp_static.lib" )

# Commands beyond this point should not need to know the version.
set(CMAKE_IMPORT_FILE_VERSION)
