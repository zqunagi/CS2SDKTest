# Imported targets for the CS2 branch of s2sdk:
#   s2sdk::headers  include paths + platform/compiler defines
#   s2sdk::tier1    the tier1 .cpp files shipped as source
#   s2sdk::s2sdk    headers + tier1 + the prebuilt libraries
#
# All flags mirror hl2sdk-manifests/manifests/cs2.json and SdkHelpers.ambuild.
# Keep them in sync when bumping the SDK: a mismatched COMPILER_* or POSIX define
# does not fail loudly, it silently changes struct layout and calling conventions.

if(TARGET s2sdk::s2sdk)
  return()
endif()

set(S2SDK_ROOT "${CS2SDKTEST_S2SDK_DIR}" CACHE PATH "Root of the s2sdk checkout")

if(NOT EXISTS "${S2SDK_ROOT}/public/interfaces/interfaces.h")
  message(FATAL_ERROR
    "s2sdk not found at '${S2SDK_ROOT}'.\n"
    "Run: git submodule update --init --recursive")
endif()

# SOURCE_ENGINE / SE_CS2 come from the upstream manifest cs2.json ("code": 25);
# the SDK headers switch on them, so the value must match exactly.
set(S2SDK_ENGINE_NAME "cs2")
set(S2SDK_ENGINE_CODE 25)

add_library(s2sdk_headers INTERFACE)
add_library(s2sdk::headers ALIAS s2sdk_headers)

# Mirrors "include_paths" in manifests/cs2.json.
set(_s2sdk_includes
  "${S2SDK_ROOT}"
  "${S2SDK_ROOT}/public"
  "${S2SDK_ROOT}/public/engine2"
  "${S2SDK_ROOT}/public/mathlib"
  "${S2SDK_ROOT}/public/tier0"
  "${S2SDK_ROOT}/public/entity2"
  "${S2SDK_ROOT}/game/shared"
  "${S2SDK_ROOT}/common"
  "${S2SDK_ROOT}/thirdparty/protobuf-3.21.8/src"
)
foreach(_dir IN LISTS _s2sdk_includes)
  if(EXISTS "${_dir}")
    target_include_directories(s2sdk_headers SYSTEM INTERFACE "${_dir}")
  endif()
endforeach()

target_compile_definitions(s2sdk_headers INTERFACE
  SOURCE_ENGINE=${S2SDK_ENGINE_CODE}
  SE_CS2=${S2SDK_ENGINE_CODE}
  GAME_DLL
  RAD_TELEMETRY_DISABLED
  X64BITS
  PLATFORM_64BITS
)

if(MSVC)
  # Valve's prebuilt libs (tier0, interfaces, mathlib, libprotobuf) are built against
  # the release static CRT and no debug-CRT build exists; any other runtime gives
  # "RuntimeLibrary mismatch" and LNK2005 duplicates, so this ignores the build type.
  # include() runs in the caller's scope, so this set() reaches the targets defined
  # later in CMakeLists.txt, cst_run.exe and Detours included.
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")

  target_compile_definitions(s2sdk_headers INTERFACE
    COMPILER_MSVC
    COMPILER_MSVC64
    WIN32
    WIN64
    _CRT_SECURE_NO_DEPRECATE
    _CRT_NONSTDC_NO_DEPRECATE
    _CRT_SECURE_NO_WARNINGS
    _HAS_ITERATOR_DEBUGGING=0
    _ALLOW_RUNTIME_LIBRARY_MISMATCH
    _ALLOW_ITERATOR_DEBUG_LEVEL_MISMATCH
    _ALLOW_MSC_VER_MISMATCH
  )
  target_compile_options(s2sdk_headers INTERFACE
    /permissive-
    /Zc:__cplusplus
    /wd4005           # macro redefinition (SDK redefines several CRT names)
    /wd4996           # deprecated CRT calls inside the SDK
    /wd4267 /wd4244   # size_t/int narrowing, pervasive in the SDK
    /wd4355           # 'this' used in base member initializer list
    # memdbgon.h redirects malloc/free to tier0 only while _INC_CRTDBG is undefined,
    # which depends on each unit's first include (<condition_variable> pulls crtdbg.h
    # in, entitysystem.cpp does not). The inline template keyvalues3.h SetVecBasedObj
    # is then instantiated in both modes and the linker keeps the tier0-allocating one,
    # while KeyValues3::Free frees with this module's CRT: a cross-heap free
    # (c0000374 in CEntityKeyValues::Release). Including crtdbg.h first in every unit
    # keeps allocation and free on this module's heap (USE_MEMOVERRIDE is off).
    /FIcrtdbg.h
  )
  target_link_libraries(s2sdk_headers INTERFACE legacy_stdio_definitions.lib)
  # Valve ships the .lib files without .pdb; LNK4099 is noise.
  target_link_options(s2sdk_headers INTERFACE /ignore:4099)
else()
  # POSIX must be defined or public/tier0/platform.h hits #error.
  target_compile_definitions(s2sdk_headers INTERFACE
    COMPILER_GCC
    POSIX
    _LINUX
    LINUX
    GNUC
    _DLL_EXT=.so
    # The SDK's prebuilt libs use the pre-C++11 std::string ABI.
    _GLIBCXX_USE_CXX11_ABI=0
    stricmp=strcasecmp
    _stricmp=strcasecmp
    strnicmp=strncasecmp
    _strnicmp=strncasecmp
    strcmpi=strcasecmp
    _vsnprintf=vsnprintf
    _alloca=alloca
    _finite=finite
  )
  target_compile_options(s2sdk_headers INTERFACE
    -fPIC
    -fno-strict-aliasing
    -march=nocona -mmmx -msse -msse2
    # offsetof() on the SDK's non-standard-layout classes is intended here.
    -Wno-invalid-offsetof
    -Wno-unknown-pragmas
    -Wno-overloaded-virtual
    -Wno-non-virtual-dtor
    -Wno-unused
    -Wno-sign-compare
    -Wno-register
    -Wno-narrowing
    -Wno-delete-non-virtual-dtor
  )
endif()

# No prebuilt tier1 on this branch: the few real translation units live in
# s2sdk/tier0_perproject/. convar.cpp is mandatory for anything that registers
# a ConVar/ConCommand.
set(_s2sdk_tier1_sources "${S2SDK_ROOT}/tier0_perproject/convar.cpp")

if(CS2SDKTEST_TIER1_KEYVALUES3)
  list(APPEND _s2sdk_tier1_sources "${S2SDK_ROOT}/tier0_perproject/keyvalues3.cpp")
endif()
if(CS2SDKTEST_TIER1_BITBUF)
  list(APPEND _s2sdk_tier1_sources "${S2SDK_ROOT}/tier0_perproject/bitbuf.cpp")
endif()

add_library(s2sdk_tier1 STATIC ${_s2sdk_tier1_sources})
add_library(s2sdk::tier1 ALIAS s2sdk_tier1)

# bitbuf.cpp's `g_ExtraMasks[32] = ~0ul` warns: the truncation to uint32 is the
# all-ones mask it wants.
if(NOT MSVC)
  set_source_files_properties(${_s2sdk_tier1_sources} PROPERTIES
    COMPILE_OPTIONS "-w"
  )
endif()

set_target_properties(s2sdk_tier1 PROPERTIES
  POSITION_INDEPENDENT_CODE ON
  # s2sdk's AMBuildScript builds as C++20.
  CXX_STANDARD 20
  CXX_STANDARD_REQUIRED ON
  FOLDER "third_party"
)
target_link_libraries(s2sdk_tier1 PUBLIC s2sdk::headers)

# Mirrors the "libs" / "postlink_libs" / "dynamic_libs" entries of cs2.json.
# Without interfaces the g_p* globals (g_pCVar, g_pSchemaSystem, ...) are
# undefined; without tier0 the CUtl* containers have no allocator.
add_library(s2sdk_libs INTERFACE)
add_library(s2sdk::libs ALIAS s2sdk_libs)

function(_s2sdk_require_lib out_var relative_path)
  set(_full "${S2SDK_ROOT}/${relative_path}")
  if(NOT EXISTS "${_full}")
    message(FATAL_ERROR "s2sdk library missing: ${_full}")
  endif()
  set(${out_var} "${_full}" PARENT_SCOPE)
endfunction()

if(WIN32)
  _s2sdk_require_lib(_lib_tier0      "lib/public/win64/tier0.lib")
  _s2sdk_require_lib(_lib_interfaces "lib/public/win64/interfaces.lib")
  _s2sdk_require_lib(_lib_mathlib    "lib/public/win64/mathlib.lib")

  target_link_libraries(s2sdk_libs INTERFACE
    "${_lib_tier0}"
    "${_lib_interfaces}"
    "${_lib_mathlib}"
  )

  if(CS2SDKTEST_WITH_PROTOBUF)
    _s2sdk_require_lib(_lib_protobuf "lib/public/win64/2015/libprotobuf.lib")
    target_link_libraries(s2sdk_libs INTERFACE "${_lib_protobuf}")
  endif()

  set(S2SDK_RUNTIME_DEPENDENCIES "" CACHE INTERNAL "")
else()
  _s2sdk_require_lib(_lib_tier0      "lib/linux64/libtier0.so")
  _s2sdk_require_lib(_lib_interfaces "lib/linux64/interfaces.a")
  _s2sdk_require_lib(_lib_mathlib    "lib/linux64/mathlib.a")

  # The static archives must follow our own objects on the link line.
  target_link_libraries(s2sdk_libs INTERFACE
    "${_lib_tier0}"
    "${_lib_interfaces}"
    "${_lib_mathlib}"
    m
    dl
  )

  if(CS2SDKTEST_WITH_PROTOBUF)
    _s2sdk_require_lib(_lib_protobuf "lib/linux64/release/libprotobuf.a")
    target_link_libraries(s2sdk_libs INTERFACE "${_lib_protobuf}")
  endif()

  # Build-tree convenience only: the game ships its own libtier0.so.
  set(S2SDK_RUNTIME_DEPENDENCIES "${_lib_tier0}" CACHE INTERNAL "")
endif()

add_library(s2sdk_all INTERFACE)
add_library(s2sdk::s2sdk ALIAS s2sdk_all)
target_link_libraries(s2sdk_all INTERFACE
  s2sdk::headers
  s2sdk::tier1
  s2sdk::libs
)

message(STATUS "s2sdk: ${S2SDK_ROOT} (engine '${S2SDK_ENGINE_NAME}', SOURCE_ENGINE=${S2SDK_ENGINE_CODE})")
