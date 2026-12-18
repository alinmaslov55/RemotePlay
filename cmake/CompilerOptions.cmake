add_library(rp_perf_flags INTERFACE)
add_library(RemotePlay::PerfFlags ALIAS rp_perf_flags)

if(WIN32)
    target_compile_definitions(
        rp_perf_flags
        INTERFACE
            WIN32_LEAN_AND_MEAN
            NOMINMAX
            UNICODE
            _UNICODE
    )
endif()

# Strip RP_LOG_TRACE at compile time in Release builds (0 instructions, 0 icache footprint)
target_compile_definitions(
    rp_perf_flags
    INTERFACE
        $<$<CONFIG:Release>:RP_COMPILE_MIN_LOG_LEVEL=1>
)

if(MSVC)
    # Enable AVX2/SSE4.2 optimizations in optimized builds
    target_compile_options(
        rp_perf_flags
        INTERFACE
            $<$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>:/arch:AVX2>
            $<$<CONFIG:Release>:/Gw>
    )

    if(RP_ENABLE_PROFILING_SYMBOLS)
        # Retain full PDB debug info even in Release + LTO builds for ETW/WPA/VTune profiling
        target_compile_options(
            rp_perf_flags
            INTERFACE
                $<$<CONFIG:Release>:/Zi>
        )
        target_link_options(
            rp_perf_flags
            INTERFACE
                $<$<CONFIG:Release>:/DEBUG>
                $<$<CONFIG:Release>:/OPT:REF>
                $<$<CONFIG:Release>:/OPT:ICF>
        )
    endif()

    if(RP_ENABLE_ASAN)
        target_compile_options(rp_perf_flags INTERFACE /fsanitize=address)
        target_compile_definitions(
            rp_perf_flags
            INTERFACE
                _DISABLE_VECTOR_ANNOTATION
                _DISABLE_STRING_ANNOTATION
        )
        target_link_options(rp_perf_flags INTERFACE /INCREMENTAL:NO)
    endif()
else()
    target_compile_options(
        rp_perf_flags
        INTERFACE
            $<$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>:-mavx2 -mfma>
    )
    if(RP_ENABLE_ASAN)
        target_compile_options(rp_perf_flags INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(rp_perf_flags INTERFACE -fsanitize=address,undefined)
    endif()
endif()
