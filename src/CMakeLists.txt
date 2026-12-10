include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/cvars.cmake)

add_library(libultraship STATIC)
set_target_properties(libultraship PROPERTIES PREFIX "")
set_property(TARGET libultraship PROPERTY CXX_STANDARD 20)
# Need to set C11 for libgfxd (_Alignas)
set_property(TARGET libultraship PROPERTY C_STANDARD 11)
set_target_properties(libultraship PROPERTIES ENABLE_EXPORTS TRUE)
set_target_properties(libultraship PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS TRUE)
set(INCLUDE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../include)
option(USE_OPENGLES "Enable GLES3" OFF)
option(GFX_DEBUG_DISASSEMBLER "Enable libgfxd" OFF)

if (CMAKE_SYSTEM_NAME STREQUAL "Windows" AND NOT XBOX_UWP)
use_props(${PROJECT_NAME} "${CMAKE_CONFIGURATION_TYPES}" "${DEFAULT_CXX_PROPS}")
endif()

#=================== Top-Level ===================

configure_file( ${CMAKE_CURRENT_SOURCE_DIR}/ship/install_config.h.in ${CMAKE_CURRENT_BINARY_DIR}/ship/install_config.h @ONLY)

# Embed default_context.json into a header at configure time.
file(READ ${CMAKE_CURRENT_SOURCE_DIR}/ship/default_context.json DEFAULT_CONTEXT_JSON)
configure_file( ${CMAKE_CURRENT_SOURCE_DIR}/ship/default_context_json.h.in ${CMAKE_CURRENT_BINARY_DIR}/ship/default_context_json.h @ONLY)

if(ENABLE_SCRIPTING)
    file(GLOB SCRIPT_PUB_KEYS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/../keys/script/*.pem")
    set(EMBEDDED_KEYS_HEADER ${CMAKE_CURRENT_BINARY_DIR}/ship/DefaultKeys.h)
    set(GEN_KEYS_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../tools/generate_keys_header.cpp")
    get_filename_component(EMBEDDED_KEYS_DIR ${EMBEDDED_KEYS_HEADER} DIRECTORY)

    if(CMAKE_CROSSCOMPILING)
        # Cross-compiling: build the tool with the host C++ compiler so it can run on the build machine.
        find_program(HOST_CXX_COMPILER NAMES c++ clang++ g++ REQUIRED)
        set(GEN_KEYS_HOST_EXE "${CMAKE_CURRENT_BINARY_DIR}/generate_keys_header_host")
        if(CMAKE_HOST_WIN32)
            set(GEN_KEYS_HOST_EXE "${GEN_KEYS_HOST_EXE}.exe")
        endif()

        add_custom_command(
            OUTPUT "${GEN_KEYS_HOST_EXE}"
            COMMAND ${HOST_CXX_COMPILER} -std=c++17 -o "${GEN_KEYS_HOST_EXE}" "${GEN_KEYS_SRC}"
            DEPENDS "${GEN_KEYS_SRC}"
            COMMENT "Compiling generate_keys_header for host..."
        )

        add_custom_command(
            OUTPUT ${EMBEDDED_KEYS_HEADER}
            COMMAND ${CMAKE_COMMAND} -E make_directory ${EMBEDDED_KEYS_DIR}
            COMMAND "${GEN_KEYS_HOST_EXE}" ${EMBEDDED_KEYS_HEADER} ${SCRIPT_PUB_KEYS}
            DEPENDS "${GEN_KEYS_HOST_EXE}" ${SCRIPT_PUB_KEYS}
            COMMENT "Generating DefaultKeys.h from keys in /keys/script/"
            VERBATIM
        )
    else()
        add_executable(generate_keys_header "${GEN_KEYS_SRC}")
        set_target_properties(generate_keys_header PROPERTIES CXX_STANDARD 17)

        if(APPLE)
            set_target_properties(generate_keys_header PROPERTIES
                CODE_SIGNING_ALLOWED NO
                CODE_SIGNING_REQUIRED NO
                XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED "NO"
                XCODE_ATTRIBUTE_CODE_SIGNING_REQUIRED "NO"
                XCODE_ATTRIBUTE_CODE_SIGN_IDENTITY ""
                XCODE_ATTRIBUTE_DEVELOPMENT_TEAM ""
            )
        endif()

        add_custom_command(
            OUTPUT ${EMBEDDED_KEYS_HEADER}
            COMMAND ${CMAKE_COMMAND} -E make_directory ${EMBEDDED_KEYS_DIR}
            COMMAND generate_keys_header ${EMBEDDED_KEYS_HEADER} ${SCRIPT_PUB_KEYS}
            DEPENDS generate_keys_header ${SCRIPT_PUB_KEYS}
            COMMENT "Generating DefaultKeys.h from keys in /keys/script/"
            VERBATIM
        )
    endif()

    add_custom_target(GenerateScriptKeys DEPENDS ${EMBEDDED_KEYS_HEADER})
    add_dependencies(libultraship GenerateScriptKeys)
endif()

#=================== Fast ===================

add_subdirectory("fast")

#=================== LUS ===================

add_subdirectory("libultraship")

#=================== Ship ===================

add_subdirectory("ship")

if (CMAKE_SYSTEM_NAME STREQUAL "Darwin" OR CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/ship/utils/AppleFolderManager.mm PROPERTIES COMPILE_FLAGS -fno-objc-arc)
endif()

if (CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/ship/utils/macUtils.mm PROPERTIES COMPILE_FLAGS -fno-objc-arc)
endif()

#=================== Packages & Includes ===================

target_include_directories(libultraship
    PRIVATE ${CMAKE_CURRENT_BINARY_DIR}
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${INCLUDE_DIR} ${ADDITIONAL_LIB_INCLUDES}
)

#=================== Linking ===================
if(INCLUDE_MPQ_SUPPORT)
    if (NOT CMAKE_SYSTEM_NAME STREQUAL "NintendoSwitch" AND NOT CMAKE_SYSTEM_NAME STREQUAL "Windows" AND NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
        target_link_libraries(libultraship PUBLIC "$<LINK_LIBRARY:WHOLE_ARCHIVE,storm>")
    else()
        target_link_libraries(libultraship PUBLIC storm)
    endif()
endif()

target_link_libraries(libultraship
    PUBLIC ImGui
)

if (XBOX_UWP)
    target_link_libraries(libultraship PUBLIC d3d11 dxgi d3dcompiler)
endif()

target_link_libraries(libultraship PRIVATE stb)

if (CMAKE_SYSTEM_NAME STREQUAL "NintendoSwitch" AND GHOSTSHIP_SWITCH_DEKO3D)
    target_compile_definitions(libultraship PUBLIC GHOSTSHIP_SWITCH_DEKO3D)
    target_link_libraries(libultraship PRIVATE uam_private deko3d)

    # Embed the version-matched template set so existing port archives work.
    set(DK_SHADER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/fast/shaders/deko3d")
    set(DK_SHADER_INC "${CMAKE_CURRENT_BINARY_DIR}/fast/deko3d_shaders.inc")
    file(WRITE "${DK_SHADER_INC}" "")
    function(embed_deko3d_shader name path)
        set(shader "${DK_SHADER_DIR}/${path}")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${shader}")
        file(READ "${shader}" content)
        file(APPEND "${DK_SHADER_INC}" "constexpr char ${name}[] = R\"DKTPL(${content})DKTPL\";\n")
    endfunction()
    embed_deko3d_shader(kDefaultShader default.shader.glsl)
    embed_deko3d_shader(kDefaultShaderCommon include/common.glsli)
    embed_deko3d_shader(kDefaultShaderVertex include/fast3d_vs.glsli)
    embed_deko3d_shader(kDefaultShaderPalette include/palette.glsli)

    if (NOT GHOSTSHIP_SWITCH_TRACE)
        get_target_property(prepared_prism_source prism SOURCE_DIR)
        include(fast/backends/deko3d_builtin_ready_inputs.cmake)
        set(prepared_shader_inputs_match ON)
        foreach(input IN LISTS prepared_shader_inputs)
            string(REPLACE "|" ";" input "${input}")
            list(GET input 0 input_path)
            list(GET input 1 expected_hash)
            if (NOT input_path STREQUAL DK_SHADER_INC)
                set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${input_path}")
            endif()
            if (NOT EXISTS "${input_path}")
                set(prepared_shader_inputs_match OFF)
                break()
            endif()
            file(SHA256 "${input_path}" actual_hash)
            if (NOT actual_hash STREQUAL expected_hash)
                set(prepared_shader_inputs_match OFF)
                break()
            endif()
        endforeach()
        if (prepared_shader_inputs_match)
            set_property(SOURCE fast/backends/gfx_deko3d.cpp APPEND PROPERTY
                COMPILE_DEFINITIONS GHOSTSHIP_BUILTIN_SHADER_READY)
            message(STATUS "deko3d prepared shader inputs verified")
        else()
            message(STATUS "deko3d prepared shaders disabled because source inputs changed")
        endif()
    endif()
endif()

if (GFX_DEBUG_DISASSEMBLER)
    target_link_libraries(libultraship PRIVATE libgfxd)
endif()

find_package(libzip REQUIRED)
target_link_libraries(libultraship PRIVATE libzip::zip)

find_package(nlohmann_json REQUIRED)
target_link_libraries(libultraship PUBLIC nlohmann_json::nlohmann_json)

find_package(tinyxml2 REQUIRED)
target_link_libraries(libultraship PUBLIC tinyxml2::tinyxml2)

find_package(spdlog REQUIRED)
target_link_libraries(libultraship PUBLIC spdlog::spdlog)

if (CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    set(THREADS_PREFER_PTHREAD_FLAG ON)
    find_package(Threads REQUIRED)
    target_link_libraries(libultraship PRIVATE Threads::Threads)
    find_library(COCOA Cocoa)
    target_link_libraries(libultraship PRIVATE ${COCOA})

endif()

if (CMAKE_SYSTEM_NAME STREQUAL "Darwin" OR CMAKE_SYSTEM_NAME STREQUAL "iOS")
    find_Library(OSX_FOUNDATION Foundation)
    find_Library(OSX_AVFOUNDATION AVFoundation)
    find_library(METAL Metal)
    find_library(QUARTZCORE QuartzCore)
    find_library(COREAUDIO CoreAudio)
    find_library(AUDIOTOOLBOX AudioToolbox)
    target_link_libraries(libultraship PRIVATE ${OSX_FOUNDATION} ${OSX_AVFOUNDATION} ${METAL} ${QUARTZCORE} ${COREAUDIO} ${AUDIOTOOLBOX} ${CMAKE_DL_LIBS})
endif()

if (USE_OPENGLES)
    if (CMAKE_SYSTEM_NAME STREQUAL "Android")
        find_library(OPENGLES_LIBRARY GLESv3)
        target_link_libraries(libultraship PRIVATE GLESv3)
    elseif(CMAKE_SYSTEM_NAME STREQUAL "OpenBSD")
        target_link_libraries(libultraship PRIVATE OpenGL::GLES2)
    else()
        find_library(OPENGLES_LIBRARY GLESv2)
        target_link_libraries(libultraship PRIVATE GLESv2)
    endif()
endif()

target_link_libraries(libultraship PUBLIC prism monocypher)

if (LUS_ENABLE_VULKAN)
    target_compile_definitions(libultraship PUBLIC ENABLE_VULKAN)
    target_link_libraries(libultraship PUBLIC Vulkan::Vulkan)
    if(TARGET Vulkan::shaderc_shared)
        target_link_libraries(libultraship PUBLIC Vulkan::shaderc_shared)
    elseif(TARGET Vulkan::shaderc_combined)
        target_link_libraries(libultraship PUBLIC Vulkan::shaderc_combined)
    endif()
    if(MSVC)
        # Load the Vulkan loader (and shaderc) on first use instead of at process start,
        # so PCs without a Vulkan driver (no vulkan-1.dll) can still launch and use DX11/OpenGL.
        target_link_options(libultraship PUBLIC "/DELAYLOAD:vulkan-1.dll")
        if(TARGET Vulkan::shaderc_shared)
            target_link_options(libultraship PUBLIC "/DELAYLOAD:shaderc_shared.dll")
        endif()
        target_link_libraries(libultraship PUBLIC delayimp)
    endif()
endif()

if(ENABLE_SCRIPTING)
    target_compile_definitions(libultraship PUBLIC ENABLE_SCRIPTING)
    if(ENABLE_TCC_COMPILER AND ANDROID)
        target_link_libraries(libultraship PUBLIC libtcc)
        add_dependencies(libultraship libtcc1)
    elseif(ENABLE_TCC_COMPILER)
        target_link_libraries(libultraship PUBLIC libtcc libtcc1)
    else()
        target_compile_definitions(libultraship PUBLIC DISABLE_TCC_COMPILER)
    endif()
endif()

if(DISABLE_DLL_LOADER)
    target_compile_definitions(libultraship PUBLIC DISABLE_DLL_LOADER)
endif()

#=================== Compile Options & Defs ===================

if(INCLUDE_PROFILING)
    target_compile_definitions(libultraship PUBLIC INCLUDE_PROFILING)
endif()

if(COMPONENT_THREAD_SAFE)
    target_compile_definitions(libultraship PUBLIC COMPONENT_THREAD_SAFE)
endif()

target_compile_definitions(libultraship PRIVATE ${GBI_UCODE})

if (WIN32)
    target_compile_definitions(${PROJECT_NAME} PRIVATE
        WIN32
        _CRT_SECURE_NO_WARNINGS
        ENABLE_DX11
        NOMINMAX
    )
    if (NOT XBOX_UWP)
        target_compile_definitions(${PROJECT_NAME} PRIVATE _CONSOLE)
    endif()
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Darwin" OR CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set_target_properties(${PROJECT_NAME} PROPERTIES
        XCODE_ATTRIBUTE_CLANG_ENABLE_OBJC_ARC YES
    )
endif()

set(SPDLOG_LEVEL_TRACE 0)
set(SPDLOG_LEVEL_DEBUG 1)
set(SPDLOG_LEVEL_INFO 2)
set(SPDLOG_LEVEL_WARN 3)
set(SPDLOG_LEVEL_ERROR 4)
set(SPDLOG_LEVEL_CRITICAL 5)
set(SPDLOG_LEVEL_OFF 6)
set(LOG_LEVELS "SPDLOG_LEVEL_TRACE;SPDLOG_LEVEL_DEBUG;SPDLOG_LEVEL_INFO;SPDLOG_LEVEL_WARN;SPDLOG_LEVEL_ERROR;SPDLOG_LEVEL_CRITICAL;SPDLOG_LEVEL_OFF")
set(SPDLOG_MIN_CUTOFF SPDLOG_LEVEL_TRACE CACHE STRING "The minimum log level that will be available to a build. Can be overridden in cmake or in InitLogging")
set_property(CACHE SPDLOG_MIN_CUTOFF PROPERTY STRINGS ${LOG_LEVELS})
if(NOT SPDLOG_MIN_CUTOFF IN_LIST LOG_LEVELS)
    message(FATAL_ERROR "SPDLOG_MIN_CUTOFF must be one of ${LOG_LEVELS}")
endif()

if (CMAKE_SYSTEM_NAME STREQUAL "iOS")
    target_compile_definitions(libultraship PRIVATE
        $<$<CONFIG:Debug>:_DEBUG>
        $<$<NOT:$<CONFIG:Debug>>:NDEBUG>
        SPDLOG_ACTIVE_LEVEL=${SPDLOG_MIN_CUTOFF}
        __IOS__
    )

    set_xcode_property(${PROJECT_NAME} PRODUCT_BUNDLE_IDENTIFIER ${BUNDLE_ID} All)

    if(NOT SIGN_LIBRARY)
        set_target_properties(${PROJECT_NAME} PROPERTIES
            XCODE_ATTRIBUTE_CODE_SIGN_IDENTITY ""
            XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED "NO"
        )

        if(TARGET SDL2)
            set_target_properties(SDL2 PROPERTIES
                XCODE_ATTRIBUTE_CODE_SIGN_IDENTITY ""
                XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED "NO"
            )
        endif()

        set_target_properties(zip PROPERTIES
            XCODE_ATTRIBUTE_CODE_SIGN_IDENTITY ""
            XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED "NO"
        )
    endif()
else()
    target_compile_definitions(libultraship PRIVATE
        $<$<NOT:$<BOOL:${XBOX_UWP}>>:ENABLE_OPENGL>
        $<$<CONFIG:Debug>:_DEBUG>
        $<$<NOT:$<CONFIG:Debug>>:NDEBUG>
        SPDLOG_ACTIVE_LEVEL=${SPDLOG_MIN_CUTOFF}
        $<$<BOOL:${USE_OPENGLES}>:USE_OPENGLES>
        $<$<BOOL:${GFX_DEBUG_DISASSEMBLER}>:GFX_DEBUG_DISASSEMBLER>
    )
endif()

if(MSVC)
    target_compile_options(libultraship PRIVATE
        $<$<CONFIG:Debug>:
            /Od;
            /Oi-
        >
        $<$<CONFIG:Release>:
            /Oi;
            /Gy
        >
        /permissive-;
        /MP;
        /sdl;
        /W3;
        ${DEFAULT_CXX_DEBUG_INFORMATION_FORMAT};
        ${DEFAULT_CXX_EXCEPTION_HANDLING};
    )
    target_link_options(libultraship PRIVATE
        $<$<CONFIG:Release>:
            /OPT:REF;
            /OPT:ICF
        >
        /SUBSYSTEM:CONSOLE
    )
endif()

if ("${CMAKE_CXX_COMPILER_ID}" MATCHES "GNU|Clang")
	target_compile_options(libultraship PRIVATE
		-Wall
		-Wextra
		-Wno-error
		-Wno-unused-variable
		-Wno-unused-parameter
		-Wno-unused-function
		-Wno-parentheses
		-Wno-narrowing
		-Wno-missing-field-initializers
        $<$<COMPILE_LANGUAGE:C,OBJC>:-Wno-implicit-function-declaration>
        $<$<COMPILE_LANGUAGE:C,OBJC>:-Wno-int-conversion>
	)
    if (MSVC)
    target_compile_options(libultraship PRIVATE
        -Wno-implicit-function-declaration
    )
    endif()
endif()
