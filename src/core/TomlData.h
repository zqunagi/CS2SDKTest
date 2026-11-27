// A strict TOML subset reader for configs/gamedata.toml; not a TOML implementation. The grammar
// is exactly: [table.sub.key] headers (key quoted when it holds characters a bare key cannot,
// like "Foo::Bar"), `name = "string"`, `name = integer`, `name = negative integer`, and # comments.
// Anything unrecognised is an error naming the line, so a typo fails loudly instead of testing
// one key fewer. No <filesystem>, no exceptions (see FileSystemUtil.h).

#ifndef CS2SDKTEST_CORE_TOMLDATA_H_
#define CS2SDKTEST_CORE_TOMLDATA_H_

#include <map>
#include <string>
#include <vector>

namespace cs2st
{

class TomlData
{
public:
	struct Entry
	{
		std::string text;   ///< raw string value, when the key held one
		long long number = 0; ///< integer value, when the key held one
		bool is_number = false;
	};

	bool ok() const { return ok_; }
	int error_line() const { return error_line_; }
	const std::string& error() const { return error_; }

	const std::vector<std::string>& tables() const { return order_; }
	const Entry* Find(const std::string& table) const;

	/** Integer value of a table's "windows", "linux" or shared "value" key. */
	const Entry* FindPlatform(const std::string& table, bool windows) const;

	static TomlData Parse(const std::string& text);

private:
	std::map<std::string, Entry> entries_; // full table path -> value
	std::vector<std::string> order_;       // tables in file order
	bool ok_ = false;
	int error_line_ = 0;
	std::string error_;
};

} // namespace cs2st

#endif /* CS2SDKTEST_CORE_TOMLDATA_H_ */
