include_guard(GLOBAL)

#[[
  rp_add_hlsl_shaders(
      OUT_VAR <output_list_var>
      SRC_DIR <shader_source_dir>
      OUT_DIR <generated_header_dir>
      SPECS   "<file>|<profile>|<entry>|<var>|<header>[|<define1;define2>]" ...
  )

  Finds fxc once, tracks all *.hlsli headers via CONFIGURE_DEPENDS, emits add_custom_command
  rules for every shader variant, and appends every generated header path to <OUT_VAR>.
]]
function(rp_add_hlsl_shaders)
    set(one_value_args OUT_VAR SRC_DIR OUT_DIR)
    set(multi_value_args SPECS)
    cmake_parse_arguments(ARG "" "${one_value_args}" "${multi_value_args}" ${ARGN})

    if(NOT ARG_OUT_VAR OR NOT ARG_SRC_DIR OR NOT ARG_OUT_DIR)
        message(FATAL_ERROR "rp_add_hlsl_shaders requires OUT_VAR, SRC_DIR, and OUT_DIR")
    endif()

    find_program(
        RP_FXC_EXECUTABLE
        NAMES fxc fxc.exe
        HINTS "$ENV{WindowsSdkDir}bin/$ENV{WindowsSDKVersion}x64"
        REQUIRED
    )
    file(MAKE_DIRECTORY "${ARG_OUT_DIR}")
    file(GLOB _shader_includes CONFIGURE_DEPENDS "${ARG_SRC_DIR}/*.hlsli")

    set(_generated_headers "")
    foreach(_spec IN LISTS ARG_SPECS)
        string(REPLACE "|" ";" _fields "${_spec}")
        list(LENGTH _fields _field_count)
        if(_field_count LESS 5 OR _field_count GREATER 6)
            message(FATAL_ERROR "Invalid HLSL shader spec '${_spec}' (expected 5 or 6 '|'-separated fields)")
        endif()

        list(GET _fields 0 _hlsl_file)
        list(GET _fields 1 _profile)
        list(GET _fields 2 _entry)
        list(GET _fields 3 _symbol)
        list(GET _fields 4 _out_header)

        set(_define_flags "")
        if(_field_count EQUAL 6)
            list(GET _fields 5 _raw_defines)
            string(REPLACE "," ";" _defs "${_raw_defines}")
            foreach(_def IN LISTS _defs)
                list(APPEND _define_flags "/D${_def}")
            endforeach()
        endif()

        set(_src_path "${ARG_SRC_DIR}/${_hlsl_file}")
        set(_out_path "${ARG_OUT_DIR}/${_out_header}")

        add_custom_command(
            OUTPUT "${_out_path}"
            COMMAND
                "${RP_FXC_EXECUTABLE}" /nologo /T "${_profile}" /O3
                ${_define_flags}
                /E "${_entry}" /Vn "${_symbol}"
                /Fh "${_out_path}" "${_src_path}"
            DEPENDS "${_src_path}" ${_shader_includes}
            COMMENT "Compiling HLSL shader ${_hlsl_file} (${_profile}:${_entry} -> ${_out_header})"
            VERBATIM
        )
        list(APPEND _generated_headers "${_out_path}")
    endforeach()

    set(${ARG_OUT_VAR} "${_generated_headers}" PARENT_SCOPE)
endfunction()
