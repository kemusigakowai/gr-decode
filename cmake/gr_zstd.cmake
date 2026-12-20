if(NOT TARGET gr_zstd::zstd)
  find_path(GR_ZSTD_INCLUDE_DIR NAMES zstd.h REQUIRED)
  find_library(GR_ZSTD_LIBRARY NAMES zstd libzstd REQUIRED)
  add_library(gr_zstd::zstd UNKNOWN IMPORTED)
  set_target_properties(gr_zstd::zstd PROPERTIES
    IMPORTED_LOCATION "${GR_ZSTD_LIBRARY}"
    INTERFACE_INCLUDE_DIRECTORIES "${GR_ZSTD_INCLUDE_DIR}")
endif()
