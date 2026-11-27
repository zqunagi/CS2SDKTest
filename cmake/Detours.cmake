# Microsoft Detours as detours::detours (STATIC), built from source so it picks
# up this project's compiler and static CRT. Only DetourCreateProcessWithDllEx is
# used (cst_run.exe). The translation units are those of its own makefile; the
# per-architecture disassemblers compile to nothing on the other architectures.
# CS2SDKTEST_DETOURS_DIR points at an existing checkout; empty fetches the pinned release.

if(TARGET detours::detours)
  return()
endif()

set(CS2SDKTEST_DETOURS_DIR "" CACHE PATH
    "Path to a Microsoft Detours checkout; empty fetches the pinned release")
set(CS2SDKTEST_DETOURS_TAG "v4.0.1" CACHE STRING "Detours release to fetch")

if(NOT CS2SDKTEST_DETOURS_DIR)
  include(FetchContent)
  # SOURCE_SUBDIR names a nonexistent directory so FetchContent only downloads
  # (Detours has no CMakeLists.txt).
  FetchContent_Declare(detours
    GIT_REPOSITORY https://github.com/microsoft/Detours.git
    GIT_TAG        ${CS2SDKTEST_DETOURS_TAG}
    GIT_SHALLOW    ON
    SOURCE_SUBDIR  cs2sdktest-no-cmake
  )
  FetchContent_MakeAvailable(detours)
  set(_detours_root "${detours_SOURCE_DIR}")
else()
  set(_detours_root "${CS2SDKTEST_DETOURS_DIR}")
endif()

set(_detours_src "${_detours_root}/src")
if(NOT EXISTS "${_detours_src}/detours.h")
  message(FATAL_ERROR "Detours not found: '${_detours_src}/detours.h' does not exist")
endif()

add_library(detours STATIC
  "${_detours_src}/detours.cpp"
  "${_detours_src}/modules.cpp"
  "${_detours_src}/disasm.cpp"
  "${_detours_src}/image.cpp"
  "${_detours_src}/creatwth.cpp"
  "${_detours_src}/disolx86.cpp"
  "${_detours_src}/disolx64.cpp"
  "${_detours_src}/disolia64.cpp"
  "${_detours_src}/disolarm.cpp"
  "${_detours_src}/disolarm64.cpp"
)
add_library(detours::detours ALIAS detours)

target_include_directories(detours SYSTEM PUBLIC "${_detours_src}")
target_compile_features(detours PRIVATE cxx_std_17)
target_compile_options(detours PRIVATE /w)
set_target_properties(detours PROPERTIES FOLDER "third_party")

message(STATUS "Detours: ${_detours_root}")
