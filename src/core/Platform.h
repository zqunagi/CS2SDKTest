// Platform detection, independent of s2sdk's public/tier0/platform.h: SDK platform macros and
// <Windows.h> do not mix in one translation unit, so OS headers stay inside the .cpp files.

#ifndef CS2SDKTEST_CORE_PLATFORM_H_
#define CS2SDKTEST_CORE_PLATFORM_H_

#include <cstddef>
#include <cstdint>

#if defined(_WIN32) || defined(_WIN64)
	#define CS2ST_WINDOWS 1
	#define CS2ST_POSIX   0
	#define CS2ST_PLATFORM_NAME "windows"
	#define CS2ST_LIB_PREFIX    ""
	#define CS2ST_LIB_SUFFIX    ".dll"
	#define CS2ST_PATH_SEP      '\\'
	#define CS2ST_PATH_SEP_STR  "\\"
#elif defined(__linux__)
	#define CS2ST_WINDOWS 0
	#define CS2ST_POSIX   1
	#define CS2ST_PLATFORM_NAME "linux"
	#define CS2ST_LIB_PREFIX    "lib"
	#define CS2ST_LIB_SUFFIX    ".so"
	#define CS2ST_PATH_SEP      '/'
	#define CS2ST_PATH_SEP_STR  "/"
#else
	#error "CS2SDKTest supports Windows and Linux only (Source 2 ships nothing else)."
#endif

#if !defined(__x86_64__) && !defined(_M_X64)
	#error "Source 2 is x86_64 only."
#endif

#if defined(__GNUC__) || defined(__clang__)
	#define CS2ST_PRINTF_FMT(fmt_index, first_arg) \
		__attribute__((format(printf, fmt_index, first_arg)))
#else
	#define CS2ST_PRINTF_FMT(fmt_index, first_arg)
#endif

namespace cs2st
{

using ModuleHandle = void*;

using CreateInterfaceFnRaw = void* (*)(const char* name, int* return_code);

/** Return codes CreateInterface uses (public/tier0/interface.h, IFACE_OK). */
enum : int
{
	kInterfaceOk     = 0,
	kInterfaceFailed = 1,
};

} // namespace cs2st

#endif /* CS2SDKTEST_CORE_PLATFORM_H_ */
