find_program(SPIRV_COMPILER NAMES glslc HINTS Vulkan::glslc REQUIRED)
message(STATUS "Using '${SPIRV_COMPILER}' as SPIRV compiler.")

function(compile_shaders target glsl_sources)
    set(multi_value_args "SHADER_COMPILER_MACROS" "SHADER_INCLUDE_DIRECTORIES")
    cmake_parse_arguments(
        arg_compile_shaders
        "" # we have no options
        "" # we have no one-value args
        "${multi_value_args}"
        ${ARGN}
    )

    set(shader_macros)
    foreach(macro IN LISTS arg_compile_shaders_SHADER_COMPILER_MACROS)
        list(APPEND shader_macros "-D${macro}")
    endforeach()

    set(include_directories)
    foreach(dir IN LISTS arg_compile_shaders_SHADER_INCLUDE_DIRECTORIES)
        list(APPEND include_directories "-I${dir}")
    endforeach()

    set(compiled_outputs)
    foreach(glsl_source ${glsl_sources})
        get_filename_component(base "${glsl_source}" NAME_WLE)
        get_filename_component(ext "${glsl_source}" EXT)
        
        set(out "${CMAKE_CURRENT_BINARY_DIR}/${base}${ext}.inl")
        set(dep "${out}.d")

        add_custom_command(
            OUTPUT "${out}"
            COMMAND "${SPIRV_COMPILER}" -mfmt=num ${include_flags} ${shader_macros}
                    -MD -MF "${dep}" -MT "${out}.tmp"
                    "${glsl_source}" -o "${out}.tmp"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${out}.tmp" "${out}"
            COMMAND "${CMAKE_COMMAND}" -E rm -f "${out}.tmp"
            DEPFILE "${dep}"
            DEPENDS "${glsl_source}"
            VERBATIM
            COMMENT "Compiling shader ${glsl_source} -> ${out}"
        )

        list(APPEND compiled_outputs "${out}")
    endforeach(glsl_source)

    add_custom_target(${target}_shaders DEPENDS ${compiled_outputs})
    add_dependencies(${target} ${target}_shaders)

    target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/")
endfunction()
