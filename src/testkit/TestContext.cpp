#include "testkit/TestContext.h"

#include <cstdarg>
#include <cstdio>

#include "core/Log.h"
#include "data/GameModules.h"
#include "testkit/ResultSink.h"

namespace cs2st
{
namespace
{

std::string FormatToString(const char* format, va_list args)
{
	char buffer[2048];
	if (std::vsnprintf(buffer, sizeof(buffer), format, args) < 0)
	{
		return std::string();
	}
	return buffer;
}

constexpr int kTargetColumn = 56;

// Keeps the tail of an over-long name (the method identifies the row), marked with
// a leading '~', so "%-56s" does not shift the outcome column.
std::string FitTarget(const std::string& target)
{
	const std::size_t width = static_cast<std::size_t>(kTargetColumn);
	if (target.size() <= width)
	{
		return target;
	}
	return "~" + target.substr(target.size() - (width - 1));
}

} // namespace

void RunTally::Count(CallOutcome outcome)
{
	switch (outcome)
	{
		case CallOutcome::kOk:          ++ok;          break;
		case CallOutcome::kCrashed:     ++crashed;     break;
		case CallOutcome::kSkipped:     ++skipped;     break;
		case CallOutcome::kUnavailable: ++unavailable; break;
		case CallOutcome::kFailed:      ++failed;      break;
		case CallOutcome::kSuspect:     ++suspect;     break;
	}
}

const Module& TestContext::GetModule(const std::string& stem)
{
	// Goes through the table so modules with irregular names (steam_api, ...) resolve.
	const std::string file = ResolveModuleFileName(stem);

	auto it = modules_.find(file);
	if (it != modules_.end())
	{
		return it->second;
	}

	// An absent module is cached too; re-asking costs a dlopen on Linux.
	auto inserted = modules_.emplace(file, Module::FindExact(file));
	return inserted.first->second;
}

void* TestContext::QueryInterface(const std::string& module_stem, const char* version)
{
	const Module& module = GetModule(module_stem);
	if (!module.IsValid())
	{
		return nullptr;
	}
	return module.QueryInterface(version);
}

void* TestContext::QueryInterfaceAnywhere(const char* version, std::string* found_in)
{
	std::size_t count = 0;
	const GameModuleDesc* table = GetGameModules(count);

	for (std::size_t i = 0; i < count; ++i)
	{
		const Module& module = GetModule(table[i].id);
		if (!module.IsValid())
		{
			continue;
		}

		void* iface = module.QueryInterface(version);
		if (iface != nullptr)
		{
			if (found_in != nullptr)
			{
				*found_in = table[i].id;
			}
			return iface;
		}
	}

	if (found_in != nullptr)
	{
		found_in->clear();
	}
	return nullptr;
}

void TestContext::BeginSection(const char* id, const char* display_name)
{
	section_ = id;
	LogRaw("\n--- %s (%s) %s\n", display_name, id,
		"------------------------------------------");
}

void TestContext::EndSection()
{
	section_.clear();
}

void TestContext::Note(const char* format, ...)
{
	va_list args;
	va_start(args, format);
	const std::string text = FormatToString(format, args);
	va_end(args);

	LogRaw("    %s\n", text.c_str());
}

void TestContext::Detail(const char* format, ...)
{
	va_list args;
	va_start(args, format);
	pending_detail_ = FormatToString(format, args);
	va_end(args);
}

void TestContext::Fail(const char* format, ...)
{
	va_list args;
	va_start(args, format);
	pending_failure_ = FormatToString(format, args);
	va_end(args);
}

void TestContext::Suspect(const char* format, ...)
{
	va_list args;
	va_start(args, format);
	pending_suspect_ = FormatToString(format, args);
	va_end(args);
}

int CallSite::SuiteLine() const
{
	// Only calls written under suites/ can be linked by the results page; a testkit
	// helper passing a target through would publish a line against the wrong file.
	if (file == nullptr || line <= 0)
	{
		return 0;
	}
	const std::string path(file);
	return (path.find("/suites/") != std::string::npos ||
		path.find("\\suites\\") != std::string::npos) ? line : 0;
}

CallOutcome TestContext::RunCall(const CallSite& site, const std::function<void()>& body)
{
	const std::string& target = site.target;
	pending_detail_.clear();
	pending_failure_.clear();
	pending_suspect_.clear();
	pending_skip_.clear();
	in_call_ = true;

	// Without a guard the call can take the process down: log the target first so the
	// last line names the culprit.
	if (!IsGuardAvailable())
	{
		LogToFile("  %-*s ... \n", kTargetColumn, target.c_str());
	}

	// Same for results.jsonl: the begin record is on disk before the call runs.
	ResultSink::Get().Begin(section_, target);

	FaultInfo fault;
	const CallOutcome guard_result = InvokeGuarded(body, &fault);
	in_call_ = false;

	CallOutcome outcome = guard_result;
	std::string detail = pending_detail_;

	if (outcome == CallOutcome::kCrashed)
	{
		// Detail() text set before the fault is discarded as half-written.
		detail = fault.description;
	}
	else if (outcome == CallOutcome::kOk && !pending_failure_.empty())
	{
		outcome = CallOutcome::kFailed;
		detail = pending_failure_ + (detail.empty() ? "" : " (" + detail + ")");
	}
	else if (outcome == CallOutcome::kOk && !pending_suspect_.empty())
	{
		outcome = CallOutcome::kSuspect;
		detail = pending_suspect_ + (detail.empty() ? "" : " (" + detail + ")");
	}
	else if (outcome == CallOutcome::kOk && !pending_skip_.empty())
	{
		// A SkipCall from inside the body is the row's verdict, recorded here once.
		outcome = CallOutcome::kSkipped;
		detail = pending_skip_ + (detail.empty() ? "" : " (" + detail + ")");
	}

	Record(target, outcome, detail, site.SuiteLine());
	return outcome;
}

void TestContext::SkipCall(const CallSite& site, const char* format, ...)
{
	va_list args;
	va_start(args, format);
	const std::string reason = FormatToString(format, args);
	va_end(args);

	// Inside a RunCall body the row's own Record counts it.
	if (in_call_)
	{
		pending_skip_ = reason;
		return;
	}
	Record(site.target, CallOutcome::kSkipped, reason, site.SuiteLine());
}

void TestContext::UnavailableCall(const CallSite& site, const char* format, ...)
{
	va_list args;
	va_start(args, format);
	const std::string reason = FormatToString(format, args);
	va_end(args);

	Record(site.target, CallOutcome::kUnavailable, reason, site.SuiteLine());
}

void TestContext::Record(const std::string& target, CallOutcome outcome, const std::string& detail, int line)
{
	tally_.Count(outcome);
	ResultSink::Get().Result(section_, target, outcome, detail, line);

	// Only the two failure outcomes are coloured so they stand out.
	LogColor color = LogColor::kNone;
	if (outcome == CallOutcome::kCrashed)
	{
		color = LogColor::kBrightRed;
	}
	else if (outcome == CallOutcome::kFailed)
	{
		color = LogColor::kRed;
	}
	else if (outcome == CallOutcome::kSuspect)
	{
		color = LogColor::kYellow;
	}

	LogRawColored(color, "  %-*s %-8s %s\n",
		kTargetColumn,
		FitTarget(target).c_str(),
		CallOutcomeName(outcome),
		detail.c_str());
}

} // namespace cs2st
