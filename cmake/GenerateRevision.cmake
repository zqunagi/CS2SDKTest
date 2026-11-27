# Run with `cmake -P` on every build (cs2sdktest_revision target).
# configure_file() leaves an unchanged output alone, so nothing recompiles needlessly.
# Inputs (-D): SOURCE_DIR, S2SDK_DIR, PROJECT_VERSION, TEMPLATE, OUTPUT
# Optional (meta.json): META_TEMPLATE, META_OUTPUT, CS2SDKTEST_PROJECT_NAME,
#   CS2SDKTEST_PLATFORM, CS2SDKTEST_BUILD_TYPE, S2SDK_ENGINE_NAME

include("${CMAKE_CURRENT_LIST_DIR}/PluginVersion.cmake")

cs2sdktest_resolve_git_revision("${SOURCE_DIR}" CS2SDKTEST_GIT_REVISION)
cs2sdktest_resolve_git_commit("${SOURCE_DIR}" CS2SDKTEST_GIT_COMMIT)
cs2sdktest_resolve_sdk_revision("${S2SDK_DIR}" CS2SDKTEST_SDK_REVISION)
cs2sdktest_full_version("${PROJECT_VERSION}" "${CS2SDKTEST_GIT_REVISION}" CS2SDKTEST_FULL_VERSION)

configure_file("${TEMPLATE}" "${OUTPUT}" @ONLY)

if(META_TEMPLATE AND META_OUTPUT)
  configure_file("${META_TEMPLATE}" "${META_OUTPUT}" @ONLY)
endif()
