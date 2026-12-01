function(peek_apply_compiler_settings target_name)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE
            /std:c++23preview
            /W4
            /WX
            /permissive-
            /utf-8
            /Zc:__cplusplus
            /Zc:preprocessor
            /EHsc
            /MP
        )
        target_compile_definitions(${target_name} PRIVATE
            UNICODE
            _UNICODE
            NOMINMAX
            WIN32_LEAN_AND_MEAN
            _WIN32_WINNT=0x0A00
        )
        if(PEEK_ENABLE_ASAN)
            target_compile_options(${target_name} PRIVATE /fsanitize=address)
        endif()
    endif()
endfunction()
