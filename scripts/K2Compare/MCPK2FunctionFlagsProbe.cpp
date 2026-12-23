// Empirical probe: can K2-Workbench 0.1.4 set a function's Pure / Const flags, or a function's
// Keywords? Read-only inspection of the source says no, but a colleague reports he set Pure and
// Const through it. So this drives the REAL command surface - FMCPCommandHandler::Dispatch, the
// exact entry point the MCP server calls - and the patch DSL, then reads the bits back off the
// function entry node. Whatever the answer is, this is it, not an inference from a grep.
//
// Test `VariableDetailsWorks` is a control: it proves the Dispatch path from this test really
// mutates the asset, so a "no effect" result on the Pure/Const tests is a real absence, not a
// harness that never reaches the editor.
//
// scripts/New-TestProject.ps1 copies this into the game module of the disposable project it creates
// (with -Plugins UnrealMCPBridge,K2Workbench). It is not part of either plugin.

#if WITH_DEV_AUTOMATION_TESTS

#include "K2WorkbenchAssetLibrary.h"
#include "MCPCommandHandler.h"

#include "Dom/JsonObject.h"
#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "Engine/Blueprint.h"
#include "GameFramework/Actor.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_VariableGet.h"
#include "K2Node_VariableSet.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/CompilerResultsLog.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/AutomationTest.h"
#include "Misc/DateTime.h"
#include "Misc/Guid.h"
#include "Misc/PackageName.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "UObject/Class.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"

namespace MCPK2Probe
{
	const TCHAR* FixtureRoot = TEXT("/Game/MCPK2Probe/");

	struct FFixture
	{
		UPackage* Package = nullptr;
		UBlueprint* Blueprint = nullptr;

		bool Create(const FString& Label)
		{
			const FString Name = FString::Printf(
				TEXT("MCPK2Probe_%s_%s"), *Label, *FGuid::NewGuid().ToString(EGuidFormats::Digits));
			Package = CreatePackage(*(FString(FixtureRoot) + Name));
			if (!Package)
			{
				return false;
			}
			Blueprint = FKismetEditorUtilities::CreateBlueprint(
				AActor::StaticClass(), Package, FName(*Name), BPTYPE_Normal,
				UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass());
			return Blueprint != nullptr;
		}

		UEdGraph* AddFunction(const FString& FunctionName)
		{
			UEdGraph* Graph = FBlueprintEditorUtils::CreateNewGraph(
				Blueprint, FName(*FunctionName), UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
			FBlueprintEditorUtils::AddFunctionGraph<UClass>(Blueprint, Graph, /*bIsUserCreated=*/true, nullptr);
			return Graph;
		}

		void AddBoolMember(const FString& Name)
		{
			FEdGraphPinType Type;
			Type.PinCategory = UEdGraphSchema_K2::PC_Boolean;
			FBlueprintEditorUtils::AddMemberVariable(Blueprint, FName(*Name), Type, TEXT("false"));
		}

		void Compile()
		{
			FCompilerResultsLog Log;
			FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::None, &Log);
		}

		bool Save() const
		{
			const FString Filename = FPackageName::LongPackageNameToFilename(
				Package->GetName(), FPackageName::GetAssetPackageExtension());
			FSavePackageArgs Args;
			Args.TopLevelFlags = RF_Public | RF_Standalone;
			Args.SaveFlags = SAVE_NoError;
			return UPackage::SavePackage(Package, nullptr, *Filename, Args);
		}

		FString Path() const
		{
			return Blueprint ? Blueprint->GetPathName() : FString();
		}

		UEdGraph* FindFunction(const FString& FunctionName) const
		{
			for (UEdGraph* Graph : Blueprint->FunctionGraphs)
			{
				if (Graph && Graph->GetName() == FunctionName)
				{
					return Graph;
				}
			}
			return nullptr;
		}
	};

	/** The function entry's extra flags, or 0 when the graph has no single entry node. */
	int32 EntryFlags(UEdGraph* Function)
	{
		TArray<UK2Node_FunctionEntry*> Entries;
		if (Function)
		{
			Function->GetNodesOfClass(Entries);
		}
		return Entries.Num() == 1 ? Entries[0]->GetExtraFlags() : 0;
	}

	bool EntryIsPure(UEdGraph* Function) { return (EntryFlags(Function) & FUNC_BlueprintPure) != 0; }
	bool EntryIsConst(UEdGraph* Function) { return (EntryFlags(Function) & FUNC_Const) != 0; }

	/** True when the member variable carries Blueprint Read Only. */
	bool MemberReadOnly(UBlueprint* Blueprint, const FName& Name)
	{
		for (const FBPVariableDescription& Variable : Blueprint->NewVariables)
		{
			if (Variable.VarName == Name)
			{
				return (Variable.PropertyFlags & CPF_BlueprintReadOnly) != 0;
			}
		}
		return false;
	}

	struct FDispatch
	{
		bool bOk = false;
		FString Error;
		TSharedPtr<FJsonObject> Result;
	};

	/** Drive the real bridge, exactly as the MCP server does. */
	FDispatch Call(const FString& Cmd, const TSharedRef<FJsonObject>& Params)
	{
		TSharedRef<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("cmd"), Cmd);
		Request->SetObjectField(TEXT("params"), Params);
		const TSharedRef<FJsonObject> Response = FMCPCommandHandler::Dispatch(Request);

		FDispatch Out;
		Response->TryGetBoolField(TEXT("ok"), Out.bOk);
		Response->TryGetStringField(TEXT("error"), Out.Error);
		const TSharedPtr<FJsonObject>* Result = nullptr;
		if (Response->TryGetObjectField(TEXT("result"), Result))
		{
			Out.Result = *Result;
		}
		return Out;
	}

	/** Run a patch through the public K2 entry point and return {success,error}. */
	FDispatch RunPatch(UBlueprint* Blueprint, const FString& PatchJson)
	{
		const double Deadline = FDateTime::UtcNow().ToUnixTimestamp() + 3600.0;
		const FString Result = UK2WorkbenchAssetLibrary::ExecuteBlueprintPatch(
			Blueprint, PatchJson, /*ExpectedRevision=*/TEXT(""), /*bSave=*/true, Deadline, /*PhaseFile=*/TEXT(""));

		FDispatch Out;
		TSharedPtr<FJsonObject> Object;
		const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Result);
		if (FJsonSerializer::Deserialize(Reader, Object) && Object.IsValid())
		{
			Object->TryGetBoolField(TEXT("success"), Out.bOk);
			Object->TryGetStringField(TEXT("error"), Out.Error);
		}
		else
		{
			Out.Error = TEXT("could not parse the patch result: ") + Result;
		}
		return Out;
	}

	FString MetaPatch(const FString& Graph, const FString& Field, const FString& Value)
	{
		return FString::Printf(TEXT("[[\"%s\",[[\"function-meta\",\"%s\",\"%s\"]]]]"), *Graph, *Field, *Value);
	}

	/** A fixture with one function and one member variable, saved so every edit path works. */
	bool BuildSaved(FFixture& Out, const FString& Label, const FString& FunctionName)
	{
		if (!Out.Create(Label))
		{
			return false;
		}
		Out.AddFunction(FunctionName);
		Out.AddBoolMember(TEXT("Flag"));
		Out.Compile();
		return Out.Save();
	}
}

using namespace MCPK2Probe;

// --- Pure/Const through the patch DSL -----------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FK2ProbeMetaPureTest,
	"K2Workbench.Probe.FunctionMetaRejectsPure",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FK2ProbeMetaPureTest::RunTest(const FString& Parameters)
{
	FFixture Fixture;
	if (!TestTrue(TEXT("built and saved a fixture"), BuildSaved(Fixture, TEXT("MetaPure"), TEXT("FuncA"))))
	{
		return false;
	}
	UEdGraph* Func = Fixture.FindFunction(TEXT("FuncA"));
	TestFalse(TEXT("the fixture's function starts impure"), EntryIsPure(Func));

	const FDispatch Outcome = RunPatch(Fixture.Blueprint, MetaPatch(TEXT("FuncA"), TEXT("pure"), TEXT("true")));
	AddInfo(FString::Printf(TEXT("function-meta pure=true -> success=%d error=%s"), Outcome.bOk ? 1 : 0, *Outcome.Error));
	TestFalse(TEXT("function-meta refuses the pure field"), Outcome.bOk);
	TestFalse(TEXT("the function was NOT made pure"), EntryIsPure(Func));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FK2ProbeMetaConstTest,
	"K2Workbench.Probe.FunctionMetaRejectsConst",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FK2ProbeMetaConstTest::RunTest(const FString& Parameters)
{
	FFixture Fixture;
	if (!TestTrue(TEXT("built and saved a fixture"), BuildSaved(Fixture, TEXT("MetaConst"), TEXT("FuncA"))))
	{
		return false;
	}
	UEdGraph* Func = Fixture.FindFunction(TEXT("FuncA"));
	TestFalse(TEXT("the fixture's function starts non-const"), EntryIsConst(Func));

	const FDispatch Outcome = RunPatch(Fixture.Blueprint, MetaPatch(TEXT("FuncA"), TEXT("const"), TEXT("true")));
	AddInfo(FString::Printf(TEXT("function-meta const=true -> success=%d error=%s"), Outcome.bOk ? 1 : 0, *Outcome.Error));
	TestFalse(TEXT("function-meta refuses the const field"), Outcome.bOk);
	TestFalse(TEXT("the function was NOT made const"), EntryIsConst(Func));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FK2ProbeMetaKeywordsTest,
	"K2Workbench.Probe.FunctionMetaRejectsKeywords",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FK2ProbeMetaKeywordsTest::RunTest(const FString& Parameters)
{
	FFixture Fixture;
	if (!TestTrue(TEXT("built and saved a fixture"), BuildSaved(Fixture, TEXT("MetaKeywords"), TEXT("FuncA"))))
	{
		return false;
	}
	const FDispatch Outcome = RunPatch(
		Fixture.Blueprint, MetaPatch(TEXT("FuncA"), TEXT("keywords"), TEXT("DamageHeal")));
	AddInfo(FString::Printf(TEXT("function-meta keywords=x -> success=%d error=%s"), Outcome.bOk ? 1 : 0, *Outcome.Error));
	TestFalse(TEXT("function-meta refuses the keywords field"), Outcome.bOk);
	return true;
}

// --- Pure/Const through the bridge commands -----------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FK2ProbeFlagsCommandTest,
	"K2Workbench.Probe.NoFunctionFlagsCommand",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FK2ProbeFlagsCommandTest::RunTest(const FString& Parameters)
{
	FFixture Fixture;
	if (!TestTrue(TEXT("built and saved a fixture"), BuildSaved(Fixture, TEXT("FlagsCmd"), TEXT("FuncA"))))
	{
		return false;
	}
	UEdGraph* Func = Fixture.FindFunction(TEXT("FuncA"));

	// Every spelling a bridge command for this might plausibly use.
	const TCHAR* Candidates[] = {
		TEXT("set_function_flags"), TEXT("set_function_access"), TEXT("set_function_metadata")
	};
	for (const TCHAR* Cmd : Candidates)
	{
		const TSharedRef<FJsonObject> Params = MakeShared<FJsonObject>();
		Params->SetStringField(TEXT("path"), Fixture.Path());
		Params->SetStringField(TEXT("functionName"), TEXT("FuncA"));
		Params->SetBoolField(TEXT("pure"), true);
		Params->SetBoolField(TEXT("const"), true);

		const FDispatch Outcome = Call(Cmd, Params);
		AddInfo(FString::Printf(TEXT("%s -> ok=%d error=%s"), Cmd, Outcome.bOk ? 1 : 0, *Outcome.Error));
		TestFalse(*FString::Printf(TEXT("%s is not a command"), Cmd), Outcome.bOk);
	}

	TestFalse(TEXT("the function is still impure"), EntryIsPure(Func));
	TestFalse(TEXT("the function is still non-const"), EntryIsConst(Func));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FK2ProbeRenameEventTest,
	"K2Workbench.Probe.NoRenameEventCommand",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FK2ProbeRenameEventTest::RunTest(const FString& Parameters)
{
	FFixture Fixture;
	if (!TestTrue(TEXT("built and saved a fixture"), BuildSaved(Fixture, TEXT("RenameEvent"), TEXT("FuncA"))))
	{
		return false;
	}
	const TSharedRef<FJsonObject> Params = MakeShared<FJsonObject>();
	Params->SetStringField(TEXT("path"), Fixture.Path());
	Params->SetStringField(TEXT("eventName"), TEXT("OnThing"));
	Params->SetStringField(TEXT("newName"), TEXT("OnOther"));
	const FDispatch Outcome = Call(TEXT("rename_event"), Params);
	AddInfo(FString::Printf(TEXT("rename_event -> ok=%d error=%s"), Outcome.bOk ? 1 : 0, *Outcome.Error));
	TestFalse(TEXT("rename_event is not a command"), Outcome.bOk);
	TestTrue(TEXT("the refusal is unknown_cmd"), Outcome.Error.Contains(TEXT("unknown_cmd")));
	return true;
}

// --- create_function: does it take a pure/const flag? -------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FK2ProbeCreateFunctionTest,
	"K2Workbench.Probe.CreateFunctionIgnoresFlags",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FK2ProbeCreateFunctionTest::RunTest(const FString& Parameters)
{
	FFixture Fixture;
	if (!TestTrue(TEXT("built and saved a fixture"), BuildSaved(Fixture, TEXT("CreateFn"), TEXT("FuncA"))))
	{
		return false;
	}
	const TSharedRef<FJsonObject> Params = MakeShared<FJsonObject>();
	Params->SetStringField(TEXT("path"), Fixture.Path());
	Params->SetStringField(TEXT("functionName"), TEXT("MakePure"));
	Params->SetBoolField(TEXT("pure"), true);
	Params->SetBoolField(TEXT("const"), true);

	const FDispatch Outcome = Call(TEXT("create_function"), Params);
	AddInfo(FString::Printf(TEXT("create_function pure,const -> ok=%d error=%s"), Outcome.bOk ? 1 : 0, *Outcome.Error));
	TestTrue(*FString::Printf(TEXT("create_function succeeded (%s)"), *Outcome.Error), Outcome.bOk);

	UEdGraph* Made = Fixture.FindFunction(TEXT("MakePure"));
	if (TestNotNull(TEXT("the function graph was created"), Made))
	{
		TestFalse(TEXT("create_function did not make it pure"), EntryIsPure(Made));
		TestFalse(TEXT("create_function did not make it const"), EntryIsConst(Made));
	}
	return true;
}

// --- extract-to-function: the only path in K2 that writes FUNC_BlueprintPure --------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FK2ProbeExtractPureTest,
	"K2Workbench.Probe.ExtractMakesPureNotConst",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FK2ProbeExtractPureTest::RunTest(const FString& Parameters)
{
	FFixture Fixture;
	if (!TestTrue(TEXT("built and saved a fixture"), BuildSaved(Fixture, TEXT("ExtractPure"), TEXT("FuncA"))))
	{
		return false;
	}

	// A lone member-variable Get in the event graph: one output, no exec. That is exactly the
	// "pure selection with an output" the refactor accepts for extraction into a function.
	UEdGraph* EventGraph = nullptr;
	for (UEdGraph* Graph : Fixture.Blueprint->UbergraphPages)
	{
		if (Graph && Graph->GetName() == TEXT("EventGraph"))
		{
			EventGraph = Graph;
		}
	}
	if (!TestNotNull(TEXT("the event graph exists"), EventGraph))
	{
		return false;
	}

	UK2Node_VariableGet* Get = NewObject<UK2Node_VariableGet>(EventGraph);
	Get->CreateNewGuid();
	EventGraph->AddNode(Get, /*bFromUI=*/false, /*bSelectNewNode=*/false);
	Get->VariableReference.SetSelfMember(TEXT("Flag"));
	Get->AllocateDefaultPins();

	// The refactor only counts a boundary port where a link crosses the selection, so the selected
	// Get has to feed something that stays outside: a Set of the same member.
	UK2Node_VariableSet* Set = NewObject<UK2Node_VariableSet>(EventGraph);
	Set->CreateNewGuid();
	EventGraph->AddNode(Set, /*bFromUI=*/false, /*bSelectNewNode=*/false);
	Set->VariableReference.SetSelfMember(TEXT("Flag"));
	Set->AllocateDefaultPins();
	const UEdGraphSchema_K2* Schema = GetDefault<UEdGraphSchema_K2>();
	UEdGraphPin* GetOut = Get->FindPin(TEXT("Flag"), EGPD_Output);
	UEdGraphPin* SetIn = Set->FindPin(TEXT("Flag"), EGPD_Input);
	if (!TestNotNull(TEXT("the Get's value pin exists"), GetOut) ||
		!TestNotNull(TEXT("the Set's value pin exists"), SetIn) ||
		!TestTrue(TEXT("the Get feeds the Set"), Schema->TryCreateConnection(GetOut, SetIn)))
	{
		return false;
	}

	Fixture.Compile();
	TestTrue(TEXT("the fixture re-saved after adding the node"), Fixture.Save());

	const TSharedRef<FJsonObject> Params = MakeShared<FJsonObject>();
	Params->SetStringField(TEXT("path"), Fixture.Path());
	Params->SetStringField(TEXT("action"), TEXT("extract"));
	Params->SetStringField(TEXT("graph"), TEXT("EventGraph"));
	Params->SetStringField(TEXT("kind"), TEXT("function"));
	Params->SetStringField(TEXT("newName"), TEXT("Extracted"));
	Params->SetBoolField(TEXT("preview"), false);
	TArray<TSharedPtr<FJsonValue>> Nodes;
	Nodes.Add(MakeShared<FJsonValueString>(Get->NodeGuid.ToString(EGuidFormats::Digits)));
	Params->SetArrayField(TEXT("nodes"), Nodes);

	const FDispatch Outcome = Call(TEXT("k2_blueprint_refactor"), Params);
	AddInfo(FString::Printf(TEXT("refactor extract(function) -> ok=%d error=%s"), Outcome.bOk ? 1 : 0, *Outcome.Error));
	TestTrue(*FString::Printf(TEXT("extract succeeded (%s)"), *Outcome.Error), Outcome.bOk);

	UEdGraph* Made = Fixture.FindFunction(TEXT("Extracted"));
	if (TestNotNull(TEXT("extract created the function graph"), Made))
	{
		TestTrue(TEXT("extract made the new function pure"), EntryIsPure(Made));
		TestFalse(TEXT("extract does NOT make it const"), EntryIsConst(Made));
	}
	return true;
}

// --- control: the variable-details path really mutates the asset --------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FK2ProbeControlTest,
	"K2Workbench.Probe.VariableDetailsWorks",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FK2ProbeControlTest::RunTest(const FString& Parameters)
{
	FFixture Fixture;
	if (!TestTrue(TEXT("built and saved a fixture"), BuildSaved(Fixture, TEXT("Control"), TEXT("FuncA"))))
	{
		return false;
	}
	TestFalse(TEXT("Flag starts writable"), MemberReadOnly(Fixture.Blueprint, TEXT("Flag")));

	const TSharedRef<FJsonObject> Params = MakeShared<FJsonObject>();
	Params->SetStringField(TEXT("path"), Fixture.Path());
	Params->SetStringField(TEXT("variableName"), TEXT("Flag"));
	Params->SetBoolField(TEXT("blueprintReadOnly"), true);

	const FDispatch Outcome = Call(TEXT("set_variable_details"), Params);
	AddInfo(FString::Printf(TEXT("set_variable_details blueprintReadOnly -> ok=%d error=%s"), Outcome.bOk ? 1 : 0, *Outcome.Error));
	TestTrue(*FString::Printf(TEXT("set_variable_details succeeded (%s)"), *Outcome.Error), Outcome.bOk);
	TestTrue(TEXT("the member variable is now Blueprint Read Only"), MemberReadOnly(Fixture.Blueprint, TEXT("Flag")));
	return true;
}

#endif  // WITH_DEV_AUTOMATION_TESTS
