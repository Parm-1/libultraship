include_guard(GLOBAL)

# The shared ImGui archive still exposes its OpenGL paths. Attach glad to
# the actual consumer so the static loader follows those references.
target_link_libraries(ImGui PRIVATE glad)

# SDL2 links against switch-mesa even when deko3d provides presentation.
# Rename uam's private Mesa symbols (including COMDAT signatures) to keep the
# two copies distinct, leaving only uam::* visible under their original names.
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/extern/uam ${CMAKE_CURRENT_BINARY_DIR}/uam EXCLUDE_FROM_ALL)
set(UAM_BUILD_DIR ${CMAKE_CURRENT_BINARY_DIR}/uam)
set(UAM_LOCAL_OBJ ${UAM_BUILD_DIR}/uam_local.o)
add_custom_command(
    OUTPUT ${UAM_LOCAL_OBJ}
    COMMAND ${CMAKE_LINKER} -r --whole-archive $<TARGET_FILE:uamlib> -o ${UAM_BUILD_DIR}/uam_all.o
    COMMAND sh -c [=["$1" --defined-only -g "$2" > "$3" &&
        awk '$3 && $3 !~ /^_ZN3uam/ { print $3, "uamp_" $3 }' "$3" > "$4"]=]
            sh ${CMAKE_NM} ${UAM_BUILD_DIR}/uam_all.o ${UAM_BUILD_DIR}/uam_all.sym ${UAM_BUILD_DIR}/uam_rename.txt
    COMMAND ${CMAKE_OBJCOPY} --redefine-syms=${UAM_BUILD_DIR}/uam_rename.txt
            ${UAM_BUILD_DIR}/uam_all.o ${UAM_LOCAL_OBJ}
    DEPENDS uamlib
    VERBATIM
)
add_library(uam_private STATIC ${UAM_LOCAL_OBJ})
set_source_files_properties(${UAM_LOCAL_OBJ} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
set_target_properties(uam_private PROPERTIES LINKER_LANGUAGE CXX)
target_include_directories(uam_private INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/extern/uam)
