// Access to modules the engine has already mapped. The plugin never loads one (a fresh load
// would rerun static initialisers); a lookup returns "absent" instead, which is itself a finding.

#ifndef CS2SDKTEST_CORE_MODULE_H_
#define CS2SDKTEST_CORE_MODULE_H_

#include <string>

#include "core/Platform.h"

namespace cs2st
{

class Module
{
public:
	Module() = default;
	~Module();

	Module(const Module&) = delete;
	Module& operator=(const Module&) = delete;
	Module(Module&& other) noexcept;
	Module& operator=(Module&& other) noexcept;

	// "engine2" resolves to engine2.dll / libengine2.so; a name that already carries a
	// prefix/extension skips decoration.
	static Module Find(const std::string& stem);

	static Module FindExact(const std::string& file_name);

	static std::string Decorate(const std::string& stem);

	bool IsValid() const { return handle_ != nullptr; }

	const std::string& name() const { return name_; }

	const std::string& path() const { return path_; }

	const void* base() const { return base_; }

	std::size_t size() const { return size_; }

	void* FindSymbol(const char* symbol) const;

	// nullptr for modules outside the interface system (tier0 exports its API directly).
	CreateInterfaceFnRaw factory() const { return factory_; }

	void* QueryInterface(const char* version) const;

private:
	void Reset();

	ModuleHandle handle_ = nullptr;
	// Windows: borrowed HMODULE. Linux: a dlopen reference that must be released.
	bool owns_handle_ = false;
	std::string name_;
	std::string path_;
	const void* base_ = nullptr;
	std::size_t size_ = 0;
	CreateInterfaceFnRaw factory_ = nullptr;
};

} // namespace cs2st

#endif /* CS2SDKTEST_CORE_MODULE_H_ */
