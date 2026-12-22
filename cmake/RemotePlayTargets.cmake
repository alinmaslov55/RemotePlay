include_guard(GLOBAL)

#[[
  rp_add_module(
      NAME <target_name>
      ALIAS <alias_suffix>
      [DIR <subdir_under_src>]
      [EXCLUDE_NON_WIN32_REGEX <regex>]
      [EXTRA_WIN32_DIRS <dir1> ...]
      [EXTRA_SOURCES <file1> ...]
      [INCLUDE_DIRS <dir1> ...]
      [SYSTEM_INCLUDE_DIRS <dir1> ...]
      [LINK_DIRS <dir1> ...]
      [PUBLIC_LIBS <lib1> ...]
      [PRIVATE_LIBS <lib1> ...]
      [WIN32_LIBS <lib1> ...]
  )

  Creates a static library target backed by CONFIGURE_DEPENDS directory globs:
    - <DIR>/*.cpp                       (all platforms, minus EXCLUDE_NON_WIN32_REGEX on non-WIN32)
    - <DIR>/windows/*.cpp               (WIN32 only)
    - <EXTRA_WIN32_DIRS>/*.cpp          (WIN32 only)
    - *_win.cpp inside <DIR>/           (automatically treated as WIN32-only)
]]
function(rp_add_module)
    set(options "")
    set(one_value_args NAME ALIAS DIR EXCLUDE_NON_WIN32_REGEX)
    set(multi_value_args
        EXTRA_WIN32_DIRS
        EXTRA_SOURCES
        INCLUDE_DIRS
        SYSTEM_INCLUDE_DIRS
        LINK_DIRS
        PUBLIC_LIBS
        PRIVATE_LIBS
        WIN32_LIBS
    )
    cmake_parse_arguments(ARG "${options}" "${one_value_args}" "${multi_value_args}" ${ARGN})

    if(NOT ARG_NAME OR NOT ARG_ALIAS)
        message(FATAL_ERROR "rp_add_module requires NAME and ALIAS")
    endif()

    if(NOT ARG_DIR)
        string(REGEX REPLACE "^rp_" "" ARG_DIR "${ARG_NAME}")
    endif()

    file(GLOB _rp_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/${ARG_DIR}/*.cpp")

    if(NOT WIN32)
        list(FILTER _rp_sources EXCLUDE REGEX "_win\\.cpp$")
        if(ARG_EXCLUDE_NON_WIN32_REGEX)
            list(FILTER _rp_sources EXCLUDE REGEX "${ARG_EXCLUDE_NON_WIN32_REGEX}")
        endif()
    else()
        file(GLOB _rp_win_sources CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/${ARG_DIR}/windows/*.cpp"
        )
        list(APPEND _rp_sources ${_rp_win_sources})

        foreach(_extra_dir IN LISTS ARG_EXTRA_WIN32_DIRS)
            file(GLOB _rp_extra_sources CONFIGURE_DEPENDS
                "${CMAKE_CURRENT_SOURCE_DIR}/${_extra_dir}/*.cpp"
            )
            list(APPEND _rp_sources ${_rp_extra_sources})
        endforeach()
    endif()

    if(ARG_EXTRA_SOURCES)
        list(APPEND _rp_sources ${ARG_EXTRA_SOURCES})
    endif()

    list(SORT _rp_sources)

    if(NOT _rp_sources)
        message(FATAL_ERROR "rp_add_module(${ARG_NAME}): no sources found in '${ARG_DIR}'")
    endif()

    add_library(${ARG_NAME} STATIC ${_rp_sources})
    add_library(RemotePlay::${ARG_ALIAS} ALIAS ${ARG_NAME})

    target_include_directories(${ARG_NAME} PUBLIC "${PROJECT_SOURCE_DIR}/include")
    if(ARG_INCLUDE_DIRS)
        target_include_directories(${ARG_NAME} PRIVATE ${ARG_INCLUDE_DIRS})
    endif()
    if(ARG_SYSTEM_INCLUDE_DIRS)
        target_include_directories(${ARG_NAME} SYSTEM PRIVATE ${ARG_SYSTEM_INCLUDE_DIRS})
    endif()
    if(ARG_LINK_DIRS)
        target_link_directories(${ARG_NAME} PRIVATE ${ARG_LINK_DIRS})
    endif()

    target_link_libraries(
        ${ARG_NAME}
        PUBLIC
            RemotePlay::Warnings
            RemotePlay::PerfFlags
            ${ARG_PUBLIC_LIBS}
        PRIVATE
            ${ARG_PRIVATE_LIBS}
    )

    if(WIN32 AND ARG_WIN32_LIBS)
        target_link_libraries(${ARG_NAME} PRIVATE ${ARG_WIN32_LIBS})
    endif()
endfunction()
