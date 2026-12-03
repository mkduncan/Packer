packer_fetch(sdl3)
# Static SDL3 restricted to what the GUI uses: video, events, renderer (with
# the software fallback), and native file dialogs. Audio, joystick, haptics,
# sensors, cameras, HIDAPI, and the GPU API are disabled (Section 15.1).
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
set(SDL_DISABLE_INSTALL ON CACHE BOOL "" FORCE)
set(SDL_DISABLE_UNINSTALL ON CACHE BOOL "" FORCE)
foreach(sub AUDIO JOYSTICK HAPTIC HIDAPI SENSOR CAMERA POWER GPU VULKAN RENDER_VULKAN RENDER_GPU OPENGLES)
  set(SDL_${sub} OFF CACHE BOOL "" FORCE)
endforeach()
foreach(sub VIDEO RENDER RENDER_D3D RENDER_D3D11 RENDER_D3D12 OPENGL DIALOG)
  set(SDL_${sub} ON CACHE BOOL "" FORCE)
endforeach()
add_subdirectory("${sdl3_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/_deps/sdl3-build" EXCLUDE_FROM_ALL SYSTEM)
