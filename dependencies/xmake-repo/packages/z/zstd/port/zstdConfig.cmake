# The locked xmake port installs a static archive and public headers.
if(NOT TARGET zstd::libzstd_static)
    get_filename_component(_zstd_prefix "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
    set(_zstd_archive "${_zstd_prefix}/lib/libzstd.a")
    if(NOT EXISTS "${_zstd_archive}" OR NOT EXISTS "${_zstd_prefix}/include/zstd.h")
        message(FATAL_ERROR "Incomplete locked zstd installation at ${_zstd_prefix}")
    endif()
    add_library(zstd::libzstd_static STATIC IMPORTED)
    set_target_properties(zstd::libzstd_static PROPERTIES
        IMPORTED_LOCATION "${_zstd_archive}"
        INTERFACE_INCLUDE_DIRECTORIES "${_zstd_prefix}/include")
    unset(_zstd_archive)
    unset(_zstd_prefix)
endif()
