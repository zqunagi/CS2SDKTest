// Built on stdio and raw OS calls, not <filesystem>: the library is compiled with
// _GLIBCXX_USE_CXX11_ABI=0 to match the SDK's prebuilt libraries, and std::filesystem is
// ABI-entangled (link error or crash depending on toolchain).

#ifndef CS2SDKTEST_CORE_FILESYSTEMUTIL_H_
#define CS2SDKTEST_CORE_FILESYSTEMUTIL_H_

#include <string>

namespace cs2st
{
namespace fs
{

std::string Join(const std::string& base, const std::string& leaf);

std::string DirectoryName(const std::string& path);

std::string BaseName(const std::string& path);

bool Exists(const std::string& path);

bool CreateDirectories(const std::string& path);

// Validates a user-supplied file name. It comes from a console command and ends up in a path:
// a separator, drive letter or ".." component is rejected, not normalised.
bool IsSafeFileName(const std::string& name, std::string& error);

std::string EnsureExtension(const std::string& name, const std::string& extension);

std::string LibraryPath();

// This library's own directory, <server>/game/csgo/cs2sdktest:
//   <home>/bin/libcs2sdktest.so (Linux) or cs2sdktest.dll (Windows)
//   <home>/configs/gamedata.toml, <home>/logs/
// CST_HOME overrides it. Otherwise it is two directories above the loaded library and only
// trusted when that library sits in a directory called bin; else "" so callers fall back to
// the working directory.
std::string HomeDirectory();

std::string LogDirectory();

std::string ConfigDirectory();

std::string TimestampForFileName();

std::string TimestampUtc();

} // namespace fs
} // namespace cs2st

#endif /* CS2SDKTEST_CORE_FILESYSTEMUTIL_H_ */
