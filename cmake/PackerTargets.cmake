# Settings for first-party targets: warnings as errors, hardening.
include_guard(GLOBAL)

add_library(packer_project_options INTERFACE)
add_library(packer::options ALIAS packer_project_options)
target_compile_definitions(packer_project_options INTERFACE
  PACKER_VERSION_STRING="${PROJECT_VERSION}"
  $<$<BOOL:${WIN32}>:UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00>)

if(MSVC)
  target_compile_options(packer_project_options INTERFACE
    /W4 /permissive- /EHsc /Zc:inline /volatile:iso /guard:cf /GS /sdl /bigobj
    $<$<BOOL:${PACKER_WARNINGS_AS_ERRORS}>:/WX>)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # C4324: structure padded due to alignment specifier (intentional).
    # clang-cl's operator new always throws and rejects /Zc:throwingNew as unused.
    target_compile_options(packer_project_options INTERFACE /wd4324 /Zc:throwingNew)
  else()
    target_compile_options(packer_project_options INTERFACE -Wno-missing-field-initializers -Wno-unused-parameter)
  endif()
  if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    # Restored for first-party code only (third-party targets build with /O2 /MTd).
    target_compile_options(packer_project_options INTERFACE /Od /Ob0)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
      target_compile_options(packer_project_options INTERFACE /RTC1)
    endif()
  endif()
  # Every thread's 1 MiB stack is committed when the thread starts: a stack
  # that grows page by page fails with a stack overflow, not an error, once
  # the system or a job object refuses more memory (D-0065).
  target_link_options(packer_project_options INTERFACE
    /guard:cf /DYNAMICBASE /NXCOMPAT /HIGHENTROPYVA /CETCOMPAT /STACK:1048576,1048576)
else()
  target_compile_options(packer_project_options INTERFACE
    -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion -Wno-missing-field-initializers
    -fstack-protector-strong
    $<$<AND:$<STREQUAL:${CMAKE_SYSTEM_NAME},Linux>,$<NOT:$<CONFIG:Debug>>>:-U_FORTIFY_SOURCE>
    $<$<AND:$<STREQUAL:${CMAKE_SYSTEM_NAME},Linux>,$<NOT:$<CONFIG:Debug>>>:-D_FORTIFY_SOURCE=3>
    $<$<AND:$<BOOL:${APPLE}>,$<NOT:$<CONFIG:Debug>>>:-U_FORTIFY_SOURCE>
    $<$<AND:$<BOOL:${APPLE}>,$<NOT:$<CONFIG:Debug>>>:-D_FORTIFY_SOURCE=2>
    $<$<BOOL:${PACKER_WARNINGS_AS_ERRORS}>:-Werror>)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(packer_project_options INTERFACE -Wl,-z,relro,-z,now,-z,noexecstack)
  elseif(CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")
    # Apple Clang's libc++ gates std::stop_token and std::jthread behind -fexperimental-library.
    target_compile_options(packer_project_options INTERFACE $<$<COMPILE_LANGUAGE:CXX>:-fexperimental-library>)
    target_link_options(packer_project_options INTERFACE -fexperimental-library)
  endif()
endif()

# MSVC code analysis of first-party sources; headers of dependencies (SYSTEM
# include directories) are not analyzed, and findings are reported as
# warnings without failing the build so that all of them are listed.
if(PACKER_ANALYZE)
  if(NOT MSVC OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "PACKER_ANALYZE requires MSVC (cl.exe).")
  endif()
  target_compile_options(packer_project_options INTERFACE /analyze /analyze:external- /analyze:WX-)
endif()

if(PACKER_COVERAGE)
  target_compile_options(packer_project_options INTERFACE -fprofile-instr-generate -fcoverage-mapping)
  if(MSVC)
    target_link_options(packer_project_options INTERFACE /PROFILE)
  else()
    target_link_options(packer_project_options INTERFACE -fprofile-instr-generate)
  endif()
endif()

# packer_configure_executable(<target>): Windows manifest, version resource,
# and release PDB path hygiene.
function(packer_configure_executable target)
  if(WIN32)
    set(_manifest_file "${CMAKE_CURRENT_BINARY_DIR}/generated/${target}.manifest")
    configure_file("${PROJECT_SOURCE_DIR}/resources/windows/packer.manifest.in" "${_manifest_file}" @ONLY)
    target_sources(${target} PRIVATE "${_manifest_file}")
    get_target_property(_out_name ${target} OUTPUT_NAME)
    if(NOT _out_name)
      set(_out_name "${target}")
    endif()
    set(_PACKER_RC_INTERNAL "${_out_name}")
    set(_PACKER_RC_FILENAME "${_out_name}.exe")
    if(target STREQUAL "packer_gui")
      set(_PACKER_RC_DESCRIPTION "${PACKER_PRODUCT_NAME} - Lossless archiver and repacker (GUI)")
    else()
      set(_PACKER_RC_DESCRIPTION "${PACKER_PRODUCT_NAME} - Lossless archiver and repacker (CLI)")
    endif()
    set(_rc_file "${CMAKE_CURRENT_BINARY_DIR}/generated/${target}_version.rc")
    configure_file("${PROJECT_SOURCE_DIR}/resources/windows/version.rc.in" "${_rc_file}" @ONLY)
    target_sources(${target} PRIVATE "${_rc_file}")
    if(MSVC)
      target_link_options(${target} PRIVATE /MANIFEST:EMBED /MANIFESTUAC:NO
        "$<$<CONFIG:Release,RelWithDebInfo>:/DEBUG>" "$<$<CONFIG:Release,RelWithDebInfo>:/PDBALTPATH:%_PDB%>")
    endif()
  endif()
endfunction()
