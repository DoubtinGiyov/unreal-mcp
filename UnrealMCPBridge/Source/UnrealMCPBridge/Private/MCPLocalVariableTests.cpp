// Behavioural tests for the function-local variable commands.
//
// These exist because nothing in the repo exercised what add/list/rename/remove_local_variable
// actually DO. The offline Node gates only check that the tools are registered, named and wrapped
// in a transaction - rename_local_variable could rebind the wrong graph entirely and every one of
// them would stay green. The behaviour lives here, in C++, against real UEdGraph / UK2Node objects,
// so it can only be tested inside the engine. Run headless with scripts/New-TestProject.ps1.
//
// The three rename cases (CollapsedSubgraph, DoesNotTouchOtherFunction, ReportsSuccess) are the
// regressions behind commits 35376dc1, 86296be0 and d5a4735b.

#if WITH_DEV_AUTOMATION_TESTS

#include "MCPCommandHandler.h"

#include "Dom/JsonObject.h"
#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "GameFramework/Actor.h"
#include "K2Node_Composite.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_Variable.h"
#include "K2Node_VariableGet.h"
#include "K2Node_VariableSet.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/CompilerResultsLog.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/AutomationTest.h"
#include "Misc/Guid.h"
#include "UObject/Package.h"
#include "UObject/UnrealType.h"

namespace MCPLocalTests
{
	/** One request through the bridge's own public entry point, exactly as the TCP server calls it. */
	TSharedRef<FJsonObject> Call(const TCHAR* Cmd, const TSharedRef<FJsonObject>& Params)
	{
		TSharedRef<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("cmd"), Cmd);
		Request->SetObjectField(TEXT("params"), Params);
		return FMCPCommandHandler::Dispatch(Request);
	}

	/** True when the call reported ok; otherwise OutError carries the bridge's message. */
	bool CallOk(const TCHAR* Cmd, const TSharedRef<FJsonObject>& Params, FString& OutError)
	{
		const TSharedRef<FJsonObject> Response = Call(Cmd, Params);
		Response->TryGetStringField(TEXT("error"), OutError);
		return Response->GetBoolField(TEXT("ok"));
	}

	/** The "result" object of an ok response, or an empty object. */
	TSharedPtr<FJsonObject> ResultOf(const TSharedRef<FJsonObject>& Response)
	{
		const TSharedPtr<FJsonObject>* Result = nullptr;
		return Response->TryGetObjectField(TEXT("result"), Result) ? *Result : MakeShared<FJsonObject>();
	}

	/**
	 * A Blueprint under /Game that the test owns.
	 *
	 * /Game and not a transient package: LoadBlueprintByPath resolves the path through
	 * StaticLoadObject, which only finds an in-memory object when it sits at a real package path.
	 * The dirty flag is cleared so a run never leaves the asset on disk.
	 */
	struct FScopedBlueprint
	{
		UPackage* Package = nullptr;
		UBlueprint* Blueprint = nullptr;
		FString Path;

		bool Create(const FString& Label)
		{
			const FString Name = FString::Printf(
				TEXT("MCPLocal_%s_%s"), *Label, *FGuid::NewGuid().ToString(EGuidFormats::Digits));
			Package = CreatePackage(*(TEXT("/Game/MCPAutomation/") + Name));
			if (!Package)
			{
				return false;
			}
			Blueprint = FKismetEditorUtilities::CreateBlueprint(
				AActor::StaticClass(), Package, FName(*Name), BPTYPE_Normal,
				UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass());
			if (!Blueprint)
			{
				return false;
			}
			Path = Blueprint->GetPathName();
			return true;
		}

		UEdGraph* AddFunction(const FString& FunctionName)
		{
			UEdGraph* Graph = FBlueprintEditorUtils::CreateNewGraph(
				Blueprint, FName(*FunctionName), UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
			FBlueprintEditorUtils::AddFunctionGraph<UClass>(Blueprint, Graph, /*bIsUserCreated=*/true, nullptr);
			return Graph;
		}

		void Compile()
		{
			FCompilerResultsLog Log;
			FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::None, &Log);
		}

		~FScopedBlueprint()
		{
			if (Package)
			{
				Package->SetDirtyFlag(false);
			}
		}
	};

	UEdGraph* FindGraph(UBlueprint* Blueprint, const FString& Name)
	{
		TArray<UEdGraph*> Graphs;
		Blueprint->GetAllGraphs(Graphs);
		for (UEdGraph* Graph : Graphs)
		{
			if (Graph && Graph->GetName() == Name)
			{
				return Graph;
			}
		}
		return nullptr;
	}

	/** The compiled UFunction a function graph's locals are scoped to (the skeleton class member). */
	UFunction* LocalScope(UBlueprint* Blueprint, UEdGraph* FunctionGraph)
	{
		return (Blueprint->SkeletonGeneratedClass && FunctionGraph)
			? FindUField<UFunction>(Blueprint->SkeletonGeneratedClass, FunctionGraph->GetFName())
			: nullptr;
	}

	/** How many get/set nodes in this graph (top level only) read or write this name. */
	int32 CountVariableNodes(UEdGraph* Graph, const FName& Name)
	{
		int32 Count = 0;
		if (Graph)
		{
			for (UEdGraphNode* Node : Graph->Nodes)
			{
				if (UK2Node_Variable* VarNode = Cast<UK2Node_Variable>(Node))
				{
					if (VarNode->GetVarName() == Name)
					{
						++Count;
					}
				}
			}
		}
		return Count;
	}

	TSharedRef<FJsonObject> ParamsWithPath(const FString& Path)
	{
		TSharedRef<FJsonObject> Params = MakeShared<FJsonObject>();
		Params->SetStringField(TEXT("path"), Path);
		return Params;
	}

	bool AddLocal(const FString& Path, const FString& Function, const FString& Variable, const FString& Type, FString& OutError)
	{
		TSharedRef<FJsonObject> Params = ParamsWithPath(Path);
		Params->SetStringField(TEXT("functionName"), Function);
		Params->SetStringField(TEXT("variableName"), Variable);
		Params->SetStringField(TEXT("type"), Type);
		return CallOk(TEXT("add_local_variable"), Params, OutError);
	}

	bool AddVariableNode(const FString& Path, const FString& GraphName, const FString& Function, const FString& Variable, bool bSet, FString& OutError)
	{
		TSharedRef<FJsonObject> Params = ParamsWithPath(Path);
		Params->SetStringField(TEXT("graphName"), GraphName);
		Params->SetStringField(TEXT("nodeType"), bSet ? TEXT("VariableSet") : TEXT("VariableGet"));
		Params->SetStringField(TEXT("variableName"), Variable);
		Params->SetStringField(TEXT("functionName"), Function);
		return CallOk(TEXT("add_node"), Params, OutError);
	}

	bool RenameLocal(const FString& Path, const FString& Function, const FString& From, const FString& To, FString& OutError)
	{
		TSharedRef<FJsonObject> Params = ParamsWithPath(Path);
		Params->SetStringField(TEXT("functionName"), Function);
		Params->SetStringField(TEXT("variableName"), From);
		Params->SetStringField(TEXT("newName"), To);
		return CallOk(TEXT("rename_local_variable"), Params, OutError);
	}

	/** True when list_local_variables reports this name as a local of this function. */
	bool ListHas(const FString& Path, const FString& Function, const FString& Variable, FString* OutType = nullptr)
	{
		TSharedRef<FJsonObject> Params = ParamsWithPath(Path);
		Params->SetStringField(TEXT("functionName"), Function);
		const TSharedRef<FJsonObject> Response = Call(TEXT("list_local_variables"), Params);
		if (!Response->GetBoolField(TEXT("ok")))
		{
			return false;
		}
		const TArray<TSharedPtr<FJsonValue>>* Variables = nullptr;
		if (!ResultOf(Response)->TryGetArrayField(TEXT("variables"), Variables))
		{
			return false;
		}
		for (const TSharedPtr<FJsonValue>& Entry : *Variables)
		{
			const TSharedPtr<FJsonObject>* Item = nullptr;
			FString Name;
			if (Entry->TryGetObject(Item) && (*Item)->TryGetStringField(TEXT("variable"), Name) && Name == Variable)
			{
				if (OutType)
				{
					(*Item)->TryGetStringField(TEXT("type"), *OutType);
				}
				return true;
			}
		}
		return false;
	}

	/**
	 * Place a collapsed subgraph (a K2Node_Composite) inside Func and put a local-variable Get node
	 * inside its bound graph. Returns the bound graph.
	 *
	 * This is the shape commit 35376dc1 fixed: the engine's own rename never visits a bound graph,
	 * so a node here kept the old name and the Blueprint stopped compiling.
	 */
	UEdGraph* AddCollapsedSubgraphWithLocalGet(UBlueprint* Blueprint, UEdGraph* Func, const FString& Local)
	{
		UK2Node_Composite* Composite = NewObject<UK2Node_Composite>(Func);
		Composite->CreateNewGuid();
		Func->AddNode(Composite, /*bFromUI=*/false, /*bSelectNewNode=*/false);
		Composite->PostPlacedNewNode();  // creates BoundGraph and registers it in Func->SubGraphs
		Composite->AllocateDefaultPins();

		UEdGraph* Bound = Composite->BoundGraph;
		UFunction* Scope = LocalScope(Blueprint, Func);
		const FGuid Guid = FBlueprintEditorUtils::FindLocalVariableGuidByName(Blueprint, Scope, FName(*Local));
		UK2Node_VariableGet* Get = NewObject<UK2Node_VariableGet>(Bound);
		Get->CreateNewGuid();
		Bound->AddNode(Get, /*bFromUI=*/false, /*bSelectNewNode=*/false);
		Get->VariableReference.SetLocalMember(FName(*Local), Scope, Guid);
		Get->AllocateDefaultPins();
		return Bound;
	}
}

using namespace MCPLocalTests;

// --- A: add -> list ---------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMCPLocalAddListTest,
	"UnrealMCPBridge.Blueprint.LocalVariables.AddAndList",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMCPLocalAddListTest::RunTest(const FString& Parameters)
{
	FScopedBlueprint Fixture;
	if (!TestTrue(TEXT("created a disposable Blueprint"), Fixture.Create(TEXT("AddList"))))
	{
		return false;
	}
	Fixture.AddFunction(TEXT("FuncA"));
	Fixture.AddFunction(TEXT("FuncB"));
	Fixture.Compile();

	FString Error;
	TestTrue(*FString::Printf(TEXT("add_local_variable succeeded (%s)"), *Error),
		AddLocal(Fixture.Path, TEXT("FuncA"), TEXT("Count"), TEXT("int"), Error));

	FString Type;
	TestTrue(TEXT("list sees the new local on its function"), ListHas(Fixture.Path, TEXT("FuncA"), TEXT("Count"), &Type));
	TestEqual(TEXT("the reported type round-trips"), Type, FString(TEXT("int")));
	TestFalse(TEXT("the local is not attributed to another function"), ListHas(Fixture.Path, TEXT("FuncB"), TEXT("Count")));
	return true;
}

// --- B: rename rebinds get/set in the same graph -----------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMCPLocalRenameRebindsTest,
	"UnrealMCPBridge.Blueprint.LocalVariables.RenameRebindsNodes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMCPLocalRenameRebindsTest::RunTest(const FString& Parameters)
{
	FScopedBlueprint Fixture;
	if (!TestTrue(TEXT("created a disposable Blueprint"), Fixture.Create(TEXT("Rename"))))
	{
		return false;
	}
	UEdGraph* Func = Fixture.AddFunction(TEXT("FuncA"));
	Fixture.Compile();

	FString Error;
	TestTrue(TEXT("added the local"), AddLocal(Fixture.Path, TEXT("FuncA"), TEXT("Old"), TEXT("int"), Error));
	TestTrue(*FString::Printf(TEXT("placed a get node (%s)"), *Error),
		AddVariableNode(Fixture.Path, TEXT("FuncA"), TEXT("FuncA"), TEXT("Old"), false, Error));
	TestTrue(*FString::Printf(TEXT("placed a set node (%s)"), *Error),
		AddVariableNode(Fixture.Path, TEXT("FuncA"), TEXT("FuncA"), TEXT("Old"), true, Error));
	TestEqual(TEXT("two nodes bind the local before the rename"), CountVariableNodes(Func, TEXT("Old")), 2);

	TestTrue(*FString::Printf(TEXT("rename succeeded (%s)"), *Error),
		RenameLocal(Fixture.Path, TEXT("FuncA"), TEXT("Old"), TEXT("New"), Error));

	TestEqual(TEXT("both nodes now bind the new name"), CountVariableNodes(Func, TEXT("New")), 2);
	TestEqual(TEXT("no node still binds the old name"), CountVariableNodes(Func, TEXT("Old")), 0);
	TestTrue(TEXT("the declaration is the new name"), ListHas(Fixture.Path, TEXT("FuncA"), TEXT("New")));
	TestFalse(TEXT("the declaration is no longer the old name"), ListHas(Fixture.Path, TEXT("FuncA"), TEXT("Old")));
	return true;
}

// --- C: rename rebinds inside a collapsed subgraph (35376dc1) -----------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMCPLocalRenameSubgraphTest,
	"UnrealMCPBridge.Blueprint.LocalVariables.RenameRebindsCollapsedSubgraph",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMCPLocalRenameSubgraphTest::RunTest(const FString& Parameters)
{
	FScopedBlueprint Fixture;
	if (!TestTrue(TEXT("created a disposable Blueprint"), Fixture.Create(TEXT("Subgraph"))))
	{
		return false;
	}
	UEdGraph* Func = Fixture.AddFunction(TEXT("FuncA"));
	Fixture.Compile();

	FString Error;
	TestTrue(TEXT("added the local"), AddLocal(Fixture.Path, TEXT("FuncA"), TEXT("Old"), TEXT("int"), Error));

	UEdGraph* Bound = AddCollapsedSubgraphWithLocalGet(Fixture.Blueprint, Func, TEXT("Old"));
	if (!TestNotNull(TEXT("the composite created a bound graph"), Bound))
	{
		return false;
	}
	TestEqual(TEXT("the subgraph node binds the old name before the rename"), CountVariableNodes(Bound, TEXT("Old")), 1);

	TestTrue(*FString::Printf(TEXT("rename succeeded (%s)"), *Error),
		RenameLocal(Fixture.Path, TEXT("FuncA"), TEXT("Old"), TEXT("New"), Error));

	TestEqual(TEXT("the node inside the collapsed subgraph was rebound"), CountVariableNodes(Bound, TEXT("New")), 1);
	TestEqual(TEXT("nothing in the subgraph still binds the old name"), CountVariableNodes(Bound, TEXT("Old")), 0);
	return true;
}

// --- D: rename must not touch a same-named local in another function (86296be0) ------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMCPLocalRenameIsolationTest,
	"UnrealMCPBridge.Blueprint.LocalVariables.RenameDoesNotTouchOtherFunction",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMCPLocalRenameIsolationTest::RunTest(const FString& Parameters)
{
	FScopedBlueprint Fixture;
	if (!TestTrue(TEXT("created a disposable Blueprint"), Fixture.Create(TEXT("Isolation"))))
	{
		return false;
	}
	UEdGraph* FuncA = Fixture.AddFunction(TEXT("FuncA"));
	UEdGraph* FuncB = Fixture.AddFunction(TEXT("FuncB"));
	Fixture.Compile();

	FString Error;
	TestTrue(TEXT("added FuncA's local"), AddLocal(Fixture.Path, TEXT("FuncA"), TEXT("Shared"), TEXT("int"), Error));
	TestTrue(TEXT("added FuncB's local"), AddLocal(Fixture.Path, TEXT("FuncB"), TEXT("Shared"), TEXT("int"), Error));
	TestTrue(*FString::Printf(TEXT("placed FuncB's get node (%s)"), *Error),
		AddVariableNode(Fixture.Path, TEXT("FuncB"), TEXT("FuncB"), TEXT("Shared"), false, Error));

	TestTrue(*FString::Printf(TEXT("rename succeeded (%s)"), *Error),
		RenameLocal(Fixture.Path, TEXT("FuncA"), TEXT("Shared"), TEXT("Renamed"), Error));

	TestEqual(TEXT("FuncB's node still binds Shared"), CountVariableNodes(FuncB, TEXT("Shared")), 1);
	TestEqual(TEXT("FuncB's node was not rebound to FuncA's new name"), CountVariableNodes(FuncB, TEXT("Renamed")), 0);
	TestTrue(TEXT("FuncB still declares its own Shared"), ListHas(Fixture.Path, TEXT("FuncB"), TEXT("Shared")));
	TestTrue(TEXT("FuncA's local is now Renamed"), ListHas(Fixture.Path, TEXT("FuncA"), TEXT("Renamed")));
	return true;
}

// --- E: rename reports success through the graph, not the stale UFunction (d5a4735b) -------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMCPLocalRenameReportsSuccessTest,
	"UnrealMCPBridge.Blueprint.LocalVariables.RenameReportsSuccess",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMCPLocalRenameReportsSuccessTest::RunTest(const FString& Parameters)
{
	FScopedBlueprint Fixture;
	if (!TestTrue(TEXT("created a disposable Blueprint"), Fixture.Create(TEXT("Reports"))))
	{
		return false;
	}
	Fixture.AddFunction(TEXT("FuncA"));
	Fixture.Compile();

	FString Error;
	TestTrue(TEXT("added the local"), AddLocal(Fixture.Path, TEXT("FuncA"), TEXT("Old"), TEXT("int"), Error));

	// The stale-scope bug reported rename_failed for a rename that HAD happened, because it looked
	// the moved declaration up through the regenerated UFunction. The graph lookup must report ok.
	TestTrue(*FString::Printf(TEXT("rename reports ok rather than rename_failed (%s)"), *Error),
		RenameLocal(Fixture.Path, TEXT("FuncA"), TEXT("Old"), TEXT("New"), Error));
	TestTrue(TEXT("the declaration actually moved"), ListHas(Fixture.Path, TEXT("FuncA"), TEXT("New")));
	return true;
}

// --- F: remove ---------------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMCPLocalRemoveTest,
	"UnrealMCPBridge.Blueprint.LocalVariables.Remove",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMCPLocalRemoveTest::RunTest(const FString& Parameters)
{
	FScopedBlueprint Fixture;
	if (!TestTrue(TEXT("created a disposable Blueprint"), Fixture.Create(TEXT("Remove"))))
	{
		return false;
	}
	UEdGraph* Func = Fixture.AddFunction(TEXT("FuncA"));
	Fixture.Compile();

	FString Error;
	TestTrue(TEXT("added the local"), AddLocal(Fixture.Path, TEXT("FuncA"), TEXT("Old"), TEXT("int"), Error));
	TestTrue(TEXT("placed a get node"), AddVariableNode(Fixture.Path, TEXT("FuncA"), TEXT("FuncA"), TEXT("Old"), false, Error));

	// A local still read by a node is refused without force: removing it deletes the node too.
	{
		TSharedRef<FJsonObject> Params = ParamsWithPath(Fixture.Path);
		Params->SetStringField(TEXT("functionName"), TEXT("FuncA"));
		Params->SetStringField(TEXT("variableName"), TEXT("Old"));
		FString Refusal;
		TestFalse(TEXT("removal is refused while a node uses it"), CallOk(TEXT("remove_local_variable"), Params, Refusal));
		TestTrue(TEXT("the refusal names the in-use reason"), Refusal.Contains(TEXT("variable_in_use")));
	}

	{
		TSharedRef<FJsonObject> Params = ParamsWithPath(Fixture.Path);
		Params->SetStringField(TEXT("functionName"), TEXT("FuncA"));
		Params->SetStringField(TEXT("variableName"), TEXT("Old"));
		Params->SetBoolField(TEXT("force"), true);
		FString ForceError;
		TestTrue(*FString::Printf(TEXT("forced removal succeeded (%s)"), *ForceError),
			CallOk(TEXT("remove_local_variable"), Params, ForceError));
	}

	TestFalse(TEXT("the declaration is gone"), ListHas(Fixture.Path, TEXT("FuncA"), TEXT("Old")));
	return true;
}

// --- G: rename onto an occupied name is refused -------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMCPLocalRenameCollisionTest,
	"UnrealMCPBridge.Blueprint.LocalVariables.RenameCollisionRefused",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMCPLocalRenameCollisionTest::RunTest(const FString& Parameters)
{
	FScopedBlueprint Fixture;
	if (!TestTrue(TEXT("created a disposable Blueprint"), Fixture.Create(TEXT("Collision"))))
	{
		return false;
	}
	Fixture.AddFunction(TEXT("FuncA"));
	Fixture.Compile();

	FString Error;
	TestTrue(TEXT("added Old"), AddLocal(Fixture.Path, TEXT("FuncA"), TEXT("Old"), TEXT("int"), Error));
	TestTrue(TEXT("added New"), AddLocal(Fixture.Path, TEXT("FuncA"), TEXT("New"), TEXT("int"), Error));

	{
		TSharedRef<FJsonObject> Params = ParamsWithPath(Fixture.Path);
		Params->SetStringField(TEXT("functionName"), TEXT("FuncA"));
		Params->SetStringField(TEXT("variableName"), TEXT("Old"));
		Params->SetStringField(TEXT("newName"), TEXT("New"));
		FString Refusal;
		TestFalse(TEXT("renaming onto an occupied name is refused"), CallOk(TEXT("rename_local_variable"), Params, Refusal));
	}

	TestTrue(TEXT("Old is untouched"), ListHas(Fixture.Path, TEXT("FuncA"), TEXT("Old")));
	TestTrue(TEXT("New is untouched"), ListHas(Fixture.Path, TEXT("FuncA"), TEXT("New")));
	return true;
}

#endif  // WITH_DEV_AUTOMATION_TESTS
