// Lines go to the console (stdout) and, while a session log is open, to a file that is flushed
// on every write: if a probing call takes the process down, the log must already contain the
// line naming that call.

#ifndef CS2SDKTEST_CORE_LOG_H_
#define CS2SDKTEST_CORE_LOG_H_

#include <string>

#include "core/Platform.h"

namespace cs2st
{

enum class LogLevel
{
	kDebug,
	kInfo,
	kWarning,
	kError,
};

enum class LogColor
{
	kNone,
	kRed,        ///< FAIL - returned, but the value is wrong
	kBrightRed,  ///< CRASHED - faulted
	kYellow,
};

void SetLogLevel(LogLevel level);
LogLevel GetLogLevel();

// Call once at plugin load. On Windows it requests virtual-terminal processing and turns
// console colour off if that is refused.
void InitLogging();

// Console and log file are switched separately; the file default is on.
void SetColorEnabled(bool console, bool file);
bool IsConsoleColorEnabled();
bool IsFileColorEnabled();

// Opens a session log file, closing any previous one.
// Returns false and fills `error` when the file cannot be created.
bool OpenSessionLog(const std::string& path, std::string& error);
void CloseSessionLog();

const std::string& SessionLogPath();

void LogMessage(LogLevel level, const char* format, ...) CS2ST_PRINTF_FMT(2, 3);

// No level prefix and no plugin tag, so aligned result tables are not shifted.
void LogRaw(const char* format, ...) CS2ST_PRINTF_FMT(1, 2);

void LogRawColored(LogColor color, const char* format, ...) CS2ST_PRINTF_FMT(2, 3);

void LogToFile(const char* format, ...) CS2ST_PRINTF_FMT(1, 2);

} // namespace cs2st

#define CS2ST_LOG_DEBUG(...) ::cs2st::LogMessage(::cs2st::LogLevel::kDebug,   __VA_ARGS__)
#define CS2ST_LOG_INFO(...)  ::cs2st::LogMessage(::cs2st::LogLevel::kInfo,    __VA_ARGS__)
#define CS2ST_LOG_WARN(...)  ::cs2st::LogMessage(::cs2st::LogLevel::kWarning, __VA_ARGS__)
#define CS2ST_LOG_ERROR(...) ::cs2st::LogMessage(::cs2st::LogLevel::kError,   __VA_ARGS__)

#endif /* CS2SDKTEST_CORE_LOG_H_ */
