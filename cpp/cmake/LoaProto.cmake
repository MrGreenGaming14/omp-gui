find_package(PkgConfig REQUIRED)
pkg_check_modules(LOA_PROTOBUF_LITE REQUIRED IMPORTED_TARGET GLOBAL protobuf-lite)
find_program(LOA_PROTOC protoc REQUIRED)

# loa_proto(<target> <file.proto>...): generates protobuf-lite C++ for <target>.
# Generated headers are private: include "<name>.pb.h" from .cpp files only.
function(loa_proto target)
  set(out "${CMAKE_CURRENT_BINARY_DIR}/proto")
  file(MAKE_DIRECTORY "${out}")
  foreach(proto IN LISTS ARGN)
    get_filename_component(abs "${proto}" ABSOLUTE)
    get_filename_component(dir "${abs}" DIRECTORY)
    get_filename_component(name "${abs}" NAME_WE)
    add_custom_command(OUTPUT "${out}/${name}.pb.cc" "${out}/${name}.pb.h"
      COMMAND "${LOA_PROTOC}" "--cpp_out=lite:${out}" -I "${dir}" "${abs}"
      DEPENDS "${abs}" VERBATIM)
    target_sources(${target} PRIVATE "${out}/${name}.pb.cc")
  endforeach()
  target_include_directories(${target} PRIVATE "${out}")
  target_link_libraries(${target} PRIVATE PkgConfig::LOA_PROTOBUF_LITE)
endfunction()
