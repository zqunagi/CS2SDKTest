#include "suites/SchemaSystemSuite.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include <appframework/iappsystem.h>
#include <schemasystem/schemasystem.h>
#include <tier0/buffer_string.h>
#include <tier0/utlvector.h>

#include "testkit/StructInspector.h"
#include "testkit/UtlVectorGuard.h"

namespace cs2st
{
namespace
{

// At least one must resolve; which classes exist depends on the game build. Widest first:
// CBaseEntity has the most fields, which the CSchemaType probes need.
const char* const kProbeClassNames[] = {
	"CBaseEntity",
	"CBaseModelEntity",
	"CBasePlayerController",
	"CCSPlayerController",
	"CCSPlayerPawn",
};

const char* const kProbeEnumNames[] = {
	"MoveType_t",
	"SolidType_t",
	"MoveCollide_t",
	"gear_slot_t",
};

const char* const kProbeMetaTags[] = {
	"MNetworkEnable",
	"MNetworkVarNames",
};

// One builtin: enum, width it must report (fixed by the C++ type; 0 means no meaningful
// width and skips the size assertion), and schema's name. A name miss is recorded, never
// failed; on a live server all but "invalid" resolved.
struct BuiltinTypeExpectation
{
	SchemaBuiltinType_t type;
	unsigned expected_size;
	const char* schema_name;
};

const BuiltinTypeExpectation kBuiltinTypes[] = {
	{SCHEMA_BUILTIN_TYPE_INVALID, 0, "invalid"},
	{SCHEMA_BUILTIN_TYPE_VOID,    0, "void"},
	{SCHEMA_BUILTIN_TYPE_CHAR,    1, "char"},
	{SCHEMA_BUILTIN_TYPE_INT8,    1, "int8"},
	{SCHEMA_BUILTIN_TYPE_UINT8,   1, "uint8"},
	{SCHEMA_BUILTIN_TYPE_INT16,   2, "int16"},
	{SCHEMA_BUILTIN_TYPE_UINT16,  2, "uint16"},
	{SCHEMA_BUILTIN_TYPE_INT32,   4, "int32"},
	{SCHEMA_BUILTIN_TYPE_UINT32,  4, "uint32"},
	{SCHEMA_BUILTIN_TYPE_INT64,   8, "int64"},
	{SCHEMA_BUILTIN_TYPE_UINT64,  8, "uint64"},
	{SCHEMA_BUILTIN_TYPE_FLOAT32, 4, "float32"},
	{SCHEMA_BUILTIN_TYPE_FLOAT64, 8, "float64"},
	{SCHEMA_BUILTIN_TYPE_BOOL,    1, "bool"},
};

// Plausibility bound for a container count: CS2's server scope holds a few thousand
// class bindings, a garbage read gives about 2^31.
constexpr int kMaxPlausibleCount = 1000000;

/** Entries printed individually before a walk switches to counting only. */
constexpr int kMaxEntriesPrinted = 8;

/** Cap on any list walk, so a garbage count cannot turn into a hang. */
constexpr int kMaxEntriesScanned = 512;

const char* TierName(AppSystemTier_t tier)
{
	switch (tier)
	{
		case APP_SYSTEM_TIER0:      return "TIER0";
		case APP_SYSTEM_TIER1:      return "TIER1";
		case APP_SYSTEM_TIER2:      return "TIER2";
		case APP_SYSTEM_TIER3:      return "TIER3";
		case APP_SYSTEM_TIER4:      return "TIER4";
		case APP_SYSTEM_TIER_OTHER: return "TIER_OTHER";
		default:                    return "<out of range>";
	}
}

const char* TypeCategoryName(SchemaTypeCategory_t category)
{
	switch (category)
	{
		case SCHEMA_TYPE_BUILTIN:        return "builtin";
		case SCHEMA_TYPE_POINTER:        return "pointer";
		case SCHEMA_TYPE_BITFIELD:       return "bitfield";
		case SCHEMA_TYPE_FIXED_ARRAY:    return "fixed array";
		case SCHEMA_TYPE_ATOMIC:         return "atomic";
		case SCHEMA_TYPE_DECLARED_CLASS: return "class";
		case SCHEMA_TYPE_DECLARED_ENUM:  return "enum";
		case SCHEMA_TYPE_INVALID:        return "invalid";
		default:                         return "<out of range>";
	}
}

const char* AtomicCategoryName(SchemaAtomicCategory_t category)
{
	switch (category)
	{
		case SCHEMA_ATOMIC_PLAIN:           return "plain";
		case SCHEMA_ATOMIC_T:               return "T";
		case SCHEMA_ATOMIC_COLLECTION_OF_T: return "collection of T";
		case SCHEMA_ATOMIC_TT:              return "TT";
		case SCHEMA_ATOMIC_I:               return "I";
		case SCHEMA_ATOMIC_INVALID:         return "n/a";
		default:                            return "<out of range>";
	}
}

bool IsPlausibleAlignment(unsigned alignment)
{
	return alignment >= 1 && alignment <= 64 && (alignment & (alignment - 1)) == 0;
}

const char* SafeName(const char* name)
{
	return name != nullptr ? name : "(null)";
}

struct DowncastTally
{
	int matched = 0;
	int disagreements = 0;
	const char* matched_name = "(none)";
};

// A template function, not a macro: the calls sit inside a CS2ST_CALL argument list,
// where a #define is undefined behaviour. `expected` comes from the object's own
// category fields, so each row has one correct answer whichever instance was harvested.
template <typename T>
void CheckDowncast(TestContext& context, CSchemaType* type, const char* type_name,
                   SchemaTypeCategory_t category, SchemaAtomicCategory_t atomic,
                   DowncastTally& tally)
{
	const bool expected = (type->m_eTypeCategory == category)
		&& (type->m_eAtomicCategory == atomic);

	const bool is_a = type->IsA<T>();
	const T* as = type->ReinterpretAs<T>();

	if (is_a != expected)
	{
		context.Fail("IsA<%s>() gave %s on a %s/%s type", type_name,
			is_a ? "true" : "false",
			TypeCategoryName(type->m_eTypeCategory),
			AtomicCategoryName(type->m_eAtomicCategory));
		++tally.disagreements;
	}

	// ReinterpretAs is defined via IsA; a disagreement means the templates were instantiated
	// against different category constants (a reordered SchemaTypeCategory_t).
	if ((as != nullptr) != is_a)
	{
		context.Fail("ReinterpretAs<%s>() gave %p but IsA said %s", type_name,
			static_cast<const void*>(as), is_a ? "true" : "false");
		++tally.disagreements;
	}
	if (as != nullptr
		&& static_cast<const void*>(as) != static_cast<const void*>(type))
	{
		context.Fail("ReinterpretAs<%s>() moved the pointer", type_name);
		++tally.disagreements;
	}

	if (is_a)
	{
		++tally.matched;
		tally.matched_name = type_name;
	}
}

} // namespace

bool SchemaSystemSuite::Acquire(TestContext& context)
{
	schema_ = static_cast<ISchemaSystem*>(
		context.QueryInterface("schemasystem", SCHEMASYSTEM_INTERFACE_VERSION));

	if (schema_ == nullptr)
	{
		const Module& module = context.GetModule("schemasystem");
		if (!module.IsValid())
		{
			context.UnavailableCall("ISchemaSystem", "the schemasystem module is not loaded");
		}
		else
		{
			context.UnavailableCall("ISchemaSystem",
				"schemasystem is loaded but does not answer '%s'",
				SCHEMASYSTEM_INTERFACE_VERSION);
		}
		return false;
	}

	context.Note("interface at %p (%s)", static_cast<void*>(schema_),
		SCHEMASYSTEM_INTERFACE_VERSION);
	return true;
}

void SchemaSystemSuite::ExerciseCalls(TestContext& context)
{
	schema_concrete_ = nullptr;
	global_scope_ = nullptr;
	server_scope_ = nullptr;
	probe_scope_ = nullptr;
	probe_scope_name_ = nullptr;
	resolved_scope_key_ = nullptr;
	probe_class_ = nullptr;
	probe_class_name_ = nullptr;
	probe_fields_ = nullptr;
	probe_field_count_ = 0;
	probe_enum_ = nullptr;
	probe_enum_name_ = nullptr;
	probe_type_ = nullptr;
	probe_builtin_type_ = nullptr;
	probe_class_type_ = nullptr;
	probe_enum_type_ = nullptr;
	probe_atomic_type_ = nullptr;
	probe_pointer_type_ = nullptr;

	// Order matters: each phase harvests what the next needs (scopes, classes, fields, types;
	// enum probes prefer a type harvested from a field).
	ExerciseAppSystem(context);
	ExerciseSystemQueries(context);
	InspectSchemaSystemLayout(context);
	EnumerateTypeScopes(context);
	ExerciseScopeResolution(context);
	ExerciseScopeQueries(context);
	ExerciseBuiltinTypes(context);
	ExerciseClassLookups(context);
	InspectTypeScopeLayout(context);
	InspectInternedTypeMaps(context);
	InspectClassInfoLayout(context);
	InspectClassFields(context);
	InspectBaseClasses(context);
	InspectClassMetadata(context);
	ExerciseSchemaTypeVirtuals(context);
	ExerciseAtomicLookups(context);
	ExerciseEnumLookups(context);
	InspectEnumInfoLayout(context);
	InspectEnumerators(context);
	// After the enum probes: the Resolve*Threadsafe rows need probe_enum_.
	ExerciseInternLookups(context);
	ExerciseClassGraph(context);
	NoteSideEffectingCalls(context);
}

void SchemaSystemSuite::ExerciseAppSystem(TestContext& context)
{
	context.Note("[IAppSystem] base slots - if these are wrong, nothing below means anything");

	CS2ST_CALL(context, "IAppSystem::GetTier", {
		const AppSystemTier_t tier = schema_->GetTier();
		// Compared as int: the enum's underlying type may be unsigned.
		const int tier_value = static_cast<int>(tier);
		context.Detail("-> %s (%d)", TierName(tier), tier_value);
		if (tier_value < 0 || tier_value > static_cast<int>(APP_SYSTEM_TIER_OTHER))
		{
			context.Fail("tier %d is outside the enum; slot 7 is probably not GetTier",
				tier_value);
		}
	});

	CS2ST_CALL(context, "IAppSystem::IsSingleton", {
		const bool singleton = schema_->IsSingleton();
		context.Detail("-> %s", singleton ? "true" : "false");
		if (!singleton)
		{
			context.Fail("the schema system is a singleton; "
			             "false here suggests a slot shift");
		}
	});

	CS2ST_CALL(context, "IAppSystem::GetBuildType", {
		const BuildType_t build = schema_->GetBuildType();
		context.Detail("-> %d", static_cast<int>(build));
		if (build != kBuildTypeRelease)
		{
			context.Fail("expected kBuildTypeRelease (%d)", static_cast<int>(kBuildTypeRelease));
		}
	});

	CS2ST_CALL(context, "IAppSystem::GetDependencies", {
		const AppSystemInfo_t* deps = schema_->GetDependencies();
		if (deps == nullptr)
		{
			context.Detail("-> none");
			return;
		}

		// Capped: walking a garbage pointer until a null would hang.
		int count = 0;
		while (count < 64 && deps[count].m_pModuleName != nullptr)
		{
			++count;
		}
		context.Detail("-> %p, %d entr%s%s", static_cast<const void*>(deps),
			count, count == 1 ? "y" : "ies", count == 64 ? " (capped)" : "");
	});

	CS2ST_CALL(context, "IAppSystem::QueryInterface", {
		void* self = schema_->QueryInterface(SCHEMASYSTEM_INTERFACE_VERSION);
		context.Detail("-> %p%s", self,
			(self == static_cast<void*>(schema_)) ? " (itself)" : "");
	});

	context.SkipCall("IAppSystem::Connect", "would re-run schema system startup");
	context.SkipCall("IAppSystem::Init", "would re-run schema system startup");
	context.SkipCall("IAppSystem::Reconnect", "would rebind engine interfaces");
	context.SkipCall("IAppSystem::PreShutdown", "would begin schema system shutdown");
	context.SkipCall("IAppSystem::Shutdown", "would discard every schema binding");
	context.SkipCall("IAppSystem::Disconnect", "would tear down schema interfaces");
}

void SchemaSystemSuite::ExerciseSystemQueries(TestContext& context)
{
	context.Note("[ISchemaSystem] system queries");

	// First call past IAppSystem: a wrong vtable shape (destructor slot) shows here.
	CS2ST_CALL(context, "ISchemaSystem::GlobalTypeScope", {
		global_scope_ = schema_->GlobalTypeScope();
		context.Detail("-> %p", static_cast<void*>(global_scope_));
		if (global_scope_ == nullptr)
		{
			context.Fail("there is always a global type scope");
		}
	});

	CS2ST_CALL(context, "ISchemaSystem::SchemaSystemIsReady", {
		const bool ready = schema_->SchemaSystemIsReady();
		context.Detail("-> %s", ready ? "true" : "false");
		if (!ready)
		{
			// The server is already serving entities, so the schema system is up.
			context.Fail("the schema system reports not ready on a running server");
		}
	});

	CS2ST_CALL(context, "ISchemaSystem::DefaultTypeScopeIsLocal", {
		// A configuration bit with no single correct answer; cross-checked against its field in
		// InspectSchemaSystemLayout.
		context.Detail("-> %s", schema_->DefaultTypeScopeIsLocal() ? "true" : "false");
	});

	// Console output only; the row records that the call returned. The options string is
	// untyped, empty is the safest value.
	CS2ST_CALL(context, "ISchemaSystem::PrintSchemaStats", {
		schema_->PrintSchemaStats("");
		context.Detail("-> returned (output goes to the server console)");
	});

	CS2ST_CALL(context, "ISchemaSystem::PrintSchemaMetaStats", {
		schema_->PrintSchemaMetaStats("");
		context.Detail("-> returned (output goes to the server console)");
	});
}

void SchemaSystemSuite::InspectSchemaSystemLayout(TestContext& context)
{
	context.Note("[CSchemaSystem] struct layout (SDK sizeof: %zu bytes)",
		sizeof(CSchemaSystem));

	// An assumption under test; the two boolean cross-checks below verify it.
	schema_concrete_ = static_cast<CSchemaSystem*>(schema_);

	CS2ST_CALL(context, "CSchemaSystem::m_bSchemaSystemIsReady vs SchemaSystemIsReady()", {
		const bool from_call = schema_->SchemaSystemIsReady();
		const bool from_field = schema_concrete_->m_bSchemaSystemIsReady;
		context.Detail("call %s vs field@0x%zx %s",
			from_call ? "true" : "false",
			static_cast<std::size_t>(offsetof(CSchemaSystem, m_bSchemaSystemIsReady)),
			from_field ? "true" : "false");

		// A getter and its field cannot disagree; otherwise the offset or the slot is wrong and
		// every other read through this pointer is worthless.
		if (from_call != from_field)
		{
			context.Fail("the getter and the field it must be reading disagree");
		}
	});

	CS2ST_CALL(context, "CSchemaSystem::m_bDefaultTypeScopeIsLocal vs DefaultTypeScopeIsLocal()", {
		const bool from_call = schema_->DefaultTypeScopeIsLocal();
		const bool from_field = schema_concrete_->m_bDefaultTypeScopeIsLocal;
		context.Detail("call %s vs field@0x%zx %s",
			from_call ? "true" : "false",
			static_cast<std::size_t>(offsetof(CSchemaSystem, m_bDefaultTypeScopeIsLocal)),
			from_field ? "true" : "false");
		if (from_call != from_field)
		{
			context.Fail("the getter and the field it must be reading disagree");
		}
	});

	CS2ST_CALL(context, "CSchemaSystem (registration counters)", {
		context.Detail("registrations=%d ignored=%d redundant=%d ignoredBytes=%zu connections=%d",
			schema_concrete_->m_nRegistrations,
			schema_concrete_->m_nIgnored,
			schema_concrete_->m_nRedundant,
			schema_concrete_->m_nIgnoredBytes,
			schema_concrete_->m_nNumConnections);

		// Counters: negative is a type-level impossibility. They sit after the two CUtlStringMaps,
		// so a sane value is evidence for the middle of the struct.
		if (schema_concrete_->m_nRegistrations < 0
			|| schema_concrete_->m_nIgnored < 0
			|| schema_concrete_->m_nRedundant < 0)
		{
			context.Fail("a registration counter cannot be negative");
		}
		if (schema_concrete_->m_nRegistrations == 0)
		{
			context.Fail("a running server has registered schema bindings");
		}
		if (schema_concrete_->m_nNumConnections <= 0)
		{
			context.Fail("the schema system has at least one connected module");
		}
	});

	CS2ST_CALL(context, "CSchemaSystem (container counts)", {
		const int modules = schema_concrete_->m_LoadedModules.Count();
		const int manifests = schema_concrete_->m_ResourceManifestDescs.Count();
		const int mismatches = schema_concrete_->m_DetectedSchemaMismatches.Count();
		context.Detail("modules=%d manifests=%d mismatches=%d",
			modules, manifests, mismatches);

		if (modules < 0 || modules > kMaxPlausibleCount
			|| manifests < 0 || manifests > kMaxPlausibleCount
			|| mismatches < 0 || mismatches > kMaxPlausibleCount)
		{
			context.Fail("one of these is not a count");
		}

		// No non-empty assertion: on a live server these four read 0 while m_nRegistrations was
		// 4109 and m_TypeScopes held 17, so they retain nothing after registration. m_TypeScopes
		// sits after m_LoadedModules and read back 17 (= GetNumStrings()), so the layout is right.

		if (mismatches > 0)
		{
			// Reported by the engine itself: two of its modules disagree about a binding.
			context.Suspect("the engine itself detected %d schema binding mismatch(es)",
				mismatches);
		}
	});

	// ISchemaSystem declares no data members; its vtable is covered as calls.
	context.Note("  ISchemaSystem declares no data members; nothing to inspect "
	             "above CSchemaSystem");

	StructInspector inspect(context, "CSchemaSystem",
		schema_concrete_, sizeof(CSchemaSystem));

	// Only fields that carry a judgement; the ConCommand accessors and the mutex between are
	// covered indirectly by the counters after them landing sanely.
	inspect.Raw    ("m_ResourceManifestDescs",
	                                 offsetof(CSchemaSystem, m_ResourceManifestDescs), 16);
	inspect.Int32  ("m_nNumConnections",
	                                 offsetof(CSchemaSystem, m_nNumConnections), 0, INT32_MAX);
	inspect.Raw    ("m_LoadedModules", offsetof(CSchemaSystem, m_LoadedModules), 16);
	inspect.Raw    ("m_DetectedSchemaMismatches",
	                                 offsetof(CSchemaSystem, m_DetectedSchemaMismatches), 16);
	inspect.Bool   ("m_bDefaultTypeScopeIsLocal",
	                                 offsetof(CSchemaSystem, m_bDefaultTypeScopeIsLocal));
	inspect.Bool   ("m_bSchemaSystemIsReady",
	                                 offsetof(CSchemaSystem, m_bSchemaSystemIsReady));
	inspect.Raw    ("m_TypeScopes",  offsetof(CSchemaSystem, m_TypeScopes), 16);
	inspect.Raw    ("m_BindingsAddressRanges",
	                                 offsetof(CSchemaSystem, m_BindingsAddressRanges), 16);
	inspect.Int32  ("m_nRegistrations",
	                                 offsetof(CSchemaSystem, m_nRegistrations), 0, INT32_MAX);
	inspect.Int32  ("m_nIgnored",    offsetof(CSchemaSystem, m_nIgnored), 0, INT32_MAX);
	inspect.Int32  ("m_nRedundant",  offsetof(CSchemaSystem, m_nRedundant), 0, INT32_MAX);
	inspect.UInt64 ("m_nIgnoredBytes",
	                                 offsetof(CSchemaSystem, m_nIgnoredBytes));
	inspect.Summarize();
}

void SchemaSystemSuite::EnumerateTypeScopes(TestContext& context)
{
	context.Note("[CSchemaSystem::m_TypeScopes] registered type scopes");

	if (schema_concrete_ == nullptr)
	{
		context.SkipCall("CSchemaSystem::m_TypeScopes", "no concrete pointer to read");
		return;
	}

	int scope_count = 0;

	CS2ST_CALL(context, "CSchemaSystem::m_TypeScopes.GetNumStrings", {
		scope_count = schema_concrete_->m_TypeScopes.GetNumStrings();
		context.Detail("-> %d scope(s)", scope_count);
		if (scope_count <= 0)
		{
			context.Fail("a running server has type scopes registered");
		}
		else if (scope_count > kMaxPlausibleCount)
		{
			context.Fail("%d is not a count; m_TypeScopes is misplaced", scope_count);
			scope_count = 0;
		}
	});

	if (scope_count <= 0)
	{
		return;
	}

	const int walked = (scope_count < kMaxEntriesScanned) ? scope_count : kMaxEntriesScanned;

	// One scope per guarded call so a fault names the index.
	for (int i = 0; i < walked; ++i)
	{
		char target[80];
		std::snprintf(target, sizeof(target), "m_TypeScopes[%d]", i);

		CS2ST_CALL(context, target, {
			const char* name = schema_concrete_->m_TypeScopes.String(i);
			CSchemaSystemTypeScope* scope = schema_concrete_->m_TypeScopes[i];
			context.Detail("\"%.80s\" -> %p", SafeName(name), static_cast<void*>(scope));

			if (name == nullptr)
			{
				context.Fail("a registered scope always has a name");
				return;
			}
			if (scope == nullptr)
			{
				context.Fail("a registered scope name maps to a null scope");
				return;
			}

			// Oracle: the name came from the map's symbol table, so feeding it back must return the
			// identical pointer.
			CSchemaSystemTypeScope* found = schema_->FindTypeScopeForModule(name);
			if (found != scope)
			{
				context.Fail("FindTypeScopeForModule(\"%.60s\") gave %p, the map holds %p",
					name, static_cast<void*>(found), static_cast<void*>(scope));
			}

			// Keep the server scope under its registered name for later lookups.
			if (server_scope_ == nullptr && std::strstr(name, "server") != nullptr)
			{
				server_scope_ = scope;
				resolved_scope_key_ = name;
			}
		});
	}

	if (scope_count > walked)
	{
		context.Note("  ... %d more scope(s) not walked", scope_count - walked);
	}

	if (server_scope_ != nullptr)
	{
		context.Note("  server scope keyed as \"%.80s\" -> %p",
			SafeName(resolved_scope_key_), static_cast<void*>(server_scope_));
	}
	else
	{
		context.Note("  no scope name contained \"server\"; "
		             "class probes will use the global scope");
	}

	probe_scope_ = (server_scope_ != nullptr) ? server_scope_ : global_scope_;
	probe_scope_name_ = (server_scope_ != nullptr) ? "server module" : "global";
}

void SchemaSystemSuite::ExerciseScopeResolution(TestContext& context)
{
	context.Note("[ISchemaSystem] scope resolution");

	if (resolved_scope_key_ == nullptr || server_scope_ == nullptr)
	{
		context.SkipCall("ISchemaSystem::FindOrCreateTypeScopeForModule",
			"no registered scope name to pass; calling it with a name that does "
			"not exist would create a scope on a live server");
		context.SkipCall("ISchemaSystem::GetTypeScopeForBinding", "same reason");
		return;
	}

	CS2ST_CALL(context, "ISchemaSystem::FindOrCreateTypeScopeForModule", {
		// Safe only because the name is known to exist (a hit creates nothing); any other name
		// would add a scope to a running server.
		CSchemaSystemTypeScope* scope =
			schema_->FindOrCreateTypeScopeForModule(resolved_scope_key_);
		context.Detail("-> %p for \"%.60s\" (find gave %p)",
			static_cast<void*>(scope), resolved_scope_key_,
			static_cast<void*>(server_scope_));
		if (scope != server_scope_)
		{
			context.Fail("create-or-find disagrees with find for an existing scope");
		}
	});

	CS2ST_CALL(context, "ISchemaSystem::FindTypeScopeForModule (binding-name out param)", {
		// Out pointer for the binding name, seeded with a sentinel to tell "not written" from null.
		const char* binding_name = reinterpret_cast<const char*>(-1);
		CSchemaSystemTypeScope* scope =
			schema_->FindTypeScopeForModule(resolved_scope_key_, &binding_name);
		const bool written = (binding_name != reinterpret_cast<const char*>(-1));
		context.Detail("-> %p, binding name %s\"%.60s\"",
			static_cast<void*>(scope),
			written ? "" : "NOT WRITTEN ",
			written && binding_name != nullptr ? binding_name : "");
		if (scope != server_scope_)
		{
			context.Fail("the two-argument overload disagrees with the one-argument form");
		}
	});

	// All three SchemaTypeScope_t values against the same module name. Measured live: with a
	// module name all three returned that module's scope (GLOBAL included, while
	// DefaultTypeScopeIsLocal was false) and the SDK documents no selection rule, so only
	// non-null and a scope seen elsewhere in this suite are asserted.
	struct BindingScopeCase
	{
		SchemaTypeScope_t value;
		const char* label;
	};
	const BindingScopeCase binding_cases[] = {
		{SCHEMA_GLOBAL_TYPE_SCOPE, "GLOBAL"},
		{SCHEMA_MODULE_LOCAL_TYPE_SCOPE, "MODULE_LOCAL"},
		{SCHEMA_DEFAULT_TYPE_SCOPE, "DEFAULT"},
	};

	for (const BindingScopeCase& binding_case : binding_cases)
	{
		const std::string target =
			std::string("ISchemaSystem::GetTypeScopeForBinding(") + binding_case.label + ")";
		CS2ST_CALL(context, target, {
			// Safe for the same reason (nothing is created).
			CSchemaSystemTypeScope* scope = schema_->GetTypeScopeForBinding(
				binding_case.value, resolved_scope_key_);

			const char* which = "an unrecognised scope";
			if (scope == server_scope_)      { which = "the module scope"; }
			else if (scope == global_scope_) { which = "the global scope"; }

			context.Detail("-> %p (%s); module=%p global=%p, DefaultTypeScopeIsLocal=%s",
				static_cast<void*>(scope), which,
				static_cast<void*>(server_scope_), static_cast<void*>(global_scope_),
				schema_->DefaultTypeScopeIsLocal() ? "true" : "false");

			if (scope == nullptr)
			{
				context.Fail("a binding always resolves to some scope");
			}
			else if (scope != server_scope_ && scope != global_scope_)
			{
				// Type-level: the answer must be a scope; only the module's and the global one are identifiable.
				context.Fail("neither the module scope nor the global scope");
			}
		});
	}
}

void SchemaSystemSuite::ExerciseScopeQueries(TestContext& context)
{
	context.Note("[CSchemaSystemTypeScope] scope queries (%s scope)",
		probe_scope_name_ != nullptr ? probe_scope_name_ : "no");

	if (probe_scope_ == nullptr)
	{
		context.SkipCall("CSchemaSystemTypeScope::<all>",
			"no type scope was resolved; nothing to ask");
		return;
	}

	CS2ST_CALL(context, "CSchemaSystemTypeScope::GetScopeName", {
		const char* name = probe_scope_->GetScopeName();
		context.Detail("-> \"%.100s\"", SafeName(name));
		if (name == nullptr || name[0] == '\0')
		{
			context.Fail("a scope always carries a name");
		}
	});

	CS2ST_CALL(context, "CSchemaSystemTypeScope::IsGlobalScope", {
		const bool is_global = probe_scope_->IsGlobalScope();
		const bool should_be_global = (probe_scope_ == global_scope_);
		context.Detail("-> %s (asked for the %s scope)",
			is_global ? "true" : "false", probe_scope_name_);

		// The scope asked for is known, so the object's own answer must match.
		if (is_global != should_be_global)
		{
			context.Fail("the %s scope reports IsGlobalScope() == %s",
				probe_scope_name_, is_global ? "true" : "false");
		}
	});

	// Both scopes: the global one answers a different set of lookups.
	if (global_scope_ != nullptr && global_scope_ != probe_scope_)
	{
		CS2ST_CALL(context, "CSchemaSystemTypeScope::GetScopeName (global scope)", {
			const char* name = global_scope_->GetScopeName();
			context.Detail("-> \"%.100s\"", SafeName(name));
			if (name == nullptr)
			{
				context.Fail("a scope always carries a name");
			}
		});

		CS2ST_CALL(context, "CSchemaSystemTypeScope::IsGlobalScope (global scope)", {
			const bool is_global = global_scope_->IsGlobalScope();
			context.Detail("-> %s", is_global ? "true" : "false");
			if (!is_global)
			{
				context.Fail("the global scope must report itself as global");
			}
		});
	}

	CS2ST_CALL(context, "CSchemaSystemTypeScope::m_pGlobalTypeScope vs GlobalTypeScope()", {
		// A module scope points back at the global one; the field sits early in the struct, so
		// this pins the head of a 20 KB declaration.
		CSchemaSystemTypeScope* from_field = probe_scope_->m_pGlobalTypeScope;
		context.Detail("field@0x%zx %p vs GlobalTypeScope() %p",
			static_cast<std::size_t>(offsetof(CSchemaSystemTypeScope, m_pGlobalTypeScope)),
			static_cast<void*>(from_field), static_cast<void*>(global_scope_));
		if (from_field != global_scope_)
		{
			// The global scope's own back-pointer may be null or self.
			if (probe_scope_ == global_scope_)
			{
				context.Suspect("the global scope's own back-pointer is %p",
					static_cast<void*>(from_field));
			}
			else
			{
				context.Fail("the scope's global back-pointer is not the global scope");
			}
		}
	});
}

// Builtins: an address computed from the SDK layout with offsetof against a virtual call's
// return value confirms vtable slot and struct layout from two descriptions sharing no code.

void SchemaSystemSuite::ExerciseBuiltinTypes(TestContext& context)
{
	context.Note("[builtin types] Type_Builtin vs GetSchemaBuiltinType vs "
	             "FindBuiltinTypeByName vs &m_BuiltinTypes[i]");

	if (probe_scope_ == nullptr)
	{
		context.SkipCall("CSchemaSystemTypeScope::Type_Builtin", "no type scope resolved");
		context.SkipCall("CSchemaSystemTypeScope::FindBuiltinTypeByName", "no type scope resolved");
		context.SkipCall("ISchemaSystem::GetSchemaBuiltinType", "no type scope resolved");
		return;
	}

	// Checked on the global scope: a module scope reports false because it has no builtin
	// array of its own.
	if (global_scope_ != nullptr)
	{
		CS2ST_CALL(context, "CSchemaSystemTypeScope::m_bBuiltinTypesInitialized (global)", {
			const bool initialised = global_scope_->m_bBuiltinTypesInitialized;
			context.Detail("-> %s", initialised ? "true" : "false");
			if (!initialised)
			{
				context.Fail("the global scope owns the builtin array and must have "
				             "initialised it");
			}
		});
	}

	if (probe_scope_ != global_scope_)
	{
		CS2ST_CALL(context, "CSchemaSystemTypeScope::m_bBuiltinTypesInitialized (module)", {
			// Recorded: false is expected for a scope that defers to the global array.
			const bool initialised = probe_scope_->m_bBuiltinTypesInitialized;
			context.Detail("-> %s%s", initialised ? "true" : "false",
				initialised ? " (this module scope has its own array)"
				            : " (defers to the global scope's array, as expected)");
		});
	}

	for (const BuiltinTypeExpectation& expectation : kBuiltinTypes)
	{
		char target[96];
		std::snprintf(target, sizeof(target), "builtin[%d] %s",
			static_cast<int>(expectation.type), expectation.schema_name);

		CS2ST_CALL(context, target, {
			// Type_Builtin indexes the pre-initialised array and interns nothing, so it is safe to call.
			SchemaMetaInfoHandle_t<CSchemaType_Builtin> by_enum =
				probe_scope_->Type_Builtin(expectation.type);
			CSchemaType_Builtin* from_scope = by_enum.Get();

			SchemaMetaInfoHandle_t<CSchemaType_Builtin> by_system =
				schema_->GetSchemaBuiltinType(expectation.type);
			CSchemaType_Builtin* from_system = by_system.Get();

			SchemaMetaInfoHandle_t<CSchemaType_Builtin> by_name =
				probe_scope_->FindBuiltinTypeByName(expectation.schema_name);
			CSchemaType_Builtin* from_name = by_name.Get();

			// Element address from the SDK declaration, based on the GLOBAL scope where the array lives
			// (a module scope returns a pointer into it). Live: Type_Builtin(0) on libserver.so
			// 0x7fc0c0db8c98 minus GlobalTypeScope() 0x7fc0c0db8b80 = 0x118 = offsetof(m_BuiltinTypes);
			// stride 0x28 = sizeof(CSchemaType_Builtin).
			const CSchemaSystemTypeScope* owner =
				(global_scope_ != nullptr) ? global_scope_ : probe_scope_;
			const CSchemaType_Builtin* from_layout =
				reinterpret_cast<const CSchemaType_Builtin*>(
					reinterpret_cast<const unsigned char*>(owner)
					+ offsetof(CSchemaSystemTypeScope, m_BuiltinTypes)
					+ sizeof(CSchemaType_Builtin) * static_cast<std::size_t>(expectation.type));

			context.Detail("scope=%p system=%p byName=%p layout=%p (global+0x%zx)",
				static_cast<void*>(from_scope), static_cast<void*>(from_system),
				static_cast<void*>(from_name), static_cast<const void*>(from_layout),
				static_cast<std::size_t>(offsetof(CSchemaSystemTypeScope, m_BuiltinTypes)
					+ sizeof(CSchemaType_Builtin) * static_cast<std::size_t>(expectation.type)));

			if (from_scope == nullptr)
			{
				context.Fail("Type_Builtin returned null for a pre-installed builtin");
				return;
			}
			// Oracle: the virtual call's result against the address from the SDK layout; agreement
			// confirms slot, array offset and sizeof(CSchemaType_Builtin).
			if (from_scope != from_layout)
			{
				context.Fail("Type_Builtin gave %p, the SDK's layout puts "
				             "m_BuiltinTypes[%d] at %p; offset 0x%zx or "
				             "sizeof(CSchemaType_Builtin)=%zu has moved",
					static_cast<void*>(from_scope), static_cast<int>(expectation.type),
					static_cast<const void*>(from_layout),
					static_cast<std::size_t>(offsetof(CSchemaSystemTypeScope, m_BuiltinTypes)),
					sizeof(CSchemaType_Builtin));
			}
			// The owner is the global scope, so these must agree exactly.
			if (from_system != from_scope)
			{
				context.Fail("GetSchemaBuiltinType gave %p but the scope gave %p",
					static_cast<void*>(from_system), static_cast<void*>(from_scope));
			}
			// The name column is a guess at schema's spelling; a miss says nothing about the layout.
			if (from_name == nullptr)
			{
				context.Detail("scope=%p system=%p byName=(none, \"%s\" is our guess) layout=%p",
					static_cast<void*>(from_scope), static_cast<void*>(from_system),
					expectation.schema_name, static_cast<const void*>(from_layout));
			}
			else if (from_name != from_scope)
			{
				context.Fail("FindBuiltinTypeByName(\"%s\") resolved to a different builtin",
					expectation.schema_name);
			}

			if (from_scope->m_eBuiltinType != expectation.type)
			{
				context.Fail("asked for builtin %d, the object says %d",
					static_cast<int>(expectation.type),
					static_cast<int>(from_scope->m_eBuiltinType));
			}
			if (expectation.expected_size != 0
				&& from_scope->m_nSize != expectation.expected_size)
			{
				context.Fail("%s is %u bytes; m_nSize says %u",
					expectation.schema_name, expectation.expected_size,
					static_cast<unsigned>(from_scope->m_nSize));
			}
			if (from_scope->m_eTypeCategory != SCHEMA_TYPE_BUILTIN)
			{
				context.Fail("a builtin's category is %s, not %s",
					TypeCategoryName(SCHEMA_TYPE_BUILTIN),
					TypeCategoryName(from_scope->m_eTypeCategory));
			}
		});
	}

	// One builtin doubles as a CSchemaType instance for the virtual sweep; everything about it is known.
	CS2ST_CALL(context, "builtin int32 (kept for the CSchemaType sweep)", {
		SchemaMetaInfoHandle_t<CSchemaType_Builtin> handle =
			probe_scope_->Type_Builtin(SCHEMA_BUILTIN_TYPE_INT32);
		probe_builtin_type_ = handle.Get();
		context.Detail("-> %p", static_cast<void*>(probe_builtin_type_));
	});
}

void SchemaSystemSuite::ExerciseClassLookups(TestContext& context)
{
	context.Note("[CSchemaSystemTypeScope] class lookups");

	if (probe_scope_ == nullptr)
	{
		context.SkipCall("CSchemaSystemTypeScope::FindDeclaredClass", "no type scope resolved");
		return;
	}

	// Every candidate is logged, so the log shows which ones the build has.
	int resolved = 0;
	for (const char* class_name : kProbeClassNames)
	{
		const std::string target =
			std::string("CSchemaSystemTypeScope::FindDeclaredClass(\"") + class_name + "\")";
		CS2ST_CALL(context, target, {
			SchemaMetaInfoHandle_t<CSchemaClassInfo> handle =
				probe_scope_->FindDeclaredClass(class_name);
			CSchemaClassInfo* info = handle.Get();
			if (info == nullptr)
			{
				context.Detail("-> (not in this scope)");
				return;
			}

			++resolved;
			context.Detail("-> %p, %d bytes, %u field(s)", static_cast<void*>(info),
				info->m_nSizeOf, static_cast<unsigned>(info->m_nNumFields));

			if (probe_class_ == nullptr)
			{
				probe_class_ = info;
				probe_class_name_ = class_name;
			}
		});
	}

	CS2ST_CALL(context, "CSchemaSystemTypeScope (probe classes resolved)", {
		context.Detail("%d of %zu resolved", resolved,
			sizeof(kProbeClassNames) / sizeof(kProbeClassNames[0]));
		if (resolved == 0)
		{
			// Which classes exist is not asserted, but a scope with none of the base entity types is not working.
			context.Fail("no probe class resolved; property access is dead");
		}
	});

	CS2ST_CALL(context, "ISchemaSystem::FindClassByScopedName", {
		SchemaMetaInfoHandle_t<CSchemaClassInfo> handle =
			schema_->FindClassByScopedName("CBaseEntity");
		CSchemaClassInfo* info = handle.Get();
		context.Detail("-> %p for \"CBaseEntity\"", static_cast<void*>(info));
		if (info != nullptr && info->m_pName != nullptr
			&& std::strcmp(info->m_pName, "CBaseEntity") != 0)
		{
			context.Fail("the binding returned is named \"%.60s\"", info->m_pName);
		}
	});

	if (probe_class_ == nullptr)
	{
		return;
	}

	// The same lookup without the handle wrapper must return the same object; catches a slot swap.
	CS2ST_CALL(context, "CSchemaSystemTypeScope::FindRawClassBinding(name)", {
		CSchemaClassInfo* raw = probe_scope_->FindRawClassBinding(probe_class_name_);
		context.Detail("-> %p for \"%s\" (FindDeclaredClass gave %p)",
			static_cast<void*>(raw), probe_class_name_, static_cast<void*>(probe_class_));
		if (raw != probe_class_)
		{
			context.Fail("the two lookups disagree about the same class name");
		}
	});

	// The pure-find half of the Type_ family; the binding's m_pTypeOf is the oracle.
	CS2ST_CALL(context, "CSchemaSystemTypeScope::FindType_DeclaredClass(name)", {
		CSchemaType_DeclaredClass* type =
			probe_scope_->FindType_DeclaredClass(probe_class_name_);
		context.Detail("-> %p (the binding's m_pTypeOf is %p)",
			static_cast<void*>(type), static_cast<void*>(probe_class_->m_pTypeOf));
		if (type == nullptr)
		{
			context.Fail("a declared class always has a declared-class type");
			return;
		}
		if (type != probe_class_->m_pTypeOf)
		{
			context.Fail("the interned type is not the one the binding points at");
		}
		if (type->m_pClassInfo != probe_class_)
		{
			context.Fail("the type's m_pClassInfo is %p, not this binding",
				static_cast<void*>(type->m_pClassInfo));
		}
		if (type->m_eTypeCategory != SCHEMA_TYPE_DECLARED_CLASS)
		{
			context.Fail("category is %s, not %s",
				TypeCategoryName(type->m_eTypeCategory),
				TypeCategoryName(SCHEMA_TYPE_DECLARED_CLASS));
		}
	});

	CS2ST_CALL(context, "ISchemaSystem::GetClassModuleName", {
		const char* module = schema_->GetClassModuleName(probe_class_);
		context.Detail("-> \"%.80s\" for %s", SafeName(module), probe_class_name_);
		if (module == nullptr)
		{
			context.Fail("a registered class came from some module");
		}
	});

	CS2ST_CALL(context, "ISchemaSystem::GetClassProjectName", {
		const char* project = schema_->GetClassProjectName(probe_class_);
		context.Detail("-> \"%.80s\" for %s", SafeName(project), probe_class_name_);
	});

	CS2ST_CALL(context, "ISchemaSystem::ScopedNameForClass", {
		// Heap allocation disabled: a fault mid-call skips destructors, a stack-only buffer cannot leak.
		CBufferStringN<256> scoped(false);
		schema_->ScopedNameForClass(probe_class_, scoped);
		context.Detail("-> \"%.200s\" (%d/%d bytes)",
			scoped.Get(), scoped.Length(), scoped.AllocatedNum());
		if (scoped.Length() == 0)
		{
			context.Fail("a registered class always has a scoped name");
		}
		else if (std::strstr(scoped.Get(), probe_class_name_) == nullptr)
		{
			context.Fail("the scoped name does not contain \"%s\"", probe_class_name_);
		}
		else if (scoped.Length() > scoped.AllocatedNum())
		{
			context.Fail("length exceeds the allocation; CBufferString's layout does not hold");
		}
	});

	// Round trip: the scoped name must resolve back to the same binding.
	CS2ST_CALL(context, "ISchemaSystem::ScopedNameForClass -> FindClassByScopedName", {
		CBufferStringN<256> scoped(false);
		schema_->ScopedNameForClass(probe_class_, scoped);
		if (scoped.Length() == 0)
		{
			context.Detail("-> no scoped name to round trip");
			return;
		}

		SchemaMetaInfoHandle_t<CSchemaClassInfo> handle =
			schema_->FindClassByScopedName(scoped.Get());
		context.Detail("\"%.120s\" -> %p (expected %p)", scoped.Get(),
			static_cast<void*>(handle.Get()), static_cast<void*>(probe_class_));
		if (handle.Get() != probe_class_)
		{
			context.Fail("the scoped name does not resolve back to its own class");
		}
	});
}

void SchemaSystemSuite::ExerciseEnumLookups(TestContext& context)
{
	context.Note("[CSchemaSystemTypeScope] enum lookups");

	if (probe_scope_ == nullptr)
	{
		context.SkipCall("CSchemaSystemTypeScope::FindDeclaredEnum", "no type scope resolved");
		return;
	}

	for (const char* enum_name : kProbeEnumNames)
	{
		const std::string target =
			std::string("CSchemaSystemTypeScope::FindDeclaredEnum(\"") + enum_name + "\")";
		CS2ST_CALL(context, target, {
			SchemaMetaInfoHandle_t<CSchemaEnumInfo> handle =
				probe_scope_->FindDeclaredEnum(enum_name);
			CSchemaEnumInfo* info = handle.Get();
			if (info == nullptr)
			{
				context.Detail("-> (not in this scope)");
				return;
			}
			context.Detail("-> %p, %u byte(s), %u enumerator(s)", static_cast<void*>(info),
				static_cast<unsigned>(info->m_nSizeOf),
				static_cast<unsigned>(info->m_nNumEnumerators));
			if (probe_enum_ == nullptr)
			{
				probe_enum_ = info;
				probe_enum_name_ = enum_name;
			}
		});
	}

	// Fallback: an enum harvested from a live class field; also cross-validates CSchemaType_DeclaredEnum.
	if (probe_enum_ == nullptr && probe_enum_type_ != nullptr)
	{
		CS2ST_CALL(context, "enum binding from a live class field", {
			CSchemaType_DeclaredEnum* declared =
				static_cast<CSchemaType_DeclaredEnum*>(probe_enum_type_);
			probe_enum_ = declared->m_pEnumInfo;
			probe_enum_name_ = (probe_enum_ != nullptr) ? probe_enum_->m_pName : nullptr;
			context.Detail("-> %p \"%.60s\" via %s",
				static_cast<void*>(probe_enum_), SafeName(probe_enum_name_),
				SafeName(declared->m_sTypeName.Get()));
			if (probe_enum_ == nullptr)
			{
				context.Fail("a declared-enum type with no enum info behind it");
			}
		});
	}

	if (probe_enum_ == nullptr || probe_enum_name_ == nullptr)
	{
		context.SkipCall("CSchemaSystemTypeScope::FindRawEnumBinding",
			"no enum binding resolved, by name or from a class field");
		context.SkipCall("CSchemaSystemTypeScope::FindType_DeclaredEnum", "same reason");
		context.SkipCall("ISchemaSystem::ScopedNameForEnum", "same reason");
		context.SkipCall("ISchemaSystem::GetEnumModuleName", "same reason");
		context.SkipCall("ISchemaSystem::GetEnumProjectName", "same reason");
		context.SkipCall("ISchemaSystem::FindEnumByScopedName", "same reason");
		return;
	}

	CS2ST_CALL(context, "CSchemaSystemTypeScope::FindRawEnumBinding(name)", {
		CSchemaEnumInfo* raw = probe_scope_->FindRawEnumBinding(probe_enum_name_);
		context.Detail("-> %p for \"%.60s\" (we hold %p)",
			static_cast<void*>(raw), probe_enum_name_, static_cast<void*>(probe_enum_));
		if (raw != probe_enum_)
		{
			context.Fail("the raw lookup disagrees about the same enum name");
		}
	});

	CS2ST_CALL(context, "CSchemaSystemTypeScope::FindType_DeclaredEnum(name)", {
		CSchemaType_DeclaredEnum* type =
			probe_scope_->FindType_DeclaredEnum(probe_enum_name_);
		context.Detail("-> %p for \"%.60s\"", static_cast<void*>(type), probe_enum_name_);
		if (type == nullptr)
		{
			context.Fail("a declared enum always has a declared-enum type");
			return;
		}
		if (type->m_pEnumInfo != probe_enum_)
		{
			context.Fail("the type's m_pEnumInfo is %p, not this binding",
				static_cast<void*>(type->m_pEnumInfo));
		}
		if (type->m_eTypeCategory != SCHEMA_TYPE_DECLARED_ENUM)
		{
			context.Fail("category is %s, not %s",
				TypeCategoryName(type->m_eTypeCategory),
				TypeCategoryName(SCHEMA_TYPE_DECLARED_ENUM));
		}
	});

	CS2ST_CALL(context, "ISchemaSystem::GetEnumModuleName", {
		const char* module = schema_->GetEnumModuleName(probe_enum_);
		context.Detail("-> \"%.80s\" for %.60s", SafeName(module), probe_enum_name_);
		if (module == nullptr)
		{
			context.Fail("a registered enum came from some module");
		}
	});

	CS2ST_CALL(context, "ISchemaSystem::GetEnumProjectName", {
		const char* project = schema_->GetEnumProjectName(probe_enum_);
		context.Detail("-> \"%.80s\" for %.60s", SafeName(project), probe_enum_name_);
	});

	CS2ST_CALL(context, "ISchemaSystem::ScopedNameForEnum", {
		CBufferStringN<256> scoped(false);
		schema_->ScopedNameForEnum(probe_enum_, scoped);
		context.Detail("-> \"%.200s\" (%d/%d bytes)",
			scoped.Get(), scoped.Length(), scoped.AllocatedNum());
		if (scoped.Length() == 0)
		{
			context.Fail("a registered enum always has a scoped name");
		}
		else if (std::strstr(scoped.Get(), probe_enum_name_) == nullptr)
		{
			context.Fail("the scoped name does not contain \"%.60s\"", probe_enum_name_);
		}
	});

	CS2ST_CALL(context, "ISchemaSystem::ScopedNameForEnum -> FindEnumByScopedName", {
		CBufferStringN<256> scoped(false);
		schema_->ScopedNameForEnum(probe_enum_, scoped);
		if (scoped.Length() == 0)
		{
			context.Detail("-> no scoped name to round trip");
			return;
		}

		SchemaMetaInfoHandle_t<CSchemaEnumInfo> handle =
			schema_->FindEnumByScopedName(scoped.Get());
		context.Detail("\"%.120s\" -> %p (expected %p)", scoped.Get(),
			static_cast<void*>(handle.Get()), static_cast<void*>(probe_enum_));
		if (handle.Get() != probe_enum_)
		{
			context.Fail("the scoped name does not resolve back to its own enum");
		}
	});
}

void SchemaSystemSuite::ExerciseAtomicLookups(TestContext& context)
{
	context.Note("[CSchemaSystemTypeScope] atomic type lookups");

	if (probe_scope_ == nullptr || probe_atomic_type_ == nullptr)
	{
		context.SkipCall("CSchemaSystemTypeScope::FindType_Atomic",
			"no atomic type among the probe class's fields, so no atomic ID to pass");
		return;
	}

	CSchemaType_Atomic* atomic = static_cast<CSchemaType_Atomic*>(probe_atomic_type_);

	CS2ST_CALL(context, "CSchemaType_Atomic (fields of a live atomic type)", {
		context.Detail("\"%.60s\" atomicID=%d size=%u alignment=%u info=%p category=%s",
			SafeName(atomic->m_sTypeName.Get()),
			atomic->m_nAtomicID,
			static_cast<unsigned>(atomic->m_nSize),
			static_cast<unsigned>(atomic->m_nAlignment),
			static_cast<void*>(atomic->m_pAtomicInfo),
			AtomicCategoryName(atomic->m_eAtomicCategory));

		if (atomic->m_nAtomicID < 0)
		{
			context.Fail("an atomic ID is an index; negative is impossible");
		}
		if (atomic->m_nSize == 0)
		{
			context.Fail("an atomic type occupies at least one byte");
		}
		if (!IsPlausibleAlignment(atomic->m_nAlignment))
		{
			context.Fail("%u is not a power-of-two alignment",
				static_cast<unsigned>(atomic->m_nAlignment));
		}
	});

	// Only the plain form is fed back; the _T / _TT / _CollectionOfT / _I variants also key on a
	// template type whose pair is not known here.
	if (atomic->m_eAtomicCategory == SCHEMA_ATOMIC_PLAIN)
	{
		CS2ST_CALL(context, "CSchemaSystemTypeScope::FindType_Atomic(id)", {
			SchemaMetaInfoHandle_t<CSchemaType_Atomic> handle =
				probe_scope_->FindType_Atomic(atomic->m_nAtomicID);
			context.Detail("-> %p for atomicID %d (we hold %p)",
				static_cast<void*>(handle.Get()), atomic->m_nAtomicID,
				static_cast<void*>(atomic));
			if (handle.Get() != atomic)
			{
				// A module-local atomic found through another scope may be a different object: Suspect.
				context.Suspect("the interned atomic for this ID is a different object");
			}
		});
	}
	else
	{
		context.SkipCall("CSchemaSystemTypeScope::FindType_Atomic",
			"the harvested atomic is category %s, whose lookup key needs a "
			"template type this probe cannot supply",
			AtomicCategoryName(atomic->m_eAtomicCategory));
	}

	if (atomic->m_pAtomicInfo != nullptr)
	{
		CS2ST_CALL(context, "SchemaAtomicTypeInfo_t (fields)", {
			const SchemaAtomicTypeInfo_t* info = atomic->m_pAtomicInfo;
			context.Detail("\"%.60s\" token \"%.40s\" id=%d meta=%d @%p",
				SafeName(info->m_pszName), SafeName(info->m_pszTokenName),
				info->m_nAtomicID, info->m_nStaticMetadataCount,
				static_cast<const void*>(info->m_pStaticMetadata));

			if (info->m_nAtomicID != atomic->m_nAtomicID)
			{
				context.Fail("the type says ID %d, its info says %d",
					atomic->m_nAtomicID, info->m_nAtomicID);
			}
			if (info->m_nStaticMetadataCount < 0)
			{
				context.Fail("a metadata count cannot be negative");
			}
			if ((info->m_nStaticMetadataCount > 0) != (info->m_pStaticMetadata != nullptr))
			{
				context.Fail("count %d but array %p", info->m_nStaticMetadataCount,
					static_cast<const void*>(info->m_pStaticMetadata));
			}
		});

		StructInspector inspect(context, "SchemaAtomicTypeInfo_t",
			atomic->m_pAtomicInfo, sizeof(SchemaAtomicTypeInfo_t));
		inspect.String ("m_pszName",         offsetof(SchemaAtomicTypeInfo_t, m_pszName));
		inspect.String ("m_pszTokenName",    offsetof(SchemaAtomicTypeInfo_t, m_pszTokenName));
		inspect.Int32  ("m_nAtomicID",       offsetof(SchemaAtomicTypeInfo_t, m_nAtomicID), 0, INT32_MAX);
		inspect.Int32  ("m_nStaticMetadataCount",
		                                     offsetof(SchemaAtomicTypeInfo_t, m_nStaticMetadataCount),
		                                     0, INT32_MAX);
		inspect.Pointer("m_pStaticMetadata", offsetof(SchemaAtomicTypeInfo_t, m_pStaticMetadata));
		inspect.Summarize();
	}
	else
	{
		context.SkipCall("SchemaAtomicTypeInfo_t", "the atomic type carries no info pointer");
	}
}

// Type_* creates on a miss; called with a key already in the scope's own maps it is a hit
// and must return the map's object. Keys, including the atomic tuples, are read from the
// interned maps.

namespace
{

template <typename Map>
bool HasFirstEntry(const Map& map)
{
	return map.Count() > 0 && map.IsValidIndex(0);
}

void ReportInternHit(TestContext& context, const void* got, const void* entry)
{
	context.Detail("-> %p (the map holds %p)", got, entry);
	if (got == nullptr)
	{
		context.Fail("a lookup with a key that is in the map returned null");
	}
	else if (got != entry)
	{
		// Suspect and not Fail: a module scope may legitimately answer from the
		// global scope's copy, and the SDK does not say which one wins.
		context.Suspect("the lookup returned a different object than the map holds");
	}
}

} // namespace

void SchemaSystemSuite::ExerciseInternLookups(TestContext& context)
{
	context.Note("[CSchemaSystemTypeScope] Type_* / FindType_Atomic_* called with "
	             "keys read out of the scope's own interned maps");

	if (probe_scope_ == nullptr)
	{
		context.SkipCall("CSchemaSystemTypeScope::Type_Ptr", "no type scope resolved");
		context.SkipCall("CSchemaSystemTypeScope::Type_Atomic*", "no type scope resolved");
		context.SkipCall("CSchemaSystemTypeScope::Type_DeclaredClass", "no type scope resolved");
		context.SkipCall("CSchemaSystemTypeScope::Type_DeclaredEnum", "no type scope resolved");
		context.SkipCall("CSchemaSystemTypeScope::Type_FixedArray", "no type scope resolved");
		context.SkipCall("CSchemaSystemTypeScope::Type_Bitfield", "no type scope resolved");
		context.SkipCall("CSchemaSystemTypeScope::FindType_Atomic_T", "no type scope resolved");
		context.SkipCall("CSchemaSystemTypeScope::FindType_Atomic_CollectionOfT", "no type scope resolved");
		context.SkipCall("CSchemaSystemTypeScope::FindType_Atomic_TT", "no type scope resolved");
		context.SkipCall("CSchemaSystemTypeScope::FindType_Atomic_I", "no type scope resolved");
		context.SkipCall("CSchemaSystemTypeScope::ResolveClassInfoThreadsafe", "no type scope resolved");
		context.SkipCall("CSchemaSystemTypeScope::ResolveEnumInfoThreadsafe", "no type scope resolved");
		context.SkipCall("CSchemaSystemTypeScope::ResolveAtomicInfoThreadsafe", "no type scope resolved");
		return;
	}

	CS2ST_CALL(context, "CSchemaSystemTypeScope::Type_Ptr (existing key)", {
		auto& map = probe_scope_->m_Pointers.m_Map;
		if (!HasFirstEntry(map))
		{
			context.Detail("-> m_Pointers is empty; no key to look up");
			return;
		}
		CSchemaType_Ptr* entry = map.Element(0);
		if (entry == nullptr || entry->m_pObjectType == nullptr)
		{
			context.Detail("-> the first entry has no object type");
			return;
		}
		ReportInternHit(context, probe_scope_->Type_Ptr(entry->m_pObjectType).Get(), entry);
	});

	CS2ST_CALL(context, "CSchemaSystemTypeScope::Type_Atomic (existing key)", {
		auto& map = probe_scope_->m_Atomics.m_Map;
		if (!HasFirstEntry(map))
		{
			context.Detail("-> m_Atomics is empty; no key to look up");
			return;
		}
		CSchemaType_Atomic* entry = map.Element(0);
		if (entry == nullptr || entry->m_pAtomicInfo == nullptr)
		{
			context.Detail("-> the first entry has no atomic info to name it by");
			return;
		}
		ReportInternHit(context,
			probe_scope_->Type_Atomic(entry->m_pAtomicInfo->m_pszName,
				entry->m_nSize, entry->m_nAlignment).Get(), entry);
	});

	CS2ST_CALL(context, "CSchemaSystemTypeScope::Type_Atomic_T (existing key)", {
		auto& map = probe_scope_->m_AtomicsT.m_Map;
		if (!HasFirstEntry(map))
		{
			context.Detail("-> m_AtomicsT is empty; no key to look up");
			return;
		}
		CSchemaType_Atomic_T* entry = map.Element(0);
		if (entry == nullptr || entry->m_pAtomicInfo == nullptr)
		{
			context.Detail("-> the first entry has no atomic info to name it by");
			return;
		}
		ReportInternHit(context,
			probe_scope_->Type_Atomic_T(entry->m_pAtomicInfo->m_pszName,
				entry->m_nSize, entry->m_nAlignment, entry->m_pTemplateType).Get(), entry);
	});

	CS2ST_CALL(context, "CSchemaSystemTypeScope::FindType_Atomic_T (key from m_AtomicsT)", {
		auto& map = probe_scope_->m_AtomicsT.m_Map;
		if (!HasFirstEntry(map))
		{
			context.Detail("-> m_AtomicsT is empty; no key to look up");
			return;
		}
		CSchemaType_Atomic_T* entry = map.Element(0);
		if (entry == nullptr)
		{
			context.Detail("-> the first entry is null");
			return;
		}
		ReportInternHit(context,
			probe_scope_->FindType_Atomic_T(entry->m_nAtomicID, entry->m_pTemplateType).Get(),
			entry);
	});

	CS2ST_CALL(context, "CSchemaSystemTypeScope::Type_Atomic_CollectionOfT (existing key)", {
		auto& map = probe_scope_->m_AtomicsCollectionOfT.m_Map;
		if (!HasFirstEntry(map))
		{
			context.Detail("-> m_AtomicsCollectionOfT is empty; no key to look up");
			return;
		}
		CSchemaType_Atomic_CollectionOfT* entry = map.Element(0);
		if (entry == nullptr || entry->m_pAtomicInfo == nullptr)
		{
			context.Detail("-> the first entry has no atomic info to name it by");
			return;
		}
		ReportInternHit(context,
			probe_scope_->Type_Atomic_CollectionOfT(entry->m_pAtomicInfo->m_pszName,
				entry->m_nSize, entry->m_nAlignment, entry->m_nElementSize,
				entry->m_pTemplateType, entry->m_nFixedBufferCount,
				entry->m_pfnManipulator).Get(), entry);
	});

	CS2ST_CALL(context, "CSchemaSystemTypeScope::FindType_Atomic_CollectionOfT (key from m_AtomicsCollectionOfT)", {
		auto& map = probe_scope_->m_AtomicsCollectionOfT.m_Map;
		if (!HasFirstEntry(map))
		{
			context.Detail("-> m_AtomicsCollectionOfT is empty; no key to look up");
			return;
		}
		CSchemaType_Atomic_CollectionOfT* entry = map.Element(0);
		if (entry == nullptr)
		{
			context.Detail("-> the first entry is null");
			return;
		}
		ReportInternHit(context,
			probe_scope_->FindType_Atomic_CollectionOfT(entry->m_nAtomicID,
				entry->m_pTemplateType, entry->m_nFixedBufferCount,
				entry->m_pfnManipulator).Get(), entry);
	});

	// The collection helpers forward to m_pfnManipulator; only read-only ones run, against a
	// zeroed CUtlVector-shaped buffer (size 0), so no entity is touched.
	CS2ST_CALL(context, "CSchemaType_Atomic_CollectionOfT::GetCount (empty buffer)", {
		auto& map = probe_scope_->m_AtomicsCollectionOfT.m_Map;
		if (!HasFirstEntry(map))
		{
			context.Detail("-> m_AtomicsCollectionOfT is empty; no manipulator to call");
			return;
		}
		CSchemaType_Atomic_CollectionOfT* entry = map.Element(0);
		if (entry == nullptr || entry->m_pfnManipulator == nullptr)
		{
			context.Detail("-> the first entry has no manipulator");
			return;
		}
		alignas(16) unsigned char empty_vector[sizeof(CUtlVector<int>)] = {};
		const int count = entry->GetCount(empty_vector);
		context.Detail("-> GetCount on an empty buffer = %d", count);
		if (count != 0)
		{
			context.Suspect("GetCount returned %d for a zeroed buffer; the manipulator "
			                "may expect a different collection layout", count);
		}
	});
	context.SkipCall("CSchemaType_Atomic_CollectionOfT::GetElement",
		"needs a live collection with elements");
	context.SkipCall("CSchemaType_Atomic_CollectionOfT::GetElementForModify",
		"reports the change to the owning entity");
	context.SkipCall("CSchemaType_Atomic_CollectionOfT::SwapElements",
		"mutates the collection and networks the change");
	context.SkipCall("CSchemaType_Atomic_CollectionOfT::InsertBefore",
		"mutates the collection and networks the change");
	context.SkipCall("CSchemaType_Atomic_CollectionOfT::RemoveMultiple",
		"mutates the collection and networks the change");
	context.SkipCall("CSchemaType_Atomic_CollectionOfT::SetCount",
		"mutates the collection and networks the change");

	CS2ST_CALL(context, "CSchemaSystemTypeScope::Type_Atomic_TT (existing key)", {
		auto& map = probe_scope_->m_AtomicsTT.m_Map;
		if (!HasFirstEntry(map))
		{
			context.Detail("-> m_AtomicsTT is empty; no key to look up");
			return;
		}
		CSchemaType_Atomic_TT* entry = map.Element(0);
		if (entry == nullptr || entry->m_pAtomicInfo == nullptr)
		{
			context.Detail("-> the first entry has no atomic info to name it by");
			return;
		}
		ReportInternHit(context,
			probe_scope_->Type_Atomic_TT(entry->m_pAtomicInfo->m_pszName,
				entry->m_nSize, entry->m_nAlignment, entry->m_pTemplateType,
				entry->m_pTemplateType2).Get(), entry);
	});

	CS2ST_CALL(context, "CSchemaSystemTypeScope::FindType_Atomic_TT (key from m_AtomicsTT)", {
		auto& map = probe_scope_->m_AtomicsTT.m_Map;
		if (!HasFirstEntry(map))
		{
			context.Detail("-> m_AtomicsTT is empty; no key to look up");
			return;
		}
		CSchemaType_Atomic_TT* entry = map.Element(0);
		if (entry == nullptr)
		{
			context.Detail("-> the first entry is null");
			return;
		}
		ReportInternHit(context,
			probe_scope_->FindType_Atomic_TT(entry->m_nAtomicID, entry->m_pTemplateType,
				entry->m_pTemplateType2).Get(), entry);
	});

	CS2ST_CALL(context, "CSchemaSystemTypeScope::Type_Atomic_I (existing key)", {
		auto& map = probe_scope_->m_AtomicsI.m_Map;
		if (!HasFirstEntry(map))
		{
			context.Detail("-> m_AtomicsI is empty; no key to look up");
			return;
		}
		CSchemaType_Atomic_I* entry = map.Element(0);
		if (entry == nullptr || entry->m_pAtomicInfo == nullptr)
		{
			context.Detail("-> the first entry has no atomic info to name it by");
			return;
		}
		ReportInternHit(context,
			probe_scope_->Type_Atomic_I(entry->m_pAtomicInfo->m_pszName,
				entry->m_nSize, entry->m_nAlignment, entry->m_nInteger).Get(), entry);
	});

	CS2ST_CALL(context, "CSchemaSystemTypeScope::FindType_Atomic_I (key from m_AtomicsI)", {
		auto& map = probe_scope_->m_AtomicsI.m_Map;
		if (!HasFirstEntry(map))
		{
			context.Detail("-> m_AtomicsI is empty; no key to look up");
			return;
		}
		CSchemaType_Atomic_I* entry = map.Element(0);
		if (entry == nullptr)
		{
			context.Detail("-> the first entry is null");
			return;
		}
		ReportInternHit(context,
			probe_scope_->FindType_Atomic_I(entry->m_nAtomicID, entry->m_nInteger).Get(),
			entry);
	});

	CS2ST_CALL(context, "CSchemaSystemTypeScope::Type_DeclaredClass (existing key)", {
		auto& map = probe_scope_->m_DeclaredClasses.m_Map;
		if (!HasFirstEntry(map))
		{
			context.Detail("-> m_DeclaredClasses is empty; no key to look up");
			return;
		}
		CSchemaType_DeclaredClass* entry = map.Element(0);
		if (entry == nullptr || entry->m_pClassInfo == nullptr
			|| entry->m_pClassInfo->m_pName == nullptr)
		{
			context.Detail("-> the first entry has no class name");
			return;
		}
		ReportInternHit(context,
			probe_scope_->Type_DeclaredClass(entry->m_pClassInfo->m_pName).Get(), entry);
	});

	CS2ST_CALL(context, "CSchemaSystemTypeScope::Type_DeclaredEnum (existing key)", {
		auto& map = probe_scope_->m_DeclaredEnums.m_Map;
		if (!HasFirstEntry(map))
		{
			context.Detail("-> m_DeclaredEnums is empty; no key to look up");
			return;
		}
		CSchemaType_DeclaredEnum* entry = map.Element(0);
		if (entry == nullptr || entry->m_pEnumInfo == nullptr
			|| entry->m_pEnumInfo->m_pName == nullptr)
		{
			context.Detail("-> the first entry has no enum name");
			return;
		}
		ReportInternHit(context,
			probe_scope_->Type_DeclaredEnum(entry->m_pEnumInfo->m_pName).Get(), entry);
	});

	CS2ST_CALL(context, "CSchemaSystemTypeScope::Type_FixedArray (existing key)", {
		auto& map = probe_scope_->m_FixedArrays.m_Map;
		if (!HasFirstEntry(map))
		{
			context.Detail("-> m_FixedArrays is empty; no key to look up");
			return;
		}
		CSchemaType_FixedArray* entry = map.Element(0);
		if (entry == nullptr || entry->m_pElementType == nullptr)
		{
			context.Detail("-> the first entry has no element type");
			return;
		}
		ReportInternHit(context,
			probe_scope_->Type_FixedArray(entry->m_pElementType, entry->m_nElementCount,
				entry->m_nElementSize, entry->m_nElementAlignment).Get(), entry);
	});

	CS2ST_CALL(context, "CSchemaSystemTypeScope::Type_Bitfield (existing key)", {
		auto& map = probe_scope_->m_Bitfields.m_Map;
		if (!HasFirstEntry(map))
		{
			context.Detail("-> m_Bitfields is empty; no key to look up");
			return;
		}
		CSchemaType_Bitfield* entry = map.Element(0);
		if (entry == nullptr)
		{
			context.Detail("-> the first entry is null");
			return;
		}
		ReportInternHit(context,
			probe_scope_->Type_Bitfield(entry->m_nBitfieldCount).Get(), entry);
	});

	// Resolve*Threadsafe keep the out pointer's address on a miss for a later fill-in; static
	// storage keeps that harmless. Measured: even for a registered name all three leave it
	// untouched; a write would be judged.
	static const CSchemaClassInfo* resolved_class = nullptr;
	static const CSchemaEnumInfo* resolved_enum = nullptr;
	static const SchemaAtomicTypeInfo_t* resolved_atomic = nullptr;
	const void* const unwritten = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(1));

	if (probe_class_ != nullptr && probe_class_name_ != nullptr)
	{
		CS2ST_CALL(context, "CSchemaSystemTypeScope::ResolveClassInfoThreadsafe", {
			resolved_class = static_cast<const CSchemaClassInfo*>(unwritten);
			probe_scope_->ResolveClassInfoThreadsafe(&resolved_class, probe_class_name_);
			context.Detail("-> %p for \"%.60s\" (we hold %p)",
				static_cast<const void*>(resolved_class), probe_class_name_,
				static_cast<void*>(probe_class_));
			if (static_cast<const void*>(resolved_class) == unwritten)
			{
				context.Detail("(left untouched: the fill-in is deferred, not immediate)");
			}
			else if (resolved_class != probe_class_)
			{
				context.Fail("the resolved class is not the binding looked up by name");
			}
		});
	}
	else
	{
		context.SkipCall("CSchemaSystemTypeScope::ResolveClassInfoThreadsafe",
			"no probe class resolved");
	}

	if (probe_enum_ != nullptr && probe_enum_name_ != nullptr)
	{
		CS2ST_CALL(context, "CSchemaSystemTypeScope::ResolveEnumInfoThreadsafe", {
			resolved_enum = static_cast<const CSchemaEnumInfo*>(unwritten);
			probe_scope_->ResolveEnumInfoThreadsafe(&resolved_enum, probe_enum_name_);
			context.Detail("-> %p for \"%.60s\" (we hold %p)",
				static_cast<const void*>(resolved_enum), probe_enum_name_,
				static_cast<void*>(probe_enum_));
			if (static_cast<const void*>(resolved_enum) == unwritten)
			{
				context.Detail("(left untouched: the fill-in is deferred, not immediate)");
			}
			else if (resolved_enum != probe_enum_)
			{
				context.Fail("the resolved enum is not the binding looked up by name");
			}
		});
	}
	else
	{
		context.SkipCall("CSchemaSystemTypeScope::ResolveEnumInfoThreadsafe",
			"no enum binding resolved");
	}

	CSchemaType_Atomic* probe_atomic = static_cast<CSchemaType_Atomic*>(probe_atomic_type_);
	if (probe_atomic != nullptr && probe_atomic->m_pAtomicInfo != nullptr
		&& probe_atomic->m_pAtomicInfo->m_pszName != nullptr)
	{
		CS2ST_CALL(context, "CSchemaSystemTypeScope::ResolveAtomicInfoThreadsafe", {
			resolved_atomic = static_cast<const SchemaAtomicTypeInfo_t*>(unwritten);
			probe_scope_->ResolveAtomicInfoThreadsafe(&resolved_atomic,
				probe_atomic->m_pAtomicInfo->m_pszName, probe_atomic->m_nAtomicID);
			context.Detail("-> %p (the atomic's own info is %p)",
				static_cast<const void*>(resolved_atomic),
				static_cast<const void*>(probe_atomic->m_pAtomicInfo));
			if (static_cast<const void*>(resolved_atomic) == unwritten)
			{
				context.Detail("(left untouched: the fill-in is deferred, not immediate)");
			}
			else if (resolved_atomic != probe_atomic->m_pAtomicInfo)
			{
				context.Suspect("the resolved atomic info is not the one the type carries");
			}
		});
	}
	else
	{
		context.SkipCall("CSchemaSystemTypeScope::ResolveAtomicInfoThreadsafe",
			"no atomic type with an info pointer among the probe class's fields");
	}
}

// CUtlVector allocates through g_pMemAlloc, the one shared tier0 allocator in plugin and
// engine, so the engine growing a vector we destroy is not a cross-allocator free
// (unrelated to memoverride.cpp).

void SchemaSystemSuite::ExerciseClassGraph(TestContext& context)
{
	context.Note("[ISchemaSystem] class graph queries");

	if (probe_class_ == nullptr)
	{
		context.SkipCall("ISchemaSystem::FindDescendentsOfClass", "no probe class resolved");
		context.SkipCall("ISchemaSystem::FindClassesByMeta", "no probe class resolved");
		return;
	}

	CS2ST_CALL(context, "ISchemaSystem::FindDescendentsOfClass", {
		// The second parameter is SchemaSubclassTraversalDepth_t; the trailing bool is unnamed,
		// passed false. The other depths are compared in the next row.
		CUtlVector<const CSchemaClassInfo*> descendents;
		UtlVectorGuard<decltype(descendents)> descendents_guard(descendents);
		schema_->FindDescendentsOfClass(probe_class_,
			TRAVERSE_SHALLOW_NO_ABSTRACT, &descendents, false);

		const int count = descendents.Count();
		context.Detail("-> %d descendent(s) of %s", count, probe_class_name_);
		if (count < 0 || count > kMaxPlausibleCount)
		{
			context.Fail("%d is not a count", count);
			return;
		}

		const int shown = (count < kMaxEntriesPrinted) ? count : kMaxEntriesPrinted;
		for (int i = 0; i < shown; ++i)
		{
			const CSchemaClassInfo* info = descendents[i];
			context.Note("    [%d] %.70s (%d bytes)", i,
				info != nullptr ? SafeName(info->m_pName) : "(null)",
				info != nullptr ? info->m_nSizeOf : -1);
		}
		if (count > shown)
		{
			context.Note("    ... and %d more", count - shown);
		}
	});

	CS2ST_CALL(context, "ISchemaSystem::FindDescendentsOfClass (all four traversal depths)", {
		// A deep walk reaches at least what the shallow one does, and counting
		// abstract classes never loses any.
		// No braced initializers in here: their commas would split the macro arguments.
		SchemaSubclassTraversalDepth_t kDepths[4];
		kDepths[0] = TRAVERSE_SHALLOW_NO_ABSTRACT;
		kDepths[1] = TRAVERSE_SHALLOW_WITH_ABSTRACT;
		kDepths[2] = TRAVERSE_DEEP_NO_ABSTRACT;
		kDepths[3] = TRAVERSE_DEEP_WITH_ABSTRACT;
		int counts[4];
		for (int& c : counts)
		{
			c = -1;
		}
		for (int d = 0; d < 4; ++d)
		{
			CUtlVector<const CSchemaClassInfo*> descendents;
			UtlVectorGuard<decltype(descendents)> descendents_guard(descendents);
			schema_->FindDescendentsOfClass(probe_class_, kDepths[d], &descendents, false);
			counts[d] = descendents.Count();
		}
		context.Detail("-> shallow=%d shallow+abstract=%d deep=%d deep+abstract=%d",
			counts[0], counts[1], counts[2], counts[3]);
		for (int d = 0; d < 4; ++d)
		{
			if (counts[d] < 0 || counts[d] > kMaxPlausibleCount)
			{
				context.Fail("depth %d returned %d, which is not a count", d, counts[d]);
				return;
			}
		}
		if (counts[1] < counts[0] || counts[3] < counts[2]
			|| counts[2] < counts[0] || counts[3] < counts[1])
		{
			context.Suspect("traversal depth / abstract counts are not monotonic");
		}
	});

	for (const char* tag : kProbeMetaTags)
	{
		const std::string target =
			std::string("ISchemaSystem::FindClassesByMeta(\"") + tag + "\")";
		CS2ST_CALL(context, target, {
			CUtlVector<const CSchemaClassInfo*> classes;
			UtlVectorGuard<decltype(classes)> classes_guard(classes);
			schema_->FindClassesByMeta(tag, SCHEMA_ITER_SINGLE_PARENT, &classes);

			const int count = classes.Count();
			context.Detail("-> %d class(es) tagged \"%s\"", count, tag);
			if (count < 0 || count > kMaxPlausibleCount)
			{
				context.Fail("%d is not a count", count);
				return;
			}

			// The tag strings are a guess; an empty result is recorded, not failed.
			const int shown = (count < kMaxEntriesPrinted) ? count : kMaxEntriesPrinted;
			for (int i = 0; i < shown; ++i)
			{
				const CSchemaClassInfo* info = classes[i];
				context.Note("    [%d] %.70s", i,
					info != nullptr ? SafeName(info->m_pName) : "(null)");
			}
			if (count > shown)
			{
				context.Note("    ... and %d more", count - shown);
			}
		});
	}
}

// Same destructor caveat as ISchemaSystem: the SDK declares `virtual ~CSchemaType() = 0`
// last and IsValid() is slot 0; if Valve declares the destructor first, this is where
// the process ends.

void SchemaSystemSuite::ProbeSchemaType(TestContext& context, const char* label,
                                        CSchemaType* type)
{
	if (type == nullptr)
	{
		context.SkipCall(std::string("CSchemaType (") + label + ")",
			"no instance of this category among the probe class's fields");
		return;
	}

	const std::string prefix = std::string("CSchemaType[") + label + "]::";

	CS2ST_CALL(context, prefix + "<fields>", {
		context.Detail("\"%.70s\" scope=%p category=%s atomic=%s",
			SafeName(type->m_sTypeName.Get()),
			static_cast<void*>(type->m_pTypeScope),
			TypeCategoryName(type->m_eTypeCategory),
			AtomicCategoryName(type->m_eAtomicCategory));

		if (type->m_sTypeName.Get() == nullptr || type->m_sTypeName.Get()[0] == '\0')
		{
			context.Fail("an interned type always has a name");
		}
		if (static_cast<int>(type->m_eTypeCategory) > static_cast<int>(SCHEMA_TYPE_INVALID))
		{
			context.Fail("category %d is outside the enum",
				static_cast<int>(type->m_eTypeCategory));
		}
		if (static_cast<int>(type->m_eAtomicCategory) > static_cast<int>(SCHEMA_ATOMIC_INVALID))
		{
			context.Fail("atomic category %d is outside the enum",
				static_cast<int>(type->m_eAtomicCategory));
		}
	});

	CS2ST_CALL(context, prefix + "IsValid", {
		const bool valid = type->IsValid();
		context.Detail("-> %s", valid ? "true" : "false");
		if (!valid)
		{
			context.Fail("a type the scope handed out describes itself as invalid");
		}
	});

	CS2ST_CALL(context, prefix + "ToString", {
		CBufferStringN<256> text(false);
		const char* returned = type->ToString(text, false);
		context.Detail("-> \"%.150s\" (returned %p, buffer %d/%d bytes)",
			text.Get(), static_cast<const void*>(returned),
			text.Length(), text.AllocatedNum());
		if (text.Length() == 0)
		{
			context.Fail("a type renders to some text");
		}
		if (text.Length() > text.AllocatedNum())
		{
			context.Fail("length exceeds the allocation; CBufferString's layout does not hold");
		}
	});

	CS2ST_CALL(context, prefix + "GetSizeAndAlignment", {
		// Seeded so "not written" is distinguishable from zero. uint8, not std::uint8_t:
		// GetSizeAndAlignment takes a uint8& and needs the exact type.
		int size = -31337;
		uint8 alignment = 0xAB;
		const bool ok = type->GetSizeAndAlignment(size, alignment);
		context.Detail("-> %s, size=%d alignment=%u",
			ok ? "true" : "false", size, static_cast<unsigned>(alignment));

		if (!ok)
		{
			// Legitimate for some categories (bitfield, unresolved type): recorded.
			context.Detail("-> false (this category has no standalone size)");
			return;
		}
		if (size == -31337 || alignment == 0xAB)
		{
			context.Fail("returned true without writing both out parameters");
		}
		if (size <= 0)
		{
			context.Fail("a sized type occupies at least one byte");
		}
		if (!IsPlausibleAlignment(alignment))
		{
			context.Fail("%u is not a power-of-two alignment", static_cast<unsigned>(alignment));
		}
	});

	// m_sTypeName is a rendered name, not a lookup key. Simple categories carry the key
	// verbatim and match; composed ones do not (a pointer renders "CBodyComponent*", an
	// atomic "CUtlVector< thinkfunc_t >", while IsTypeByName is keyed on the underlying
	// name; both answered false to their rendered name). Composed categories get a second
	// probe with the name the rule predicts.
	CS2ST_CALL(context, prefix + "IsTypeByName(its own name)", {
		const char* own_name = type->m_sTypeName.Get();
		if (own_name == nullptr)
		{
			context.Detail("-> no name to test with");
			return;
		}

		const bool matches = type->IsTypeByName(own_name);

		// The name the composed renderings are built from; null for other categories, which
		// selects the strict check.
		const char* inner_name = nullptr;
		const char* inner_what = nullptr;

		// Cast on m_eTypeCategory alone, not ReinterpretAs<T>(): that also compares
		// m_eAtomicCategory, and CSchemaType_Atomic is registered as SCHEMA_ATOMIC_PLAIN, so a
		// CUtlVector (COLLECTION_OF_T) would give null. Every SCHEMA_TYPE_ATOMIC object is one of
		// the five CSchemaType_Atomic* classes (single inheritance from CSchemaType_Atomic), and
		// SCHEMA_TYPE_POINTER is CSchemaType_Ptr only.
		if (type->m_eTypeCategory == SCHEMA_TYPE_POINTER)
		{
			const CSchemaType_Ptr* pointer = static_cast<const CSchemaType_Ptr*>(type);
			if (pointer->m_pObjectType != nullptr)
			{
				inner_name = pointer->m_pObjectType->m_sTypeName.Get();
				inner_what = "pointee";
			}
		}
		else if (type->m_eTypeCategory == SCHEMA_TYPE_ATOMIC)
		{
			const CSchemaType_Atomic* atomic = static_cast<const CSchemaType_Atomic*>(type);
			if (atomic->m_pAtomicInfo != nullptr)
			{
				inner_name = atomic->m_pAtomicInfo->m_pszName;
				inner_what = "atomic";
			}
		}

		if (inner_name == nullptr)
		{
			context.Detail("\"%.70s\" -> %s", own_name, matches ? "true" : "false");
			if (!matches)
			{
				context.Fail("a type whose name is not composed does not recognise it");
			}
			return;
		}

		const bool inner_matches = type->IsTypeByName(inner_name);
		context.Detail("rendered \"%.50s\" -> %s | %s \"%.40s\" -> %s",
			own_name, matches ? "true" : "false",
			inner_what, inner_name, inner_matches ? "true" : "false");

		if (!matches && !inner_matches)
		{
			// Neither name matched: Suspect, since the key IsTypeByName uses is not in the SDK; the
			// negative probe below still shows the matcher works. A pointer wraps its pointee and
			// carries no name key, so false is its settled behaviour (printed, not flagged).
			if (type->m_eTypeCategory == SCHEMA_TYPE_POINTER)
			{
				context.Detail("a pointer type does not match by name; the negative "
				               "probe below still checks the matcher");
			}
			else
			{
				context.Suspect("recognises neither its rendered name nor its %s name",
					inner_what);
			}
		}
	});

	CS2ST_CALL(context, prefix + "IsTypeByName(a name it cannot have)", {
		// Negative case: catches a matcher that says yes to everything.
		const bool matches = type->IsTypeByName("Cs2SdkTestNoSuchTypeName999");
		context.Detail("-> %s", matches ? "true" : "false");
		if (matches)
		{
			context.Fail("the type matched a name that does not exist");
		}
	});

	CS2ST_CALL(context, prefix + "IsA(itself)", {
		// The SDK says IsA is true for the object itself.
		const bool self = type->IsA(type);
		context.Detail("-> %s", self ? "true" : "false");
		if (!self)
		{
			context.Fail("a type is not itself");
		}
	});

	CS2ST_CALL(context, prefix + "IsTypeByType(itself)", {
		const bool same = type->IsTypeByType(type);
		context.Detail("-> %s", same ? "true" : "false");
		if (!same)
		{
			context.Fail("a type's traits do not match its own");
		}
	});

	CS2ST_CALL(context, prefix + "CanReinterpretAs(itself)", {
		// Recorded: the SDK does not say whether the reflexive case is guaranteed.
		context.Detail("-> %s", type->CanReinterpretAs(type) ? "true" : "false");
	});

	CS2ST_CALL(context, prefix + "IsBuiltinType", {
		// A builtin's own m_eBuiltinType is the right answer; for any other category every input
		// is false, INT32 included.
		if (type->m_eTypeCategory == SCHEMA_TYPE_BUILTIN)
		{
			CSchemaType_Builtin* builtin = static_cast<CSchemaType_Builtin*>(type);
			const bool matches = type->IsBuiltinType(builtin->m_eBuiltinType);
			context.Detail("(%d) -> %s", static_cast<int>(builtin->m_eBuiltinType),
				matches ? "true" : "false");
			if (!matches)
			{
				context.Fail("a builtin does not recognise its own builtin type");
			}
		}
		else
		{
			const bool matches = type->IsBuiltinType(SCHEMA_BUILTIN_TYPE_INT32);
			context.Detail("(INT32) -> %s on a %s type", matches ? "true" : "false",
				TypeCategoryName(type->m_eTypeCategory));
			if (matches)
			{
				context.Fail("a %s type claims to be a builtin int32",
					TypeCategoryName(type->m_eTypeCategory));
			}
		}
	});

	CS2ST_CALL(context, prefix + "IsDeclaredClass", {
		if (type->m_eTypeCategory == SCHEMA_TYPE_DECLARED_CLASS)
		{
			CSchemaType_DeclaredClass* declared =
				static_cast<CSchemaType_DeclaredClass*>(type);
			const char* name = (declared->m_pClassInfo != nullptr)
				? declared->m_pClassInfo->m_pName : nullptr;
			if (name == nullptr)
			{
				context.Detail("-> no class name to test with");
				return;
			}
			const bool matches = type->IsDeclaredClass(name);
			context.Detail("(\"%.60s\") -> %s", name, matches ? "true" : "false");
			if (!matches)
			{
				context.Fail("a declared-class type does not recognise its own class");
			}
		}
		else
		{
			const bool matches = type->IsDeclaredClass("CBaseEntity");
			context.Detail("(\"CBaseEntity\") -> %s on a %s type",
				matches ? "true" : "false", TypeCategoryName(type->m_eTypeCategory));
			if (matches)
			{
				context.Fail("a %s type claims to be the class CBaseEntity",
					TypeCategoryName(type->m_eTypeCategory));
			}
		}
	});

	CS2ST_CALL(context, prefix + "IsDeclaredEnum", {
		if (type->m_eTypeCategory == SCHEMA_TYPE_DECLARED_ENUM)
		{
			CSchemaType_DeclaredEnum* declared =
				static_cast<CSchemaType_DeclaredEnum*>(type);
			const char* name = (declared->m_pEnumInfo != nullptr)
				? declared->m_pEnumInfo->m_pName : nullptr;
			if (name == nullptr)
			{
				context.Detail("-> no enum name to test with");
				return;
			}
			const bool matches = type->IsDeclaredEnum(name);
			context.Detail("(\"%.60s\") -> %s", name, matches ? "true" : "false");
			if (!matches)
			{
				context.Fail("a declared-enum type does not recognise its own enum");
			}
		}
		else
		{
			const bool matches = type->IsDeclaredEnum("MoveType_t");
			context.Detail("(\"MoveType_t\") -> %s on a %s type",
				matches ? "true" : "false", TypeCategoryName(type->m_eTypeCategory));
			if (matches)
			{
				context.Fail("a %s type claims to be the enum MoveType_t",
					TypeCategoryName(type->m_eTypeCategory));
			}
		}
	});

	CS2ST_CALL(context, prefix + "IsAtomicType", {
		if (type->m_eTypeCategory == SCHEMA_TYPE_ATOMIC)
		{
			CSchemaType_Atomic* atomic = static_cast<CSchemaType_Atomic*>(type);
			const bool matches = type->IsAtomicType(atomic->m_nAtomicID);
			context.Detail("(%d) -> %s", atomic->m_nAtomicID, matches ? "true" : "false");
			if (!matches)
			{
				context.Fail("an atomic type does not recognise its own atomic ID");
			}
		}
		else
		{
			// A negative ID is invalid for any category, so false.
			const bool matches = type->IsAtomicType(-1);
			context.Detail("(-1) -> %s", matches ? "true" : "false");
			if (matches)
			{
				context.Fail("the type matched atomic ID -1");
			}
		}
	});

	CS2ST_CALL(context, prefix + "GetInnerType", {
		SchemaMetaInfoHandle_t<CSchemaType> inner = type->GetInnerType();
		CSchemaType* value = inner.Get();
		context.Detail("-> %p%s", static_cast<void*>(value),
			value != nullptr ? "" : " (none, as a scalar type has)");

		// Only a pointer owes an inner type: asserted for it, recorded for the rest.
		if (value == nullptr && type->m_eTypeCategory == SCHEMA_TYPE_POINTER)
		{
			context.Fail("a pointer type has nothing inside it");
		}
		if (value == type)
		{
			context.Fail("a type's inner type is itself; that cannot terminate");
		}
	});

	CS2ST_CALL(context, prefix + "GetInnermostType", {
		SchemaMetaInfoHandle_t<CSchemaType> innermost = type->GetInnermostType();
		CSchemaType* value = innermost.Get();
		context.Detail("-> %p \"%.60s\"", static_cast<void*>(value),
			value != nullptr ? SafeName(value->m_sTypeName.Get()) : "");
		if (value == nullptr && type->m_eTypeCategory == SCHEMA_TYPE_POINTER)
		{
			context.Fail("a pointer type has nothing at the bottom of it");
		}
	});

	CS2ST_CALL(context, prefix + "InternalMatchInnerAs(its own categories)", {
		// No SDK contract for the reflexive case: recorded.
		CSchemaType* matched = type->InternalMatchInnerAs(
			type->m_eTypeCategory, type->m_eAtomicCategory);
		context.Detail("-> %p%s", static_cast<void*>(matched),
			matched == type ? " (itself)" : "");
	});

	CS2ST_CALL(context, prefix + "DependsOnlyOnUnresolvedOrGlobalTypes", {
		// No single correct answer: recorded, asked against the scope the type says it belongs to.
		context.Detail("-> %s",
			type->DependsOnlyOnUnresolvedOrGlobalTypes(type->m_pTypeScope)
				? "true" : "false");
	});

	context.SkipCall(prefix + "SpewDescription",
		"writes the type's full description to a logging channel; console spew "
		"with nothing this suite can read back");

	ProbeSchemaTypeDowncasts(context, label, type);
}

// Per row: IsA<T>() is true only for the T matching the object's (m_eTypeCategory,
// m_eAtomicCategory) pair; ReinterpretAs<T>() returns the object when IsA is true and null
// otherwise.

void SchemaSystemSuite::ProbeSchemaTypeDowncasts(TestContext& context, const char* label,
                                                 CSchemaType* type)
{
	if (type == nullptr)
	{
		return;
	}

	const std::string target =
		std::string("CSchemaType[") + label + "]::IsA<T> / ReinterpretAs<T>";

	CS2ST_CALL(context, target, {
		DowncastTally tally;

		// One row per SCHEMATYPE_ENTRY registration in schematypes.h, with the category pair that
		// macro registered.
		CheckDowncast<CSchemaType_Builtin>(context, type, "CSchemaType_Builtin",
			SCHEMA_TYPE_BUILTIN, SCHEMA_ATOMIC_INVALID, tally);
		CheckDowncast<CSchemaType_Ptr>(context, type, "CSchemaType_Ptr",
			SCHEMA_TYPE_POINTER, SCHEMA_ATOMIC_INVALID, tally);
		CheckDowncast<CSchemaType_Atomic>(context, type, "CSchemaType_Atomic",
			SCHEMA_TYPE_ATOMIC, SCHEMA_ATOMIC_PLAIN, tally);
		CheckDowncast<CSchemaType_Atomic_T>(context, type, "CSchemaType_Atomic_T",
			SCHEMA_TYPE_ATOMIC, SCHEMA_ATOMIC_T, tally);
		CheckDowncast<CSchemaType_Atomic_CollectionOfT>(context, type,
			"CSchemaType_Atomic_CollectionOfT",
			SCHEMA_TYPE_ATOMIC, SCHEMA_ATOMIC_COLLECTION_OF_T, tally);
		CheckDowncast<CSchemaType_Atomic_TT>(context, type, "CSchemaType_Atomic_TT",
			SCHEMA_TYPE_ATOMIC, SCHEMA_ATOMIC_TT, tally);
		CheckDowncast<CSchemaType_Atomic_I>(context, type, "CSchemaType_Atomic_I",
			SCHEMA_TYPE_ATOMIC, SCHEMA_ATOMIC_I, tally);
		CheckDowncast<CSchemaType_DeclaredClass>(context, type, "CSchemaType_DeclaredClass",
			SCHEMA_TYPE_DECLARED_CLASS, SCHEMA_ATOMIC_INVALID, tally);
		CheckDowncast<CSchemaType_DeclaredEnum>(context, type, "CSchemaType_DeclaredEnum",
			SCHEMA_TYPE_DECLARED_ENUM, SCHEMA_ATOMIC_INVALID, tally);
		CheckDowncast<CSchemaType_FixedArray>(context, type, "CSchemaType_FixedArray",
			SCHEMA_TYPE_FIXED_ARRAY, SCHEMA_ATOMIC_INVALID, tally);
		CheckDowncast<CSchemaType_Bitfield>(context, type, "CSchemaType_Bitfield",
			SCHEMA_TYPE_BITFIELD, SCHEMA_ATOMIC_INVALID, tally);

		context.Detail("%s/%s -> matched %s (%d of 11), %d disagreement(s)",
			TypeCategoryName(type->m_eTypeCategory),
			AtomicCategoryName(type->m_eAtomicCategory),
			tally.matched_name, tally.matched, tally.disagreements);

		// The table maps each category pair to one concrete type, so a well-formed type matches one
		// row; zero means the pair is not in the table (a newly added category).
		if (tally.matched == 0)
		{
			context.Suspect("no concrete type claims the %s/%s pair; Valve may "
			                "have added a category the SDK does not map",
				TypeCategoryName(type->m_eTypeCategory),
				AtomicCategoryName(type->m_eAtomicCategory));
		}
		else if (tally.matched > 1)
		{
			context.Fail("%d concrete types claim the same object", tally.matched);
		}
	});
}

void SchemaSystemSuite::ExerciseSchemaTypeVirtuals(TestContext& context)
{
	context.Note("[CSchemaType] virtual table, one instance per category");

	// A builtin first: everything about it is known.
	ProbeSchemaType(context, "builtin", probe_builtin_type_);
	ProbeSchemaType(context, "class", probe_class_type_);
	ProbeSchemaType(context, "enum", probe_enum_type_);
	ProbeSchemaType(context, "atomic", probe_atomic_type_);
	ProbeSchemaType(context, "pointer", probe_pointer_type_);

	// Whatever the first field's type was, if it is not one of the above.
	if (probe_type_ != nullptr && probe_type_ != probe_builtin_type_
		&& probe_type_ != probe_class_type_ && probe_type_ != probe_enum_type_
		&& probe_type_ != probe_atomic_type_ && probe_type_ != probe_pointer_type_)
	{
		ProbeSchemaType(context, "first field", probe_type_);
	}
}

// The biggest layout check: ~20 KB of members with m_ClassBindings and m_EnumBindings at the
// very end; a sane count there means the whole declaration before them is right.

void SchemaSystemSuite::InspectTypeScopeLayout(TestContext& context)
{
	context.Note("[CSchemaSystemTypeScope] struct layout (SDK sizeof: %zu bytes)",
		sizeof(CSchemaSystemTypeScope));

	if (probe_scope_ == nullptr)
	{
		context.SkipCall("CSchemaSystemTypeScope (layout)", "no type scope was resolved");
		return;
	}

	// The same string via a virtual call and via a char array at an SDK-computed offset.
	CS2ST_CALL(context, "CSchemaSystemTypeScope::m_szScopeName vs GetScopeName()", {
		const char* from_call = probe_scope_->GetScopeName();
		const char* from_field = reinterpret_cast<const char*>(
			reinterpret_cast<const unsigned char*>(probe_scope_)
			+ offsetof(CSchemaSystemTypeScope, m_szScopeName));

		context.Detail("call \"%.100s\" vs field@0x%zx \"%.100s\"",
			SafeName(from_call),
			static_cast<std::size_t>(offsetof(CSchemaSystemTypeScope, m_szScopeName)),
			from_field);

		if (from_call == nullptr)
		{
			context.Fail("GetScopeName returned null; nothing to compare against");
		}
		else if (std::strncmp(from_call, from_field,
			sizeof(CSchemaSystemTypeScope::m_szScopeName) - 1) != 0)
		{
			context.Fail("the name at the SDK's offset is not the name the scope reports");
		}
	});

	context.Note("  ISchemaSystemTypeScope declares no data members; nothing to "
	             "inspect above CSchemaSystemTypeScope");

	StructInspector inspect(context, "CSchemaSystemTypeScope",
		probe_scope_, sizeof(CSchemaSystemTypeScope));

	// m_szScopeName is a char[256] covered by the oracle above; only its first bytes are echoed.
	inspect.Raw    ("m_szScopeName[0..15]", offsetof(CSchemaSystemTypeScope, m_szScopeName), 16);
	inspect.Pointer("m_pGlobalTypeScope",   offsetof(CSchemaSystemTypeScope, m_pGlobalTypeScope));
	inspect.Bool   ("m_bBuiltinTypesInitialized",
	                                        offsetof(CSchemaSystemTypeScope, m_bBuiltinTypesInitialized));

	// One builtin array element suffices: it is polymorphic, so its first 8 bytes are a vtable
	// pointer. The elements are verified in ExerciseBuiltinTypes.
	inspect.Pointer("m_BuiltinTypes[0].vptr",
	                                        offsetof(CSchemaSystemTypeScope, m_BuiltinTypes));

	// The eleven interned-type maps (CSchemaPtrMap): leading bytes only; counts are read in
	// InspectInternedTypeMaps.
	inspect.Raw    ("m_Pointers",           offsetof(CSchemaSystemTypeScope, m_Pointers), 16);
	inspect.Raw    ("m_Atomics",            offsetof(CSchemaSystemTypeScope, m_Atomics), 16);
	inspect.Raw    ("m_AtomicsT",           offsetof(CSchemaSystemTypeScope, m_AtomicsT), 16);
	inspect.Raw    ("m_AtomicsCollectionOfT",
	                                        offsetof(CSchemaSystemTypeScope, m_AtomicsCollectionOfT), 16);
	inspect.Raw    ("m_AtomicsTT",          offsetof(CSchemaSystemTypeScope, m_AtomicsTT), 16);
	inspect.Raw    ("m_AtomicsI",           offsetof(CSchemaSystemTypeScope, m_AtomicsI), 16);
	inspect.Raw    ("m_DeclaredClasses",    offsetof(CSchemaSystemTypeScope, m_DeclaredClasses), 16);
	inspect.Raw    ("m_DeclaredEnums",      offsetof(CSchemaSystemTypeScope, m_DeclaredEnums), 16);
	inspect.Raw    ("m_AtomicInfos",        offsetof(CSchemaSystemTypeScope, m_AtomicInfos), 16);
	inspect.Raw    ("m_FixedArrays",        offsetof(CSchemaSystemTypeScope, m_FixedArrays), 16);
	inspect.Raw    ("m_Bitfields",          offsetof(CSchemaSystemTypeScope, m_Bitfields), 16);

	inspect.Raw    ("m_ClassBindings",      offsetof(CSchemaSystemTypeScope, m_ClassBindings), 16);
	inspect.Raw    ("m_EnumBindings",       offsetof(CSchemaSystemTypeScope, m_EnumBindings), 16);
	inspect.Summarize();

	CS2ST_CALL(context, "CSchemaSystemTypeScope::m_ClassBindings.Count", {
		// CUtlTSHash::Count() is inline and reads a field near the end of the ~20 KB struct;
		// thousands here is strong evidence the declaration is right, 2^31 means it is not.
		const int count = probe_scope_->m_ClassBindings.Count();
		context.Detail("-> %d class binding(s)", count);
		if (count <= 0)
		{
			context.Fail("a live type scope holds class bindings");
		}
		else if (count > kMaxPlausibleCount)
		{
			context.Fail("%d is not a count; the struct tail is misplaced", count);
		}
	});

	CS2ST_CALL(context, "CSchemaSystemTypeScope::m_EnumBindings.Count", {
		const int count = probe_scope_->m_EnumBindings.Count();
		context.Detail("-> %d enum binding(s)", count);
		if (count < 0 || count > kMaxPlausibleCount)
		{
			context.Fail("%d is not a count; the struct tail is misplaced", count);
		}
	});

	// A count could be coincidence; resolving handles to named bindings makes it a fact.
	CS2ST_CALL(context, "CSchemaSystemTypeScope::m_ClassBindings.GetElements", {
		const int total = probe_scope_->m_ClassBindings.Count();
		if (total <= 0 || total > kMaxPlausibleCount)
		{
			context.Detail("-> skipped, the count above is not usable");
			return;
		}

		const int wanted = (total < kMaxEntriesPrinted) ? total : kMaxEntriesPrinted;
		UtlTSHashHandle_t handles[kMaxEntriesPrinted] = {};
		const int got = probe_scope_->m_ClassBindings.GetElements(0, wanted, handles);
		context.Detail("-> asked for %d of %d, got %d", wanted, total, got);

		if (got <= 0)
		{
			context.Fail("the hash reports %d entries but hands back none", total);
			return;
		}
		if (got > wanted)
		{
			context.Fail("returned %d handles for a %d-element request", got, wanted);
			return;
		}

		for (int i = 0; i < got; ++i)
		{
			CSchemaClassInfo* info = probe_scope_->m_ClassBindings.Element(handles[i]);
			context.Note("    [%d] %p %.70s", i, static_cast<void*>(info),
				info != nullptr ? SafeName(info->m_pName) : "(null)");
			if (info == nullptr)
			{
				context.Fail("entry %d resolves to a null binding", i);
			}
		}
	});
}

// Each map's Count() is read at a distinct offset through the ~11 KB middle of
// CSchemaSystemTypeScope, so plausible counts pin the whole span, not just head and tail.

void SchemaSystemSuite::InspectInternedTypeMaps(TestContext& context)
{
	context.Note("[CSchemaSystemTypeScope] interned type maps (validates the "
	             "middle of the struct, not just its ends)");

	if (probe_scope_ == nullptr)
	{
		context.SkipCall("CSchemaPtrMap::Count", "no type scope was resolved");
		return;
	}

	// One guarded call per map so a fault names the map, and thus the offset.
#define CS2ST_MAP_COUNT(member)                                                       \
	CS2ST_CALL(context, "CSchemaSystemTypeScope::" #member ".m_Map.Count", {           \
		const int count = probe_scope_->member.m_Map.Count();                          \
		context.Detail("@0x%zx -> %d",                                                 \
			static_cast<std::size_t>(offsetof(CSchemaSystemTypeScope, member)), count); \
		if (count < 0 || count > kMaxPlausibleCount)                                   \
		{                                                                              \
			context.Fail("%d is not a count; this offset is not that map", count);      \
		}                                                                              \
	})

	CS2ST_MAP_COUNT(m_Pointers);
	CS2ST_MAP_COUNT(m_Atomics);
	CS2ST_MAP_COUNT(m_AtomicsT);
	CS2ST_MAP_COUNT(m_AtomicsCollectionOfT);
	CS2ST_MAP_COUNT(m_AtomicsTT);
	CS2ST_MAP_COUNT(m_AtomicsI);
	CS2ST_MAP_COUNT(m_DeclaredClasses);
	CS2ST_MAP_COUNT(m_DeclaredEnums);
	CS2ST_MAP_COUNT(m_AtomicInfos);
	CS2ST_MAP_COUNT(m_FixedArrays);
	CS2ST_MAP_COUNT(m_Bitfields);

#undef CS2ST_MAP_COUNT

	// m_DeclaredClasses is keyed by class ID; walking it proves it is a real ordered map and
	// yields class IDs for the FindRawClassBinding(uint) overload.
	CS2ST_CALL(context, "CSchemaSystemTypeScope::m_DeclaredClasses (walk)", {
		const int count = probe_scope_->m_DeclaredClasses.m_Map.Count();
		if (count <= 0 || count > kMaxPlausibleCount)
		{
			context.Detail("-> skipped, the count above is not usable");
			return;
		}

		const int shown = (count < kMaxEntriesPrinted) ? count : kMaxEntriesPrinted;
		int walked = 0;
		for (unsigned short i = 0; walked < shown; ++i)
		{
			if (!probe_scope_->m_DeclaredClasses.m_Map.IsValidIndex(i))
			{
				break;
			}
			const unsigned class_id = probe_scope_->m_DeclaredClasses.m_Map.Key(i);
			CSchemaType_DeclaredClass* type =
				probe_scope_->m_DeclaredClasses.m_Map.Element(i);
			CSchemaClassInfo* info = (type != nullptr) ? type->m_pClassInfo : nullptr;

			context.Note("    id=%u type=%p %.60s", class_id, static_cast<void*>(type),
				info != nullptr ? SafeName(info->m_pName) : "(no class info)");

			// The key is a class ID: the by-ID lookup must resolve to the class the interned type points at.
			if (info != nullptr)
			{
				CSchemaClassInfo* by_id = probe_scope_->FindRawClassBinding(class_id);
				if (by_id != info)
				{
					context.Fail("FindRawClassBinding(%u) gave %p, the map says %p",
						class_id, static_cast<void*>(by_id), static_cast<void*>(info));
				}
			}
			++walked;
		}

		context.Detail("-> %d of %d entr%s walked", walked, count,
			walked == 1 ? "y" : "ies");
		if (walked == 0)
		{
			context.Fail("the map reports %d entries but has no valid index", count);
		}
	});

	CS2ST_CALL(context, "CSchemaSystemTypeScope::m_DeclaredEnums (walk)", {
		const int count = probe_scope_->m_DeclaredEnums.m_Map.Count();
		if (count <= 0 || count > kMaxPlausibleCount)
		{
			context.Detail("-> skipped, the count above is not usable");
			return;
		}

		const int shown = (count < kMaxEntriesPrinted) ? count : kMaxEntriesPrinted;
		int walked = 0;
		for (unsigned short i = 0; walked < shown; ++i)
		{
			if (!probe_scope_->m_DeclaredEnums.m_Map.IsValidIndex(i))
			{
				break;
			}
			const unsigned enum_id = probe_scope_->m_DeclaredEnums.m_Map.Key(i);
			CSchemaType_DeclaredEnum* type = probe_scope_->m_DeclaredEnums.m_Map.Element(i);
			CSchemaEnumInfo* info = (type != nullptr) ? type->m_pEnumInfo : nullptr;

			context.Note("    id=%u type=%p %.60s", enum_id, static_cast<void*>(type),
				info != nullptr ? SafeName(info->m_pName) : "(no enum info)");

			if (info != nullptr)
			{
				CSchemaEnumInfo* by_id = probe_scope_->FindRawEnumBinding(enum_id);
				if (by_id != info)
				{
					context.Fail("FindRawEnumBinding(%u) gave %p, the map says %p",
						enum_id, static_cast<void*>(by_id), static_cast<void*>(info));
				}
			}
			++walked;
		}

		context.Detail("-> %d of %d entr%s walked", walked, count,
			walked == 1 ? "y" : "ies");
	});
}

void SchemaSystemSuite::InspectClassInfoLayout(TestContext& context)
{
	context.Note("[SchemaClassInfoData_t] struct layout");

	if (probe_class_ == nullptr)
	{
		context.SkipCall("SchemaClassInfoData_t (layout)", "no probe class resolved");
		return;
	}

	context.Note("  instance: %s at %p", probe_class_name_, static_cast<void*>(probe_class_));

	// Oracle checks first: values known from outside the struct.
	CS2ST_CALL(context, "SchemaClassInfoData_t::m_pName vs the name looked up", {
		const char* name = probe_class_->m_pName;
		context.Detail("-> \"%.100s\" (asked for \"%s\")", SafeName(name), probe_class_name_);
		if (name == nullptr)
		{
			context.Fail("a registered class binding always carries its name");
		}
		else if (std::strcmp(name, probe_class_name_) != 0)
		{
			context.Fail("this binding is not the class that was asked for");
		}
	});

	CS2ST_CALL(context, "SchemaClassInfoData_t::m_pOuterTypeScope vs the scope searched", {
		context.Detail("-> %p (searched %p, the %s scope)",
			static_cast<void*>(probe_class_->m_pOuterTypeScope),
			static_cast<void*>(probe_scope_), probe_scope_name_);
		if (probe_class_->m_pOuterTypeScope != probe_scope_)
		{
			// Not necessarily wrong: a class promoted to the global scope is findable through a module
			// scope. SUSPECT so a real mismatch stays visible.
			context.Suspect("the binding points at a different scope than the one "
			                "it was found in; global promotion does this legitimately");
		}
	});

	CS2ST_CALL(context, "SchemaClassInfoData_t::m_pPrimaryBinding vs itself", {
		context.Detail("-> %p (this is %p)",
			static_cast<void*>(probe_class_->m_pPrimaryBinding),
			static_cast<void*>(probe_class_));
		if (probe_class_->m_pPrimaryBinding != nullptr
			&& probe_class_->m_pPrimaryBinding != probe_class_)
		{
			context.Suspect("m_pPrimaryBinding points somewhere other than this binding");
		}
	});

	CS2ST_CALL(context, "SchemaClassInfoData_t (size / alignment / counts)", {
		const int size = probe_class_->m_nSizeOf;
		const unsigned alignment = probe_class_->m_nAlignOf;
		context.Detail("size=%d alignment=%u fields=%u bases=%u meta=%u depth=%u/%u",
			size, alignment,
			static_cast<unsigned>(probe_class_->m_nNumFields),
			static_cast<unsigned>(probe_class_->m_nNumBaseClasses),
			static_cast<unsigned>(probe_class_->m_nNumMetadata),
			static_cast<unsigned>(probe_class_->m_nSingleInheritanceDepth),
			static_cast<unsigned>(probe_class_->m_nMultipleInheritanceDepth));

		if (size <= 0)
		{
			context.Fail("a class occupies at least one byte");
		}
		if (!IsPlausibleAlignment(alignment))
		{
			context.Fail("%u is not a power-of-two alignment", alignment);
		}
		// A class cannot be smaller than its own alignment demands.
		if (size > 0 && IsPlausibleAlignment(alignment)
			&& (static_cast<unsigned>(size) % alignment) != 0)
		{
			context.Fail("a %d-byte class cannot have %u-byte alignment", size, alignment);
		}
		// Single inheritance is a chain, multiple inheritance a DAG, so the
		// multiple depth can never be the shallower of the two.
		if (probe_class_->m_nMultipleInheritanceDepth
			< probe_class_->m_nSingleInheritanceDepth)
		{
			context.Fail("multiple-inheritance depth %u is below single-inheritance depth %u",
				static_cast<unsigned>(probe_class_->m_nMultipleInheritanceDepth),
				static_cast<unsigned>(probe_class_->m_nSingleInheritanceDepth));
		}
		// A count and its array must agree about emptiness; catches a field inserted between them.
		if ((probe_class_->m_nNumFields > 0) != (probe_class_->m_pFields != nullptr))
		{
			context.Fail("m_nNumFields is %u but m_pFields is %p",
				static_cast<unsigned>(probe_class_->m_nNumFields),
				static_cast<void*>(probe_class_->m_pFields));
		}
		if ((probe_class_->m_nNumBaseClasses > 0) != (probe_class_->m_pBaseClasses != nullptr))
		{
			context.Fail("m_nNumBaseClasses is %u but m_pBaseClasses is %p",
				static_cast<unsigned>(probe_class_->m_nNumBaseClasses),
				static_cast<void*>(probe_class_->m_pBaseClasses));
		}
		if ((probe_class_->m_nNumMetadata > 0)
			!= (probe_class_->m_pMetadata != nullptr))
		{
			context.Fail("m_nNumMetadata is %u but m_pMetadata is %p",
				static_cast<unsigned>(probe_class_->m_nNumMetadata),
				static_cast<void*>(probe_class_->m_pMetadata));
		}
	});

	CS2ST_CALL(context, "SchemaClassInfoData_t::m_nClassFlags1 (declared bits only)", {
		// std::uint32_t, not the SDK's uint32: SDK typedefs only where a signature demands the
		// exact type (GetSizeAndAlignment's uint8&).
		const std::uint32_t flags = probe_class_->m_nClassFlags1;
		// Every bit SchemaClassFlags1_t declares; leftover bits are Valve additions, a finding not a failure.
		const std::uint32_t known =
			SCHEMA_CF1_HAS_VIRTUAL_MEMBERS | SCHEMA_CF1_IS_ABSTRACT
			| SCHEMA_CF1_HAS_TRIVIAL_CONSTRUCTOR | SCHEMA_CF1_HAS_TRIVIAL_DESTRUCTOR
			| SCHEMA_CF1_LIMITED_METADATA | SCHEMA_CF1_INFO_IS_INITIALIZED
			| SCHEMA_CF1_MODULE_LOCAL_TYPE_SCOPE | SCHEMA_CF1_GLOBAL_TYPE_SCOPE
			| SCHEMA_CF1_CONSTRUCT_ALLOWED | SCHEMA_CF1_CONSTRUCT_DISALLOWED
			| SCHEMA_CF1_INFO_TAG_MNetworkAssumeNotNetworkable
			| SCHEMA_CF1_INFO_TAG_MNetworkNoBase
			| SCHEMA_CF1_INFO_TAG_MIgnoreTypeScopeMetaChecks
			| SCHEMA_CF1_INFO_TAG_MDisableDataDescValidation
			| SCHEMA_CF1_INFO_TAG_MClassHasEntityLimitedDataDesc
			| SCHEMA_CF1_INFO_TAG_MClassHasCustomAlignedNewDelete
			| SCHEMA_CF1_INFO_TAG_MNonConstructibleClassBase
			| SCHEMA_CF1_INFO_TAG_MConstructibleClassBase
			| SCHEMA_CF1_INFO_TAG_MHasKV3TransferPolymorphicClassname;

		context.Detail("-> 0x%08x (unknown bits 0x%08x)",
			static_cast<unsigned>(flags), static_cast<unsigned>(flags & ~known));

		// The scope bits are mutually exclusive and one of them says where the
		// class lives, which is checkable against the scope we searched.
		const bool says_global = (flags & SCHEMA_CF1_GLOBAL_TYPE_SCOPE) != 0;
		const bool says_local = (flags & SCHEMA_CF1_MODULE_LOCAL_TYPE_SCOPE) != 0;
		if (says_global && says_local)
		{
			context.Fail("the class claims both global and module-local type scope");
		}
		if ((flags & ~known) != 0)
		{
			context.Suspect("bits outside SchemaClassFlags1_t are set; "
			                "Valve added flags the SDK does not name");
		}
	});

	StructInspector inspect(context, "SchemaClassInfoData_t",
		probe_class_, sizeof(SchemaClassInfoData_t));

	inspect.Pointer("m_pPrimaryBinding",   offsetof(SchemaClassInfoData_t, m_pPrimaryBinding));
	inspect.String ("m_pName",          offsetof(SchemaClassInfoData_t, m_pName));
	inspect.String ("m_pProjectName",   offsetof(SchemaClassInfoData_t, m_pProjectName));
	inspect.String ("m_pszCPPName",       offsetof(SchemaClassInfoData_t, m_pszCPPName));
	inspect.Int32  ("m_nSizeOf",            offsetof(SchemaClassInfoData_t, m_nSizeOf), 1, INT32_MAX);
	inspect.Pointer("m_pFields",          offsetof(SchemaClassInfoData_t, m_pFields));
	inspect.Pointer("m_pBaseClasses",     offsetof(SchemaClassInfoData_t, m_pBaseClasses));
	inspect.Pointer("m_pDataDesc",     offsetof(SchemaClassInfoData_t, m_pDataDesc));
	inspect.Pointer("m_pMetadata",  offsetof(SchemaClassInfoData_t, m_pMetadata));
	inspect.Pointer("m_pOuterTypeScope",       offsetof(SchemaClassInfoData_t, m_pOuterTypeScope));
	inspect.Pointer("m_pTypeOf",   offsetof(SchemaClassInfoData_t, m_pTypeOf));
	inspect.UInt32 ("m_nClassFlags1",          offsetof(SchemaClassInfoData_t, m_nClassFlags1));
	inspect.UInt32 ("m_nClassFlags2",          offsetof(SchemaClassInfoData_t, m_nClassFlags2));
	inspect.Pointer("m_pClassOpsFn",   offsetof(SchemaClassInfoData_t, m_pClassOpsFn));
	inspect.Summarize();
	inspect.HexDump();

	context.SkipCall("SchemaClassInfoData_t::m_pClassOpsFn (call)",
		"every action the manipulator takes - register, allocate, deallocate, "
		"construct or destruct in place - mutates something; the pointer is "
		"checked, never invoked");
	context.SkipCall("SchemaClassInfoData_t::m_pDataDesc (walk)",
		"datamap_t is now fully defined on this branch, but walking it safely "
		"means trusting m_pDataDescForCompare and its dataDesc count from a "
		"third-party binary; the pointer itself is checked above");
	context.SkipCall("SchemaStaticFieldData_t",
		"SchemaClassInfoData_t exposes no static-field array to reach one "
		"through; the struct is declared but unreachable from here");
}

// A wrong m_nSingleInheritanceOffset does not crash: it silently reads the neighbouring property.

void SchemaSystemSuite::InspectClassFields(TestContext& context)
{
	context.Note("[SchemaClassFieldData_t] fields of %s",
		probe_class_name_ != nullptr ? probe_class_name_ : "(none)");

	if (probe_class_ == nullptr)
	{
		context.SkipCall("SchemaClassFieldData_t (layout)", "no probe class resolved");
		return;
	}

	// m_pFields and m_nNumFields come from the struct under test; vetted once here.
	CS2ST_CALL(context, "SchemaClassInfoData_t::m_pFields (bounds)", {
		probe_fields_ = probe_class_->m_pFields;
		probe_field_count_ = static_cast<int>(probe_class_->m_nNumFields);
		context.Detail("-> %p, %d field(s)",
			static_cast<void*>(probe_fields_), probe_field_count_);
		if (probe_fields_ == nullptr || probe_field_count_ <= 0)
		{
			probe_fields_ = nullptr;
			return;
		}
		if (probe_field_count_ > kMaxEntriesScanned)
		{
			context.Detail("-> %p, %d field(s), scanning the first %d",
				static_cast<void*>(probe_fields_), probe_field_count_, kMaxEntriesScanned);
			probe_field_count_ = kMaxEntriesScanned;
		}
	});

	if (probe_fields_ == nullptr)
	{
		context.SkipCall("SchemaClassFieldData_t (layout)",
			"%s exposes no fields", probe_class_name_);
		return;
	}

	// One field per guarded call so a fault names the index.
	const int shown = (probe_field_count_ < kMaxEntriesPrinted)
		? probe_field_count_ : kMaxEntriesPrinted;
	for (int i = 0; i < shown; ++i)
	{
		char target[96];
		std::snprintf(target, sizeof(target), "SchemaClassFieldData_t[%d]", i);

		CS2ST_CALL(context, target, {
			const SchemaClassFieldData_t& field = probe_fields_[i];
			CSchemaType* type = field.m_pType;

			context.Detail("%.60s @ +%d, type %p (%s, \"%.40s\") meta=%u",
				SafeName(field.m_pName),
				field.m_nSingleInheritanceOffset,
				static_cast<void*>(type),
				type != nullptr ? TypeCategoryName(type->m_eTypeCategory) : "no type",
				type != nullptr ? SafeName(type->m_sTypeName.Get()) : "",
				static_cast<unsigned>(field.m_nNumMetadata));

			if (field.m_pName == nullptr)
			{
				context.Fail("a schema field always has a name");
			}
			if (type == nullptr)
			{
				context.Fail("a schema field always has a type");
			}
			if ((field.m_nNumMetadata > 0) != (field.m_pMetadata != nullptr))
			{
				context.Fail("metadata count %u but array %p",
					static_cast<unsigned>(field.m_nNumMetadata),
					static_cast<void*>(field.m_pMetadata));
			}

			// The offset must land inside the class; one outside would read into whatever follows the object.
			if (field.m_nSingleInheritanceOffset < 0
				|| field.m_nSingleInheritanceOffset >= probe_class_->m_nSizeOf)
			{
				context.Fail("offset %d is outside a %d-byte class",
					field.m_nSingleInheritanceOffset, probe_class_->m_nSizeOf);
			}

			// Field plus its width must fit; stronger than "inside the class", width from GetSizeAndAlignment.
			if (type != nullptr)
			{
				// uint8 because the out parameter is a uint8&.
				int type_size = 0;
				uint8 type_alignment = 0;
				if (type->GetSizeAndAlignment(type_size, type_alignment)
					&& type_size > 0
					&& field.m_nSingleInheritanceOffset >= 0
					&& field.m_nSingleInheritanceOffset + type_size > probe_class_->m_nSizeOf)
				{
					context.Fail("a %d-byte field at +%d does not fit in a %d-byte class",
						type_size, field.m_nSingleInheritanceOffset, probe_class_->m_nSizeOf);
				}
			}
		});
	}

	if (probe_field_count_ > shown)
	{
		context.Note("  ... %d more field(s) not printed", probe_field_count_ - shown);
	}

	// The rest are not printed but their offsets are checked; one bad offset in two hundred is
	// what an inserted field looks like.
	CS2ST_CALL(context, "SchemaClassFieldData_t (all offsets in range)", {
		const int class_size = probe_class_->m_nSizeOf;
		int out_of_range = 0;
		int first_bad = -1;
		int nameless = 0;
		int typeless = 0;

		for (int i = 0; i < probe_field_count_; ++i)
		{
			const int offset = probe_fields_[i].m_nSingleInheritanceOffset;
			if (offset < 0 || offset >= class_size)
			{
				if (out_of_range == 0)
				{
					first_bad = i;
				}
				++out_of_range;
			}
			if (probe_fields_[i].m_pName == nullptr)
			{
				++nameless;
			}
			if (probe_fields_[i].m_pType == nullptr)
			{
				++typeless;
			}
		}

		context.Detail("%d field(s) checked against a %d-byte class: "
		               "%d offset(s) outside, %d nameless, %d typeless",
			probe_field_count_, class_size, out_of_range, nameless, typeless);
		if (out_of_range > 0)
		{
			context.Fail("first bad offset at index %d, offset %d", first_bad,
				probe_fields_[first_bad].m_nSingleInheritanceOffset);
		}
		if (nameless > 0 || typeless > 0)
		{
			context.Fail("%d field(s) with no name and %d with no type",
				nameless, typeless);
		}
	});

	// Harvest one live CSchemaType per category for the virtual sweep, in its own pass to get
	// the widest selection.
	CS2ST_CALL(context, "SchemaClassFieldData_t (harvest one type per category)", {
		for (int i = 0; i < probe_field_count_; ++i)
		{
			CSchemaType* type = probe_fields_[i].m_pType;
			if (type == nullptr)
			{
				continue;
			}
			if (probe_type_ == nullptr)
			{
				probe_type_ = type;
			}
			switch (type->m_eTypeCategory)
			{
				case SCHEMA_TYPE_BUILTIN:
					// Only if ExerciseBuiltinTypes did not supply one; that instance is fully known.
					if (probe_builtin_type_ == nullptr) { probe_builtin_type_ = type; }
					break;
				case SCHEMA_TYPE_DECLARED_CLASS:
					if (probe_class_type_ == nullptr) { probe_class_type_ = type; }
					break;
				case SCHEMA_TYPE_DECLARED_ENUM:
					if (probe_enum_type_ == nullptr) { probe_enum_type_ = type; }
					break;
				case SCHEMA_TYPE_ATOMIC:
					if (probe_atomic_type_ == nullptr) { probe_atomic_type_ = type; }
					break;
				case SCHEMA_TYPE_POINTER:
					if (probe_pointer_type_ == nullptr) { probe_pointer_type_ = type; }
					break;
				default:
					break;
			}
		}

		context.Detail("builtin=%p class=%p enum=%p atomic=%p pointer=%p",
			static_cast<void*>(probe_builtin_type_),
			static_cast<void*>(probe_class_type_),
			static_cast<void*>(probe_enum_type_),
			static_cast<void*>(probe_atomic_type_),
			static_cast<void*>(probe_pointer_type_));
	});

	StructInspector inspect(context, "SchemaClassFieldData_t[0]",
		&probe_fields_[0], sizeof(SchemaClassFieldData_t));

	inspect.String ("m_pName",              offsetof(SchemaClassFieldData_t, m_pName));
	inspect.Pointer("m_pType",                offsetof(SchemaClassFieldData_t, m_pType));
	inspect.Int32  ("m_nSingleInheritanceOffset",
	                                          offsetof(SchemaClassFieldData_t, m_nSingleInheritanceOffset),
	                                          0, INT32_MAX);
	inspect.UInt16 ("m_nNumMetadata", offsetof(SchemaClassFieldData_t, m_nNumMetadata));
	inspect.Pointer("m_pMetadata",      offsetof(SchemaClassFieldData_t, m_pMetadata));
	inspect.Summarize();
	inspect.HexDump();
}

void SchemaSystemSuite::InspectBaseClasses(TestContext& context)
{
	context.Note("[SchemaBaseClassInfoData_t] base classes of %s",
		probe_class_name_ != nullptr ? probe_class_name_ : "(none)");

	if (probe_class_ == nullptr)
	{
		context.SkipCall("SchemaBaseClassInfoData_t", "no probe class resolved");
		return;
	}

	SchemaBaseClassInfoData_t* bases = nullptr;
	int base_count = 0;

	CS2ST_CALL(context, "SchemaClassInfoData_t::m_pBaseClasses (bounds)", {
		bases = probe_class_->m_pBaseClasses;
		base_count = static_cast<int>(probe_class_->m_nNumBaseClasses);
		context.Detail("-> %p, %d base class(es)", static_cast<void*>(bases), base_count);
		if (bases == nullptr || base_count <= 0)
		{
			bases = nullptr;
			return;
		}
		if (base_count > kMaxEntriesScanned)
		{
			context.Fail("%d base classes is not plausible", base_count);
			bases = nullptr;
		}
	});

	if (bases == nullptr)
	{
		context.SkipCall("SchemaBaseClassInfoData_t (layout)",
			"%s has no base classes registered (a root class, or the count is zero)",
			probe_class_name_);
		return;
	}

	for (int i = 0; i < base_count && i < kMaxEntriesPrinted; ++i)
	{
		char target[96];
		std::snprintf(target, sizeof(target), "SchemaBaseClassInfoData_t[%d]", i);

		CS2ST_CALL(context, target, {
			const SchemaBaseClassInfoData_t& base = bases[i];
			CSchemaClassInfo* info = base.m_pClass;
			context.Detail("+%u -> %p %.70s (%d bytes)", base.m_nOffset,
				static_cast<void*>(info),
				info != nullptr ? SafeName(info->m_pName) : "(null)",
				info != nullptr ? info->m_nSizeOf : -1);

			if (info == nullptr)
			{
				context.Fail("a base class entry with no class behind it");
				return;
			}

			// The first base under single inheritance is at offset 0. This is
			// the one entry with a value known in advance.
			if (i == 0 && base.m_nOffset != 0)
			{
				context.Suspect("the first base class is at +%u rather than 0; "
				                "expected under single inheritance", base.m_nOffset);
			}
			// A base has to fit inside the derived class, and cannot be larger
			// than it.
			// m_nSizeOf is signed and m_nOffset unsigned; compared as int64 so
			// the promotion cannot turn a negative size into a huge unsigned.
			if (static_cast<std::int64_t>(base.m_nOffset)
				>= static_cast<std::int64_t>(probe_class_->m_nSizeOf))
			{
				context.Fail("base at +%u is outside a %d-byte class",
					base.m_nOffset, probe_class_->m_nSizeOf);
			}
			if (info->m_nSizeOf > probe_class_->m_nSizeOf)
			{
				context.Fail("a %d-byte base does not fit in a %d-byte derived class",
					info->m_nSizeOf, probe_class_->m_nSizeOf);
			}
		});
	}

	if (base_count > kMaxEntriesPrinted)
	{
		context.Note("  ... %d more base class(es) not printed",
			base_count - kMaxEntriesPrinted);
	}

	StructInspector inspect(context, "SchemaBaseClassInfoData_t[0]",
		&bases[0], sizeof(SchemaBaseClassInfoData_t));
	inspect.UInt32 ("m_nOffset", offsetof(SchemaBaseClassInfoData_t, m_nOffset));
	inspect.Pointer("m_pClass",  offsetof(SchemaBaseClassInfoData_t, m_pClass));
	inspect.Summarize();
}

void SchemaSystemSuite::InspectClassMetadata(TestContext& context)
{
	context.Note("[SchemaMetadataEntryData_t] static metadata on %s",
		probe_class_name_ != nullptr ? probe_class_name_ : "(none)");

	if (probe_class_ == nullptr)
	{
		context.SkipCall("SchemaMetadataEntryData_t", "no probe class resolved");
		return;
	}

	SchemaMetadataEntryData_t* metadata = nullptr;
	int metadata_count = 0;

	CS2ST_CALL(context, "SchemaClassInfoData_t::m_pMetadata (bounds)", {
		metadata = probe_class_->m_pMetadata;
		metadata_count = static_cast<int>(probe_class_->m_nNumMetadata);
		context.Detail("-> %p, %d entr%s", static_cast<void*>(metadata),
			metadata_count, metadata_count == 1 ? "y" : "ies");
		if (metadata == nullptr || metadata_count <= 0)
		{
			metadata = nullptr;
			return;
		}
		if (metadata_count > kMaxEntriesScanned)
		{
			context.Fail("%d metadata entries is not plausible", metadata_count);
			metadata = nullptr;
		}
	});

	if (metadata == nullptr)
	{
		context.SkipCall("SchemaMetadataEntryData_t (layout)",
			"%s carries no static metadata", probe_class_name_);
		return;
	}

	for (int i = 0; i < metadata_count && i < kMaxEntriesPrinted; ++i)
	{
		char target[96];
		std::snprintf(target, sizeof(target), "SchemaMetadataEntryData_t[%d]", i);

		CS2ST_CALL(context, target, {
			const SchemaMetadataEntryData_t& entry = metadata[i];
			context.Detail("\"%.70s\" -> %p", SafeName(entry.m_pName), entry.m_pData);
			if (entry.m_pName == nullptr)
			{
				context.Fail("a metadata entry always has a name");
			}
			// m_pData is deliberately not dereferenced: what it points at
			// depends on the tag, and there is no discriminator to read it by.
		});
	}

	if (metadata_count > kMaxEntriesPrinted)
	{
		context.Note("  ... %d more entr%s not printed", metadata_count - kMaxEntriesPrinted,
			metadata_count - kMaxEntriesPrinted == 1 ? "y" : "ies");
	}

	// The same structure hangs off fields, where the MNetwork tags live; non-empty proves the
	// field-level pointer is real.
	if (probe_fields_ != nullptr)
	{
		CS2ST_CALL(context, "SchemaMetadataEntryData_t (field-level, first found)", {
			for (int i = 0; i < probe_field_count_; ++i)
			{
				const SchemaClassFieldData_t& field = probe_fields_[i];
				if (field.m_pMetadata == nullptr || field.m_nNumMetadata <= 0)
				{
					continue;
				}

				const int count = (field.m_nNumMetadata < kMaxEntriesPrinted)
					? field.m_nNumMetadata : kMaxEntriesPrinted;
				context.Detail("%.60s carries %d entr%s", SafeName(field.m_pName),
					field.m_nNumMetadata,
					field.m_nNumMetadata == 1 ? "y" : "ies");
				for (int j = 0; j < count; ++j)
				{
					context.Note("    [%d] \"%.70s\" -> %p", j,
						SafeName(field.m_pMetadata[j].m_pName),
						field.m_pMetadata[j].m_pData);
					if (field.m_pMetadata[j].m_pName == nullptr)
					{
						context.Fail("a metadata entry always has a name");
					}
				}
				return;
			}
			context.Detail("-> no field on %s carries static metadata", probe_class_name_);
		});
	}

	StructInspector inspect(context, "SchemaMetadataEntryData_t[0]",
		&metadata[0], sizeof(SchemaMetadataEntryData_t));
	inspect.String ("m_pName", offsetof(SchemaMetadataEntryData_t, m_pName));
	inspect.Pointer("m_pData",   offsetof(SchemaMetadataEntryData_t, m_pData));
	inspect.Summarize();
}

void SchemaSystemSuite::InspectEnumInfoLayout(TestContext& context)
{
	context.Note("[SchemaEnumInfoData_t] struct layout");

	if (probe_enum_ == nullptr)
	{
		context.SkipCall("SchemaEnumInfoData_t (layout)",
			"no enum binding resolved, by name or from a class field");
		return;
	}

	CS2ST_CALL(context, "SchemaEnumInfoData_t (name / size / range)", {
		const unsigned size = probe_enum_->m_nSizeOf;
		const unsigned alignment = probe_enum_->m_nAlignOf;
		context.Detail("\"%.60s\" size=%u alignment=%u enumerators=%u meta=%u "
		               "range=[%lld, %lld] flags=0x%04x",
			SafeName(probe_enum_->m_pName), size, alignment,
			static_cast<unsigned>(probe_enum_->m_nNumEnumerators),
			static_cast<unsigned>(probe_enum_->m_nNumMetadata),
			static_cast<long long>(probe_enum_->m_nMinValue),
			static_cast<long long>(probe_enum_->m_nMaxValue),
			static_cast<unsigned>(probe_enum_->m_nEnumFlags1));

		if (probe_enum_->m_pName == nullptr)
		{
			context.Fail("a registered enum always carries its name");
		}
		// An enum's underlying type is one of the four integer widths.
		if (size != 1 && size != 2 && size != 4 && size != 8)
		{
			context.Fail("%u is not an integer width", size);
		}
		if (!IsPlausibleAlignment(alignment))
		{
			context.Fail("%u is not a power-of-two alignment", alignment);
		}
		// An enum is naturally aligned to its own width.
		if (alignment != size && size >= 1 && size <= 8)
		{
			context.Suspect("a %u-byte enum with %u-byte alignment", size, alignment);
		}
		if (probe_enum_->m_nMinValue > probe_enum_->m_nMaxValue)
		{
			context.Fail("the minimum enumerator exceeds the maximum");
		}
		if ((probe_enum_->m_nNumEnumerators > 0) != (probe_enum_->m_pEnumerators != nullptr))
		{
			context.Fail("m_nNumEnumerators is %u but m_pEnumerators is %p",
				static_cast<unsigned>(probe_enum_->m_nNumEnumerators),
				static_cast<void*>(probe_enum_->m_pEnumerators));
		}
		if ((probe_enum_->m_nNumMetadata > 0)
			!= (probe_enum_->m_pMetadata != nullptr))
		{
			context.Fail("m_nNumMetadata is %u but m_pMetadata is %p",
				static_cast<unsigned>(probe_enum_->m_nNumMetadata),
				static_cast<void*>(probe_enum_->m_pMetadata));
		}

		// SCHEMA_EF1_INFO_IS_INITIALIZED must be set on a binding just looked up, and the two scope
		// bits are mutually exclusive. m_nEnumFlags1 is uint16 (the enumerators name bits 0-5), so
		// reads and mask are 16-bit.
		const std::uint16_t flags = probe_enum_->m_nEnumFlags1;
		if ((flags & SCHEMA_EF1_INFO_IS_INITIALIZED) == 0)
		{
			context.Fail("the lookup succeeded but the enum is not marked registered");
		}
		if ((flags & SCHEMA_EF1_GLOBAL_TYPE_SCOPE) != 0
			&& (flags & SCHEMA_EF1_MODULE_LOCAL_TYPE_SCOPE) != 0)
		{
			context.Fail("the enum claims both global and module-local type scope");
		}
		// Explicit cast: | promotes the enumerators to int.
		const std::uint16_t known_flags = static_cast<std::uint16_t>(
			SCHEMA_EF1_INFO_IS_INITIALIZED
			| SCHEMA_EF1_MODULE_LOCAL_TYPE_SCOPE
			| SCHEMA_EF1_GLOBAL_TYPE_SCOPE
			| SCHEMA_EF1_UNSIGNED_STORAGE_TYPE
			| SCHEMA_EF1_IS_FLAGS_ENUM
			| SCHEMA_EF1_IS_SCOPED_ENUM);
		// Masked to 16 bits: ~ promotes to int.
		const std::uint16_t unknown_flags =
			static_cast<std::uint16_t>(flags & static_cast<std::uint16_t>(~known_flags));
		if (unknown_flags != 0)
		{
			context.Suspect("bits outside SchemaEnumFlags1_t are set (0x%04x)",
				static_cast<unsigned>(unknown_flags));
		}
	});

	CS2ST_CALL(context, "SchemaEnumInfoData_t::m_pPrimaryBinding vs itself", {
		context.Detail("-> %p (this is %p)",
			static_cast<void*>(probe_enum_->m_pPrimaryBinding),
			static_cast<void*>(probe_enum_));
		if (probe_enum_->m_pPrimaryBinding != nullptr
			&& probe_enum_->m_pPrimaryBinding != probe_enum_)
		{
			context.Suspect("m_pPrimaryBinding points somewhere other than this binding");
		}
	});

	StructInspector inspect(context, "SchemaEnumInfoData_t",
		probe_enum_, sizeof(SchemaEnumInfoData_t));

	inspect.Pointer("m_pPrimaryBinding",    offsetof(SchemaEnumInfoData_t, m_pPrimaryBinding));
	inspect.String ("m_pName",           offsetof(SchemaEnumInfoData_t, m_pName));
	inspect.String ("m_pProjectName",    offsetof(SchemaEnumInfoData_t, m_pProjectName));
	inspect.Pointer("m_pEnumerators",      offsetof(SchemaEnumInfoData_t, m_pEnumerators));
	inspect.Pointer("m_pMetadata",   offsetof(SchemaEnumInfoData_t, m_pMetadata));
	inspect.Pointer("m_pOuterTypeScope",        offsetof(SchemaEnumInfoData_t, m_pOuterTypeScope));
	inspect.Int64  ("m_nMinValue",
	                                       offsetof(SchemaEnumInfoData_t, m_nMinValue));
	inspect.Int64  ("m_nMaxValue",
	                                       offsetof(SchemaEnumInfoData_t, m_nMaxValue));
	inspect.Summarize();
	inspect.HexDump();
}

// m_nMinValue and m_nMaxValue summarize the array that follows, so every entry must fall
// inside that range and the extremes must be attained.

void SchemaSystemSuite::InspectEnumerators(TestContext& context)
{
	context.Note("[SchemaEnumeratorInfoData_t] enumerators of %s",
		probe_enum_name_ != nullptr ? probe_enum_name_ : "(none)");

	if (probe_enum_ == nullptr)
	{
		context.SkipCall("SchemaEnumeratorInfoData_t", "no enum binding resolved");
		return;
	}

	SchemaEnumeratorInfoData_t* enumerators = nullptr;
	int enumerator_count = 0;

	CS2ST_CALL(context, "SchemaEnumInfoData_t::m_pEnumerators (bounds)", {
		enumerators = probe_enum_->m_pEnumerators;
		enumerator_count = static_cast<int>(probe_enum_->m_nNumEnumerators);
		context.Detail("-> %p, %d enumerator(s)",
			static_cast<void*>(enumerators), enumerator_count);
		if (enumerators == nullptr || enumerator_count <= 0)
		{
			enumerators = nullptr;
			return;
		}
		if (enumerator_count > kMaxEntriesScanned)
		{
			context.Detail("-> %p, %d enumerator(s), scanning the first %d",
				static_cast<void*>(enumerators), enumerator_count, kMaxEntriesScanned);
			enumerator_count = kMaxEntriesScanned;
		}
	});

	if (enumerators == nullptr)
	{
		context.SkipCall("SchemaEnumeratorInfoData_t (layout)",
			"%.60s exposes no enumerators", SafeName(probe_enum_name_));
		return;
	}

	for (int i = 0; i < enumerator_count && i < kMaxEntriesPrinted; ++i)
	{
		char target[96];
		std::snprintf(target, sizeof(target), "SchemaEnumeratorInfoData_t[%d]", i);

		CS2ST_CALL(context, target, {
			const SchemaEnumeratorInfoData_t& entry = enumerators[i];
			context.Detail("%.60s = %lld, meta=%u", SafeName(entry.m_pName),
				static_cast<long long>(entry.m_nValue),
				static_cast<unsigned>(entry.m_nNumMetadata));

			if (entry.m_pName == nullptr)
			{
				context.Fail("an enumerator always has a name");
			}
			if ((entry.m_nNumMetadata > 0) != (entry.m_pMetadata != nullptr))
			{
				context.Fail("metadata count %u but array %p",
					static_cast<unsigned>(entry.m_nNumMetadata),
					static_cast<void*>(entry.m_pMetadata));
			}
		});
	}

	if (enumerator_count > kMaxEntriesPrinted)
	{
		context.Note("  ... %d more enumerator(s) not printed",
			enumerator_count - kMaxEntriesPrinted);
	}

	CS2ST_CALL(context, "SchemaEnumeratorInfoData_t vs m_nMin/MaxEnumeratorValue", {
		const std::int64_t declared_min = probe_enum_->m_nMinValue;
		const std::int64_t declared_max = probe_enum_->m_nMaxValue;

		std::int64_t observed_min = enumerators[0].m_nValue;
		std::int64_t observed_max = enumerators[0].m_nValue;
		int out_of_range = 0;
		int first_bad = -1;

		for (int i = 0; i < enumerator_count; ++i)
		{
			const std::int64_t value = enumerators[i].m_nValue;
			if (value < observed_min) { observed_min = value; }
			if (value > observed_max) { observed_max = value; }
			if (value < declared_min || value > declared_max)
			{
				if (out_of_range == 0) { first_bad = i; }
				++out_of_range;
			}
		}

		context.Detail("declared [%lld, %lld] vs observed [%lld, %lld] over %d entr%s",
			static_cast<long long>(declared_min), static_cast<long long>(declared_max),
			static_cast<long long>(observed_min), static_cast<long long>(observed_max),
			enumerator_count, enumerator_count == 1 ? "y" : "ies");

		if (out_of_range > 0)
		{
			context.Fail("%d enumerator(s) outside the declared range, first at "
			             "index %d with value %lld",
				out_of_range, first_bad,
				static_cast<long long>(enumerators[first_bad].m_nValue));
		}
		// The declared extremes are summaries, so they must be attained rather
		// than merely bracket the values - unless the walk was truncated, in
		// which case the unscanned tail could hold them.
		else if (enumerator_count == static_cast<int>(probe_enum_->m_nNumEnumerators))
		{
			if (observed_min != declared_min || observed_max != declared_max)
			{
				context.Fail("the declared range is wider than any enumerator reaches");
			}
		}

		// Every enumerator must be representable in the enum's own width.
		const unsigned width = probe_enum_->m_nSizeOf;
		if (width >= 1 && width <= 8)
		{
			const std::int64_t limit = (width == 8)
				? INT64_MAX
				: (static_cast<std::int64_t>(1) << (width * 8 - 1));
			if (width < 8 && (observed_max >= limit || observed_min < -limit))
			{
				context.Fail("values in [%lld, %lld] do not fit a %u-byte enum",
					static_cast<long long>(observed_min),
					static_cast<long long>(observed_max), width);
			}
		}
	});

	StructInspector inspect(context, "SchemaEnumeratorInfoData_t[0]",
		&enumerators[0], sizeof(SchemaEnumeratorInfoData_t));
	inspect.String ("m_pName",              offsetof(SchemaEnumeratorInfoData_t, m_pName));
	inspect.Int64  ("m_nValue",               offsetof(SchemaEnumeratorInfoData_t, m_nValue));
	inspect.UInt16 ("m_nNumMetadata", offsetof(SchemaEnumeratorInfoData_t, m_nNumMetadata));
	inspect.Pointer("m_pMetadata",      offsetof(SchemaEnumeratorInfoData_t, m_pMetadata));
	inspect.Summarize();
	inspect.HexDump();
}

// Listed one method per line, not as families, so "checked" is distinguishable from "nobody
// looked". Much of this interface registers or mutates schema state the game reads; a stray
// Type_Atomic() adds a type to a live scope.

void SchemaSystemSuite::NoteSideEffectingCalls(TestContext& context)
{
	context.Note("[ISchemaSystem] not called - mutates schema state");

	context.SkipCall("ISchemaSystem::LoadSchemaDataForModules",
		"loads schema data for a module list; a write, and a slow one");
	context.SkipCall("ISchemaSystem::CompleteModuleRegistration",
		"runs the registration callbacks queued for a module");
	context.SkipCall("ISchemaSystem::RegisterAtomicType", "adds a type to the system");
	context.SkipCall("ISchemaSystem::RegisterAtomics", "adds types to a module scope");
	context.SkipCall("ISchemaSystem::RegisterEnums", "adds enums to a module scope");
	context.SkipCall("ISchemaSystem::RegisterClasses", "adds classes to a module scope");
	context.SkipCall("ISchemaSystem::ValidateClasses",
		"walks a class array and may write back to the bindings in it");
	context.SkipCall("ISchemaSystem::VerifySchemaBindingConsistency",
		"a consistency sweep over every binding on the server; the engine's own "
		"result is already visible in m_DetectedSchemaMismatches, which this "
		"suite reads instead");

	context.Note("[ISchemaSystem] not called - console output or undocumented arguments");

	// PrintSchemaStats and PrintSchemaMetaStats are called in ExerciseSystemQueries.
	context.SkipCall("ISchemaSystem::ConvertOldIntrospectedResourceDataToKV3",
		"three undocumented void* arguments and a CKV3Arena; no way to "
		"construct a meaningful call, and a wrong one writes into the arena");
	context.SkipCall("ISchemaSystem::~ISchemaSystem",
		"declared last in the SDK's interface; see the header on why that "
		"matters and why nothing here calls it");

	context.Note("[CSchemaSystemTypeScope] not called - installs a binding");

	context.SkipCall("CSchemaSystemTypeScope::InstallSchemaClassBinding",
		"adds a class binding to a live scope");
	context.SkipCall("CSchemaSystemTypeScope::InstallSchemaEnumBinding",
		"adds an enum binding to a live scope");
	context.SkipCall("CSchemaSystemTypeScope::MarkClassAsRequiringGlobalPromotion",
		"queues a class for promotion into the global scope");
	context.SkipCall("CSchemaSystemTypeScope::MarkEnumAsRequiringGlobalPromotion",
		"queues an enum for promotion into the global scope");

	context.Note("[CSchemaSystemTypeScope] not called - Type_* interns on a miss");

	// Every other Type_* and FindType_Atomic_* member, and the three
	// Resolve*Threadsafe methods, are called in ExerciseInternLookups with keys
	// the scope's own maps already hold, which turns the intern into a hit.
	// Type_Builtin is exercised for all fourteen builtins in ExerciseBuiltinTypes.
	context.SkipCall("CSchemaSystemTypeScope::Type_FixedArray_Multidimensional",
		"interns an array type, and is variadic with no documented terminator");

	context.Note("[CSchemaType] not called");

	context.SkipCall("CSchemaType::SpewDescription",
		"writes a full type description to a logging channel; the fields it "
		"would print are read directly above");
	context.SkipCall("CSchemaType::~CSchemaType",
		"declared last in the SDK's class; IsValid() at slot 0 is the probe "
		"for whether that assumption holds");
}

} // namespace cs2st
