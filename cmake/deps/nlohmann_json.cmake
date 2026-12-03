packer_fetch(nlohmann_json)
add_library(packer_json INTERFACE)
target_include_directories(packer_json SYSTEM INTERFACE "${nlohmann_json_SOURCE_DIR}/single_include")
target_compile_definitions(packer_json INTERFACE JSON_USE_IMPLICIT_CONVERSIONS=0)
