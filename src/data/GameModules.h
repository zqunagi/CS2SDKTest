// Candidate modules for resolving an SDK interface version constant (which names the interface
// but not the library), in the order worth trying. Also holds the irregular per-platform file names.

#ifndef CS2SDKTEST_DATA_GAMEMODULES_H_
#define CS2SDKTEST_DATA_GAMEMODULES_H_

#include <cstddef>
#include <string>

namespace cs2st
{

struct GameModuleDesc
{
	const char* id;

	// Explicit file names, only where the usual decoration is wrong.
	const char* windows_name;
	const char* linux_name;

	const char* note;
};

const GameModuleDesc* GetGameModules(std::size_t& count);

const GameModuleDesc* FindGameModule(const std::string& id);

std::string PlatformModuleName(const GameModuleDesc& desc);

// Falls back to plain lib/.so vs .dll decoration for ids not in the table.
std::string ResolveModuleFileName(const std::string& id);

} // namespace cs2st

#endif /* CS2SDKTEST_DATA_GAMEMODULES_H_ */
