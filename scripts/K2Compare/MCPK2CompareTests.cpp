// Phase 2: the same local-variable fixtures as MCPLocalVariableTests.cpp, but the rename goes
// through K2-Workbench's patch DSL (UK2WorkbenchAssetLibrary::ExecuteBlueprintPatch) instead of
// the UnrealMCPBridge commands. Both implementations are then checked against the identical
// invariants, so the two can be compared on the same graph shapes.
//
// Unlike Phase 1, K2's PreparePatch only accepts a clean, on-disk Blueprint, so the fixture is
// saved to <Project>/Content before the patch runs. The asset is unique per run and lives in a
// throwaway project, so nothing is left behind on any real project.
//
// This file is not part of either plugin. scripts/New-TestProject.ps1 copies it into the game
// module of the disposable project it creates (with -Plugins UnrealMCPBridge,K2Workbench).

#if WITH_DEV_AUTOMATION_TESTS

#include "K2WorkbenchAssetLibrary.h"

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
#include "Misc/DateTime.h"
#include "Misc/Guid.h"
#include "Misc/PackageName.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"

namespace MCPK2Compare
{
	/** Everything a run touches is unique, so repeated headless runs never collide. */
	const TCHAR* FixtureRoot = TEXT("/Game/MCPK2Automation/");

	struct FScopedBlueprint
	{
		UPackage* Package = nullptr;
		UBlueprint* Blueprint = nullptr;

		bool Create(const FString& Label)
		{
			const FString Name = FString::Printf(
				TEXT("MCPK2_%s_%s"), *Label, *FGuid::NewGuid().ToString(EGuidFormats::Digits));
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

		/** Add a local (int) and return its GUID, or an invalid GUID on failure. */
		FGuid AddLocal(UEdGraph* Function, const FString& Name)
		{
			FEdGraphPinType Type;
			Type.PinCategory = UEdGraphSchema_K2::PC_Int;
			if (!FBlueprintEditorUtils::AddLocalVariable(Blueprint, Function, FName(*Name), Type))
			{
				return FGuid();
			}
			TArray<UK2Node_FunctionEntry*> Entries;
			Function->GetNodesOfClass(Entries);
			if (Entries.Num() != 1)
			{
				return FGuid();
			}
			const FBPVariableDescription* Variable =
				Entries[0]->LocalVariables.FindByPredicate(
					[&Name](const FBPVariableDescription& V) { return V.VarName == FName(*Name); });
			return Variable ? Variable->VarGuid : FGuid();
		}

		void Compile()
		{
			FCompilerResultsLog Log;
			FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::None, &Log);
		}

		/** K2's PreparePatch requires a clean, saved asset, so the fixture goes to disk. */
		bool Save() const
		{
			const FString Filename = FPackageName::LongPackageNameToFilename(
				Package->GetName(), FPackageName::GetAssetPackageExtension());
			FSavePackageArgs Args;
			Args.TopLevelFlags = RF_Public | RF_Standalone;
			Args.SaveFlags = SAVE_NoError;
			return UPackage::SavePackage(Package, nullptr, *Filename, Args);
		}
	};

	/** A K2 variable node bound to a function-local, addressed the way K2-Workbench addresses them. */
	UK2Node_Variable* AddVariableNode(UEdGraph* Graph, const FString& Scope, const FString& Name, const FGuid& Guid, bool bSet)
	{
		UK2Node_Variable* Node = bSet
			? static_cast<UK2Node_Variable*>(NewObject<UK2Node_VariableSet>(Graph))
			: static_cast<UK2Node_Variable*>(NewObject<UK2Node_VariableGet>(Graph));
		Node->CreateNewGuid();
		Graph->AddNode(Node, /*bFromUI=*/false, /*bSelectNewNode=*/false);
		Node->VariableReference.SetLocalMember(FName(*Name), Scope, Guid);
		Node->AllocateDefaultPins();
		return Node;
	}

	/**
	 * A collapsed subgraph (K2Node_Composite) inside Func, holding a local-variable Get node whose
	 * scope is Func. This is the shape behind commit 35376dc1: the engine's own rename never visits
	 * a bound graph, so a node here keeps the old name and the Blueprint stops compiling.
	 */
	UEdGraph* AddCollapsedSubgraphWithLocalGet(UBlueprint* Blueprint, UEdGraph* Func, const FString& Local, const FGuid& Guid)
	{
		UK2Node_Composite* Composite = NewObject<UK2Node_Composite>(Func);
		Composite->CreateNewGuid();
		Func->AddNode(Composite, /*bFromUI=*/false, /*bSelectNewNode=*/false);
		Composite->PostPlacedNewNode();
		Composite->AllocateDefaultPins();

		UEdGraph* Bound = Composite->BoundGraph;
		AddVariableNode(Bound, Func->GetName(), Local, Guid, /*bSet=*/false);
		return Bound;
	}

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

	/** True when the function's entry node still declares a local of this name. */
	bool EntryHasLocal(UEdGraph* Function, const FString& Name)
	{
		TArray<UK2Node_FunctionEntry*> Entries;
		if (Function)
		{
			Function->GetNodesOfClass(Entries);
		}
		return Entries.Num() == 1 && Entries[0]->LocalVariables.ContainsByPredicate(
			[&Name](const FBPVariableDescription& Variable) { return Variable.VarName == FName(*Name); });
	}

	struct FPatchOutcome
	{
		bool bSuccess = false;
		FString Error;
	};

	FPatchOutcome RunPatch(UBlueprint* Blueprint, const FString& PatchJson)
	{
		FPatchOutcome Outcome;
		// K2 measures the deadline against UTC wall-clock time, not seconds since engine start.
		const double Deadline = FDateTime::UtcNow().ToUnixTimestamp() + 3600.0;
		const FString Result = UK2WorkbenchAssetLibrary::ExecuteBlueprintPatch(
			Blueprint, PatchJson, /*ExpectedRevision=*/TEXT(""), /*bSave=*/true, Deadline, /*PhaseFile=*/TEXT(""));

		TSharedPtr<FJsonObject> Object;
		const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Result);
		if (FJsonSerializer::Deserialize(Reader, Object) && Object.IsValid())
		{
			Object->TryGetBoolField(TEXT("success"), Outcome.bSuccess);
			Object->TryGetStringField(TEXT("error"), Outcome.Error);
		}
		else
		{
			Outcome.Error = TEXT("could not parse the patch result: ") + Result;
		}
		return Outcome;
	}

	FString RenamePatch(const FString& Graph, const FString& From, const FString& To)
	{
		return FString::Printf(TEXT("[[\"%s\",[[\"rename-local\",\"%s\",\"%s\"]]]]"), *Graph, *From, *To);
	}
}

using namespace MCPK2Compare;

// --- B: rename rebinds get/set in the same graph -----------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FK2LocalRenameRebindsTest,
	"K2Workbench.Blueprint.LocalVariables.RenameRebindsNodes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FK2LocalRenameRebindsTest::RunTest(const FString& Parameters)
{
	FScopedBlueprint Fixture;
	if (!TestTrue(TEXT("created a disposable Blueprint"), Fixture.Create(TEXT("Rename"))))
	{
		return false;
	}
	UEdGraph* Func = Fixture.AddFunction(TEXT("FuncA"));
	const FGuid Guid = Fixture.AddLocal(Func, TEXT("Old"));
	TestTrue(TEXT("the local was added"), Guid.IsValid());
	AddVariableNode(Func, TEXT("FuncA"), TEXT("Old"), Guid, /*bSet=*/false);
	AddVariableNode(Func, TEXT("FuncA"), TEXT("Old"), Guid, /*bSet=*/true);
	Fixture.Compile();
	if (!TestTrue(TEXT("the fixture saved to disk"), Fixture.Save()))
	{
		return false;
	}
	TestEqual(TEXT("two nodes bind the local before the rename"), CountVariableNodes(Func, TEXT("Old")), 2);

	const FPatchOutcome Outcome = RunPatch(Fixture.Blueprint, RenamePatch(TEXT("FuncA"), TEXT("Old"), TEXT("New")));
	TestTrue(*FString::Printf(TEXT("rename-local succeeded (%s)"), *Outcome.Error), Outcome.bSuccess);

	TestEqual(TEXT("both nodes now bind the new name"), CountVariableNodes(Func, TEXT("New")), 2);
	TestEqual(TEXT("no node still binds the old name"), CountVariableNodes(Func, TEXT("Old")), 0);
	return true;
}

// --- C: rename rebinds inside a collapsed subgraph (35376dc1) -----------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FK2LocalRenameSubgraphTest,
	"K2Workbench.Blueprint.LocalVariables.RenameRebindsCollapsedSubgraph",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FK2LocalRenameSubgraphTest::RunTest(const FString& Parameters)
{
	FScopedBlueprint Fixture;
	if (!TestTrue(TEXT("created a disposable Blueprint"), Fixture.Create(TEXT("Subgraph"))))
	{
		return false;
	}
	UEdGraph* Func = Fixture.AddFunction(TEXT("FuncA"));
	const FGuid Guid = Fixture.AddLocal(Func, TEXT("Old"));
	TestTrue(TEXT("the local was added"), Guid.IsValid());

	UEdGraph* Bound = AddCollapsedSubgraphWithLocalGet(Fixture.Blueprint, Func, TEXT("Old"), Guid);
	if (!TestNotNull(TEXT("the composite created a bound graph"), Bound))
	{
		return false;
	}
	Fixture.Compile();
	if (!TestTrue(TEXT("the fixture saved to disk"), Fixture.Save()))
	{
		return false;
	}
	TestEqual(TEXT("the subgraph node binds the old name before the rename"), CountVariableNodes(Bound, TEXT("Old")), 1);

	const FPatchOutcome Outcome = RunPatch(Fixture.Blueprint, RenamePatch(TEXT("FuncA"), TEXT("Old"), TEXT("New")));
	TestTrue(*FString::Printf(TEXT("rename-local succeeded (%s)"), *Outcome.Error), Outcome.bSuccess);

	TestEqual(TEXT("the node inside the collapsed subgraph was rebound"), CountVariableNodes(Bound, TEXT("New")), 1);
	TestEqual(TEXT("nothing in the subgraph still binds the old name"), CountVariableNodes(Bound, TEXT("Old")), 0);
	return true;
}

// --- D: rename must not touch a same-named local in another function (86296be0) ------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FK2LocalRenameIsolationTest,
	"K2Workbench.Blueprint.LocalVariables.RenameDoesNotTouchOtherFunction",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FK2LocalRenameIsolationTest::RunTest(const FString& Parameters)
{
	FScopedBlueprint Fixture;
	if (!TestTrue(TEXT("created a disposable Blueprint"), Fixture.Create(TEXT("Isolation"))))
	{
		return false;
	}
	UEdGraph* FuncA = Fixture.AddFunction(TEXT("FuncA"));
	UEdGraph* FuncB = Fixture.AddFunction(TEXT("FuncB"));
	const FGuid GuidA = Fixture.AddLocal(FuncA, TEXT("Shared"));
	const FGuid GuidB = Fixture.AddLocal(FuncB, TEXT("Shared"));
	TestTrue(TEXT("FuncA's local was added"), GuidA.IsValid());
	TestTrue(TEXT("FuncB's local was added"), GuidB.IsValid());
	AddVariableNode(FuncB, TEXT("FuncB"), TEXT("Shared"), GuidB, /*bSet=*/false);
	Fixture.Compile();
	if (!TestTrue(TEXT("the fixture saved to disk"), Fixture.Save()))
	{
		return false;
	}

	const FPatchOutcome Outcome = RunPatch(Fixture.Blueprint, RenamePatch(TEXT("FuncA"), TEXT("Shared"), TEXT("Renamed")));
	TestTrue(*FString::Printf(TEXT("rename-local succeeded (%s)"), *Outcome.Error), Outcome.bSuccess);

	TestEqual(TEXT("FuncB's node still binds Shared"), CountVariableNodes(FuncB, TEXT("Shared")), 1);
	TestEqual(TEXT("FuncB's node was not rebound to FuncA's new name"), CountVariableNodes(FuncB, TEXT("Renamed")), 0);
	return true;
}

// --- E: rename reports success -----------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FK2LocalRenameReportsSuccessTest,
	"K2Workbench.Blueprint.LocalVariables.RenameReportsSuccess",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FK2LocalRenameReportsSuccessTest::RunTest(const FString& Parameters)
{
	FScopedBlueprint Fixture;
	if (!TestTrue(TEXT("created a disposable Blueprint"), Fixture.Create(TEXT("Reports"))))
	{
		return false;
	}
	UEdGraph* Func = Fixture.AddFunction(TEXT("FuncA"));
	const FGuid Guid = Fixture.AddLocal(Func, TEXT("Old"));
	TestTrue(TEXT("the local was added"), Guid.IsValid());
	Fixture.Compile();
	if (!TestTrue(TEXT("the fixture saved to disk"), Fixture.Save()))
	{
		return false;
	}

	const FPatchOutcome Outcome = RunPatch(Fixture.Blueprint, RenamePatch(TEXT("FuncA"), TEXT("Old"), TEXT("New")));
	TestTrue(*FString::Printf(TEXT("rename-local reports success (%s)"), *Outcome.Error), Outcome.bSuccess);

	// The declaration moved: the entry node now declares New and no longer Old.
	TestTrue(TEXT("the declaration is now New"), EntryHasLocal(Func, TEXT("New")));
	TestFalse(TEXT("the declaration is no longer Old"), EntryHasLocal(Func, TEXT("Old")));
	return true;
}

// --- G: rename onto an occupied name is refused -------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FK2LocalRenameCollisionTest,
	"K2Workbench.Blueprint.LocalVariables.RenameCollisionRefused",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FK2LocalRenameCollisionTest::RunTest(const FString& Parameters)
{
	FScopedBlueprint Fixture;
	if (!TestTrue(TEXT("created a disposable Blueprint"), Fixture.Create(TEXT("Collision"))))
	{
		return false;
	}
	UEdGraph* Func = Fixture.AddFunction(TEXT("FuncA"));
	const FGuid OldGuid = Fixture.AddLocal(Func, TEXT("Old"));
	const FGuid NewGuid = Fixture.AddLocal(Func, TEXT("New"));
	TestTrue(TEXT("added Old"), OldGuid.IsValid());
	TestTrue(TEXT("added New"), NewGuid.IsValid());
	Fixture.Compile();
	if (!TestTrue(TEXT("the fixture saved to disk"), Fixture.Save()))
	{
		return false;
	}

	const FPatchOutcome Outcome = RunPatch(Fixture.Blueprint, RenamePatch(TEXT("FuncA"), TEXT("Old"), TEXT("New")));
	TestFalse(TEXT("renaming onto an occupied name is refused"), Outcome.bSuccess);
	TestTrue(TEXT("the refusal explains the collision"), Outcome.Error.Contains(TEXT("already in use")));
	return true;
}

#endif  // WITH_DEV_AUTOMATION_TESTS
