# Generates the .pb.h/.pb.cc files the SDK headers expect: public/eiface.h
# includes "network_connection.pb.h" unconditionally.
#
# Uses the protoc shipped in s2sdk (devtools/bin), never a system one: generated
# code and the prebuilt libprotobuf.a must come from the same protobuf release,
# or the link fails with errors naming mangled internal symbols.

if(DEFINED CS2SDKTEST_PROTOC)
  return()
endif()

set(CS2SDKTEST_PROTOBUF_TEMPLATE_DIR "${CMAKE_CURRENT_LIST_DIR}")

if(WIN32)
  set(_protoc_relative "devtools/bin/protoc.exe")
else()
  set(_protoc_relative "devtools/bin/linux/protoc")
endif()

set(CS2SDKTEST_PROTOC "${S2SDK_ROOT}/${_protoc_relative}")
if(NOT EXISTS "${CS2SDKTEST_PROTOC}")
  message(FATAL_ERROR
    "s2sdk does not ship a protoc at '${CS2SDKTEST_PROTOC}'.\n"
    "The SDK headers require generated protobuf sources, so this is required.")
endif()

# Fail early: a checkout that drops the executable bit leaves a protoc that cannot run.
execute_process(
  COMMAND "${CS2SDKTEST_PROTOC}" --version
  RESULT_VARIABLE _protoc_result
  OUTPUT_VARIABLE _protoc_version
  ERROR_VARIABLE _protoc_stderr
  OUTPUT_STRIP_TRAILING_WHITESPACE
)
if(NOT _protoc_result EQUAL 0)
  message(FATAL_ERROR
    "Could not run '${CS2SDKTEST_PROTOC}':\n  ${_protoc_stderr}\n"
    "If this is a permissions problem, run: chmod +x ${CS2SDKTEST_PROTOC}")
endif()

message(STATUS "protoc: ${CS2SDKTEST_PROTOC} (${_protoc_version})")

set(CS2SDKTEST_PROTO_DIR "${S2SDK_ROOT}/common")
set(CS2SDKTEST_PROTO_OUT_DIR "${CMAKE_BINARY_DIR}/generated/protobuf")

# Generates C++ sources for each named .proto (no extension, relative to
# s2sdk/common) and returns the generated file list. A generated header includes
# the .pb.h of every import, so transitive same-directory imports are generated
# too; imports from the bundled protobuf tree (google/...) are skipped.
function(cs2sdktest_generate_protobuf out_sources_var)
  file(MAKE_DIRECTORY "${CS2SDKTEST_PROTO_OUT_DIR}")

  # Entry plus its s2sdk/common imports, in dependency order (imports first).
  function(_protobuf_closure name out_var)
    set(_result "")
    set(_pending "${name}")
    set(_seen "")
    while(_pending)
      list(POP_FRONT _pending _current)
      if(_current IN_LIST _seen)
        continue()
      endif()
      list(APPEND _seen "${_current}")

      set(_input "${CS2SDKTEST_PROTO_DIR}/${_current}.proto")
      if(NOT EXISTS "${_input}")
        message(FATAL_ERROR "no such proto file: ${_input}")
      endif()

      file(STRINGS "${_input}" _import_lines REGEX "^[ \t]*import")
      foreach(_line IN LISTS _import_lines)
        string(REGEX REPLACE "^[ \t]*import[ \t]+\"([^\"]+)\".*" "\\1" _path "${_line}")
        if(NOT _path MATCHES "/")
          string(REGEX REPLACE "\\.proto$" "" _imported "${_path}")
          list(PREPEND _pending "${_imported}")
        endif()
      endforeach()

      list(APPEND _result "${_current}")
    endwhile()
    set(${out_var} "${_result}" PARENT_SCOPE)
  endfunction()

  set(_names "")
  foreach(_name IN LISTS ARGN)
    _protobuf_closure("${_name}" _closed)
    foreach(_entry IN LISTS _closed)
      if(NOT _entry IN_LIST _names)
        list(APPEND _names "${_entry}")
      endif()
    endforeach()
  endforeach()

  # The SDK's protos declare no `syntax` and the submodule must stay untouched, so
  # protoc reads staged copies with an explicit proto2 (the implicit default).
  set(_stage_dir "${CMAKE_BINARY_DIR}/generated/proto_stage")
  file(MAKE_DIRECTORY "${_stage_dir}")
  foreach(_name IN LISTS _names)
    set(_original "${CS2SDKTEST_PROTO_DIR}/${_name}.proto")
    file(READ "${_original}" _proto_text)
    if(NOT _proto_text MATCHES "(^|\n)[ \t]*syntax[ \t]*=")
      set(_proto_text "syntax = \"proto2\";\n${_proto_text}")
    endif()
    # Drop imports known to be unused, as "<file>:<import>" without extension; removed
    # in place so line numbers in diagnostics stay the same.
    foreach(_pair IN ITEMS "networkbasetypes:network_connection")
      string(REPLACE ":" ";" _pair_parts "${_pair}")
      list(GET _pair_parts 0 _pair_file)
      list(GET _pair_parts 1 _pair_import)
      if(_name STREQUAL _pair_file)
        string(REGEX REPLACE
          "(^|\n)[ \t]*import[ \t]+\"${_pair_import}\\.proto\"[ \t]*;"
          "\\1" _proto_text "${_proto_text}")
      endif()
    endforeach()
    file(GENERATE OUTPUT "${_stage_dir}/${_name}.proto" CONTENT "${_proto_text}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_original}")
  endforeach()

  set(_generated "")
  foreach(_name IN LISTS _names)
    set(_input "${_stage_dir}/${_name}.proto")

    set(_header "${CS2SDKTEST_PROTO_OUT_DIR}/${_name}.pb.h")
    set(_source "${CS2SDKTEST_PROTO_OUT_DIR}/${_name}.pb.cc")

    add_custom_command(
      OUTPUT "${_header}" "${_source}"
      COMMAND "${CS2SDKTEST_PROTOC}"
              "--proto_path=${_stage_dir}"
              # descriptor.proto and other well-known types.
              "--proto_path=${S2SDK_ROOT}/thirdparty/protobuf-3.21.8/src"
              "--cpp_out=${CS2SDKTEST_PROTO_OUT_DIR}"
              "${_input}"
      DEPENDS "${_input}" "${CS2SDKTEST_PROTOC}"
      COMMENT "protoc ${_name}.proto"
      VERBATIM
    )

    list(APPEND _generated "${_source}" "${_header}")
  endforeach()

  set(${out_sources_var} ${_generated} PARENT_SCOPE)
endfunction()
