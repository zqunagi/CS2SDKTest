#include "testkit/TestRunner.h"

#include "core/Log.h"
#include "suites/Tier0ContainerSuite.h"
#include "suites/Source2EngineSuite.h"
#include "suites/SchemaSystemSuite.h"
#include "suites/ServerConfigSuite.h"
#include "suites/EngineServiceMgrSuite.h"
#include "suites/StringTableSuite.h"
#include "suites/GameEntitiesSuite.h"
#include "suites/HostStateMgrSuite.h"
#include "suites/LoopModeSuite.h"
#include "suites/NetChannelSuite.h"
#include "suites/ResourceSystemSuite.h"
#include "suites/LocalizeSuite.h"
#include "suites/GameTypesSuite.h"
#include "suites/SerializedEntitiesSuite.h"
#include "suites/Tier0PlatformSuite.h"
#include "suites/SchemaDiffSuite.h"
#include "suites/FileSystemSuite.h"
#include "suites/KeyValues3Suite.h"
#include "suites/FlattenedSerializersSuite.h"
#include "suites/NetworkMessagesSuite.h"
#include "suites/GameEntitySystemSuite.h"
#include "suites/GamedataSuite.h"
#include "suites/NetworkServerSuite.h"
#include "suites/ConVarSuite.h"
#include "suites/Source2ServerSuite.h"
#include "suites/Source2GameClientsSuite.h"
#include "suites/GameEventSuite.h"
#include "testkit/CallGuard.h"
#include "testkit/ResultSink.h"

namespace cs2st
{

TestRunner TestRunner::CreateDefault()
{
	TestRunner runner;

	// Registration order is the order suites appear in a log.
	runner.Add(std::unique_ptr<ITestSuite>(new Source2EngineSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new Source2ServerSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new Source2GameClientsSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new ConVarSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new SchemaSystemSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new SchemaDiffSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new GameEntitySystemSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new GameEventSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new NetworkServerSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new NetworkMessagesSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new ServerConfigSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new EngineServiceMgrSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new StringTableSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new GameEntitiesSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new HostStateMgrSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new LoopModeSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new NetChannelSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new ResourceSystemSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new LocalizeSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new GameTypesSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new SerializedEntitiesSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new FlattenedSerializersSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new Tier0PlatformSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new Tier0ContainerSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new KeyValues3Suite()));
	runner.Add(std::unique_ptr<ITestSuite>(new FileSystemSuite()));
	runner.Add(std::unique_ptr<ITestSuite>(new GamedataSuite()));

	return runner;
}

void TestRunner::Add(std::unique_ptr<ITestSuite> suite)
{
	if (suite != nullptr)
	{
		suites_.push_back(std::move(suite));
	}
}

ITestSuite* TestRunner::Find(const std::string& id)
{
	for (const auto& suite : suites_)
	{
		if (id == suite->Id())
		{
			return suite.get();
		}
	}
	return nullptr;
}

const ITestSuite* TestRunner::Find(const std::string& id) const
{
	return const_cast<TestRunner*>(this)->Find(id);
}

RunTally TestRunner::RunCalls(TestContext& context, const std::string& only)
{
	// One scope around the whole sweep, not each call.
	FaultGuardScope guard;
	if (!FaultGuardScope::IsActive())
	{
		CS2ST_LOG_WARN("fault guard could not be armed; a bad call will crash the server\n");
	}

	// Opened before the first suite so the start line is on disk before anything can
	// go wrong. A sink that cannot open just means no JSON.
	ResultSink& sink = ResultSink::Get();
	sink.SetScope(only.empty() ? std::string("all") : only);
	sink.Open();

	for (const auto& suite : suites_)
	{
		if (!only.empty() && only != suite->Id())
		{
			continue;
		}

		context.BeginSection(suite->Id(), suite->DisplayName());

		// A failed Acquire is normal (a client-only interface is absent on a dedicated
		// server): reported once, its calls are not attempted.
		if (!suite->Acquire(context))
		{
			context.Note("skipped: could not acquire the interfaces this suite needs");
			context.EndSection();
			continue;
		}

		suite->ExerciseCalls(context);
		context.EndSection();
	}

	sink.Finish(context.tally());
	return context.tally();
}

} // namespace cs2st
