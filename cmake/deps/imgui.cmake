packer_fetch(imgui)
packer_fetch(implot)
set(IG "${imgui_SOURCE_DIR}")
set(IP "${implot_SOURCE_DIR}")
add_library(packer_imgui STATIC
  "${IG}/imgui.cpp" "${IG}/imgui_draw.cpp" "${IG}/imgui_tables.cpp" "${IG}/imgui_widgets.cpp"
  "${IG}/imgui_demo.cpp"
  "${IG}/backends/imgui_impl_sdl3.cpp" "${IG}/backends/imgui_impl_sdlrenderer3.cpp"
  "${IP}/implot.cpp" "${IP}/implot_items.cpp")
target_include_directories(packer_imgui SYSTEM PUBLIC "${IG}" "${IG}/backends" "${IP}")
# ImPlot 1.0 still calls ImGui functions that IMGUI_DISABLE_OBSOLETE_FUNCTIONS
# removes, so obsolete functions stay enabled. Shell functions are disabled:
# the GUI opens paths through its own platform adapter.
target_compile_definitions(packer_imgui PUBLIC IMGUI_DISABLE_DEFAULT_SHELL_FUNCTIONS)
target_link_libraries(packer_imgui PUBLIC SDL3::SDL3-static)
packer_third_party_target(packer_imgui)
