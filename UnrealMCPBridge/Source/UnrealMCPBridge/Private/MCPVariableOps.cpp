// Renaming and removing a Blueprint variable.
//
// The whole authoring surface could add and never take away: add_variable, add_component,
// add_struct_field, create_function all exist, and not one of them has a remove or a rename. A
// person does both in the editor without thinking about it.
//
// The rename is the one that stings. "Rename FireRate to RateOfFire" is the sentence the change
// request routing was built and tested against, quoted in this repo over and over - and it is a
// VARIABLE rename. The asset rename added alongside this is a real gap closed and it is not the
// thing that sentence asks for.
//
// Both go through FBlueprintEditorUtils rather than editing NewVariables directly, because that is
// what updates the GET and SET nodes that read the variable. Renaming the descriptor by hand leaves
// every node in every graph bound to a name that no longer exists: the Blueprint stops compiling,
// and the damage is spread across graphs nobody was looking at.

#include "MCPCommandHandler.h"

#include "MCPResponse.h"

#include "Blueprint/WidgetTree.h"
#include "Components/Widget.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraphSchema_K2.h"
#include "Engine/Blueprint.h"
#include "K2Node_CreateDelegate.h"
#include "K2Node_CustomEvent.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_Variable.h"
#include "K2Node_VariableGet.h"
#include "K2Node_VariableSet.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "ScopedTransaction.h"
#include "UObject/UnrealType.h"
#include "WidgetBlueprint.h"

namespace
{
	/** The error shape the sibling files use; see the note in MCPAssetOps.cpp for why. */
	TSharedRef<FJsonObject> FailVar(const TSharedRef<FJsonObject>& Result, const FString& Code, const FString& Detail)
	{
		return MCPResponse::Fail(Result, Code, Detail);
	}

	/** Is this a variable the Blueprint itself declares, as opposed to one inherited from C++? */
	bool DeclaresVariable(UBlueprint* Blueprint, const FName& Name)
	{
		for (const FBPVariableDescription& Var : Blueprint->NewVariables)
		{
			if (Var.VarName == Name)
			{
				return true;
			}
		}
		return false;
	}

	/**
	 * Every graph node that reads or writes this variable, by graph.
	 *
	 * Counted before anything is removed, because "3 nodes still use it" is the fact that decides
	 * whether removing it is a tidy-up or a breakage, and after the removal it cannot be recovered.
	 */
	int32 CountVariableNodes(UBlueprint* Blueprint, const FName& Name, TArray<FString>& OutGraphs)
	{
		int32 Total = 0;
		TArray<UEdGraph*> Graphs;
		Blueprint->GetAllGraphs(Graphs);
		for (UEdGraph* Graph : Graphs)
		{
			if (!Graph)
			{
				continue;
			}
			int32 InThisGraph = 0;
			for (UEdGraphNode* Node : Graph->Nodes)
			{
				if (UK2Node_Variable* VarNode = Cast<UK2Node_Variable>(Node))
				{
					if (VarNode->GetVarName() == Name)
					{
						++InThisGraph;
					}
				}
			}
			if (InThisGraph > 0)
			{
				Total += InThisGraph;
				OutGraphs.AddUnique(Graph->GetName());
			}
		}
		return Total;
	}

	/**
	 * Confirm the Blueprint declares this variable, or say which ones it does declare.
	 *
	 * Takes an already-loaded Blueprint rather than loading one: LoadBlueprintByPath is a PRIVATE
	 * static on FMCPCommandHandler, so only a member can call it. The handlers below are members and
	 * do the load themselves; this half is the part that does not need the access.
	 */
	bool ConfirmDeclared(UBlueprint* Blueprint, const FString& Name, const TSharedRef<FJsonObject>& Result)
	{
		if (DeclaresVariable(Blueprint, FName(*Name)))
		{
			return true;
		}
		// Naming the ones that do exist, because the commonest cause is a spelling or a case
		// difference and a bare "not found" leaves the caller guessing at their own Blueprint.
		TArray<FString> Names;
		for (const FBPVariableDescription& Var : Blueprint->NewVariables)
		{
			Names.Add(Var.VarName.ToString());
		}
		const FString Known = Names.Num() > 0 ? FString::Join(Names, TEXT(", ")) : FString(TEXT("(none)"));
		FailVar(Result, TEXT("variable_not_found"),
			FString::Printf(
				TEXT("\"%s\" is not a variable this Blueprint declares. It declares: %s. A variable inherited ")
				TEXT("from a C++ parent cannot be renamed or removed here - change it in the parent class."),
				*Name, *Known));
		return false;
	}

	/**
	 * The top level function graph with this name, or nullptr.
	 *
	 * FBlueprintEditorUtils is graph-based rather than name-based, so a caller holding a function name
	 * (the thing a person says out loud) has to turn it into the graph first. GetTopLevelGraph so a
	 * collapsed/child graph resolves to the function it belongs to.
	 */
	UEdGraph* FindFunctionGraph(UBlueprint* Blueprint, const FString& FunctionName)
	{
		TArray<UEdGraph*> Graphs;
		Blueprint->GetAllGraphs(Graphs);
		for (UEdGraph* Graph : Graphs)
		{
			if (Graph && Graph->GetName() == FunctionName)
			{
				return FBlueprintEditorUtils::GetTopLevelGraph(Graph);
			}
		}
		return nullptr;
	}

	/**
	 * The function entry node of a function graph, or nullptr.
	 *
	 * A user-declared function's Const and Pure ticks live as extra flags on this node as well as on
	 * the compiled UFunction, and the editor's own checkbox handlers set both. A macro graph has no
	 * entry node (it opens with a tunnel), which is why callers check for nullptr rather than assume.
	 */
	UK2Node_FunctionEntry* FindFunctionEntry(UEdGraph* Graph)
	{
		if (!Graph)
		{
			return nullptr;
		}
		TArray<UK2Node_FunctionEntry*> Entries;
		Graph->GetNodesOfClass<UK2Node_FunctionEntry>(Entries);
		return Entries.Num() > 0 ? Entries[0] : nullptr;
	}

	/** The access specifier implied by a function flag set, as the word set_function_access accepts back. */
	FString FunctionAccessName(int32 Flags)
	{
		if ((Flags & FUNC_Private) != 0)
		{
			return TEXT("private");
		}
		if ((Flags & FUNC_Protected) != 0)
		{
			return TEXT("protected");
		}
		return TEXT("public");
	}

	/** True when this graph is a function graph, which is the only kind that can own local variables. */
	bool GraphSupportsLocalVariables(UEdGraph* Graph)
	{
		return Graph && Graph->GetSchema() && Graph->GetSchema()->GetGraphType(Graph) == GT_Function;
	}

	/**
	 * The UStruct that scopes a function graph's local variables - the UFunction the graph compiles into.
	 *
	 * Every local-variable API in FBlueprintEditorUtils takes this rather than the graph, and it
	 * resolves it by name (FindScopeGraph compares Graph->GetFName() with InScope->GetFName()), so the
	 * UFunction is the thing. It lives on the skeleton class and is named exactly after the graph; if
	 * the Blueprint has never compiled there is no skeleton and the local variables cannot be reached.
	 */
	UFunction* ResolveLocalScope(UBlueprint* Blueprint, UEdGraph* FunctionGraph)
	{
		if (!FunctionGraph || !Blueprint->SkeletonGeneratedClass)
		{
			return nullptr;
		}
		return FindUField<UFunction>(Blueprint->SkeletonGeneratedClass, FunctionGraph->GetFName());
	}

	/** Every function graph name, so a not-found error can say what does exist. */
	FString FunctionGraphNames(UBlueprint* Blueprint)
	{
		TArray<FString> Names;
		TArray<UEdGraph*> Graphs;
		Blueprint->GetAllGraphs(Graphs);
		for (UEdGraph* Graph : Graphs)
		{
			if (GraphSupportsLocalVariables(Graph))
			{
				Names.Add(Graph->GetName());
			}
		}
		return Names.Num() > 0 ? FString::Join(Names, TEXT(", ")) : FString(TEXT("(no function graphs)"));
	}

	/** The type of a local variable as the one-line string add_local_variable accepts back. */
	FString LocalVariableTypeToString(const FBPVariableDescription& Var)
	{
		FString Type = Var.VarType.PinCategory.ToString();
		if (Var.VarType.ContainerType == EPinContainerType::Array)
		{
			Type += TEXT(" (array)");
		}
		else if (Var.VarType.ContainerType == EPinContainerType::Set)
		{
			Type += TEXT(" (set)");
		}
		else if (Var.VarType.ContainerType == EPinContainerType::Map)
		{
			Type += TEXT(" (map)");
		}
		return Type;
	}
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleSetVariableType(const TSharedPtr<FJsonObject>& Params)
{
	TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();

	FString Path, Name, NewType;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path) ||
		!Params->TryGetStringField(TEXT("variableName"), Name) || Name.IsEmpty() ||
		!Params->TryGetStringField(TEXT("type"), NewType) || NewType.IsEmpty())
	{
		return FailVar(Result, TEXT("missing_param"), TEXT("path, variableName and type are all required."));
	}

	FString LoadError;
	UBlueprint* Blueprint = LoadBlueprintByPath(Path, LoadError);
	if (!Blueprint)
	{
		return FailVar(Result, TEXT("blueprint_not_found"), LoadError);
	}

	if (!DeclaresVariable(Blueprint, FName(*Name)))
	{
		return FailVar(Result, TEXT("variable_not_found"),
			FString::Printf(TEXT("This Blueprint declares no variable called \"%s\". Inherited variables cannot be ")
				TEXT("retyped here - retype them where they are declared."), *Name));
	}

	FEdGraphPinType NewPinType;
	FString TypeError;
	if (!ResolvePinType(NewType, NewPinType, TypeError))
	{
		return FailVar(Result, TEXT("bad_type"), TypeError);
	}

	// What it was, so the reply can say what changed rather than just that something did.
	FString OldType;
	for (const FBPVariableDescription& Desc : Blueprint->NewVariables)
	{
		if (Desc.VarName == FName(*Name))
		{
			OldType = Desc.VarType.PinCategory.ToString();
			if (Desc.VarType.ContainerType != EPinContainerType::None)
			{
				OldType += TEXT(" (container)");
			}
			break;
		}
	}

	const FScopedTransaction Transaction(NSLOCTEXT("UnrealMCPBridge", "MCPSetVariableType", "MCP: Change Variable Type"));
	Blueprint->Modify();

	// The engine does the work, including breaking pin links that no longer make sense. Doing it by
	// hand on NewVariables would change the descriptor and leave every Get and Set node still typed
	// the old way - the same half-rename this file's rename command exists to avoid.
	FBlueprintEditorUtils::ChangeMemberVariableType(Blueprint, FName(*Name), NewPinType);
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

	/**
	 * Did it actually change? Asked, rather than assumed.
	 *
	 * This reported `to: <what you asked for>` unconditionally. It is wrong often enough to matter:
	 * ChangeMemberVariableType asks for confirmation when the retype would break existing pin
	 * connections, and since this bridge runs under GIsRunningUnattendedScript that dialog now
	 * returns its conservative default - which DECLINES. So the retype silently does not happen and
	 * the reply says it did.
	 *
	 * Measured: retyping a wired GuideTargetData from BP_ExampleData_C to Actor returned
	 * {"from":"object","to":"object:Actor","compiled":{"errorCount":0}} and the variable was still
	 * BP_ExampleData_C afterwards. Every field in that reply was true except the one that mattered.
	 *
	 * That is the other half of the unattended guard. Suppressing the dialog stops the editor
	 * hanging; without this, it converts a hang into a lie. A command that can be declined has to
	 * look afterwards.
	 */
	bool bActuallyChanged = false;
	for (const FBPVariableDescription& Desc : Blueprint->NewVariables)
	{
		if (Desc.VarName == FName(*Name))
		{
			bActuallyChanged = (Desc.VarType == NewPinType);
			break;
		}
	}

	Result->SetStringField(TEXT("variable"), Name);
	Result->SetStringField(TEXT("from"), OldType);
	Result->SetStringField(TEXT("to"), NewType);
	Result->SetBoolField(TEXT("changed"), bActuallyChanged);
	if (!bActuallyChanged)
	{
		Result->SetStringField(TEXT("warning"),
			FString::Printf(TEXT("%s is STILL its old type - the retype did not take. The engine asks for ")
				TEXT("confirmation when a retype would break existing pin connections, and this bridge runs ")
				TEXT("unattended, so that prompt is declined rather than shown. Disconnect the nodes that use ")
				TEXT("%s first, retype, then rewire - or make the change by hand in the editor."),
				*Name, *Name));
	}
	// Said plainly because it is the whole risk of this command: a retype can leave nodes that were
	// valid before wired to a pin that no longer accepts them, and the compiler is what reports it.
	Result->SetStringField(TEXT("next"),
		TEXT("Compile this Blueprint and check the result. Changing a type breaks connections that no ")
		TEXT("longer typecheck, and those breaks are reported by the compiler rather than by this call."));
	return MCPResponse::Ok(Result);
}

/**
 * Set the access attributes of an existing Blueprint variable.
 *
 * add_variable could name a variable's type, category and replication and nothing afterwards could
 * change whether it is Private, Instance Editable, Read Only, Expose on Spawn or Expose to
 * Cinematics. A person ticks all five in the variable's detail panel without thinking about it, and
 * every one of them had to be set by hand in the editor because the bridge had no command for it.
 * Private is the one that surfaced first: a variable flagged BlueprintPrivate cannot also be exposed
 * on spawn, so a private ExposeOnSpawn is a real contradiction, and it could not be unticked here.
 *
 * Two of the five live in the variable's metadata (BlueprintPrivate, ExposeOnSpawn) and three are
 * PropertyFlags (DisableEditOnInstance, BlueprintReadOnly, Interp). Each setter and each read below
 * mirrors the editor's own checkbox handler in BlueprintDetailsCustomization.cpp, because that file
 * is the definition of what these attributes mean and a guessed flag would look like it worked.
 */
TSharedRef<FJsonObject> FMCPCommandHandler::HandleSetVariableAttributes(const TSharedPtr<FJsonObject>& Params)
{
	TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();

	FString Path, VariableName;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path) ||
		!Params->TryGetStringField(TEXT("variableName"), VariableName) || VariableName.IsEmpty())
	{
		return FailVar(Result, TEXT("missing_param"), TEXT("path and variableName are both required."));
	}

	// Every attribute is optional and three-state on purpose: absent means "leave it as it is", so a
	// caller can change one thing without restating the other four. Reading them all up front is what
	// lets a request that names none of them be refused rather than answered with "ok, nothing to do".
	bool bPrivate = false, bInstanceEditable = false, bReadOnly = false, bExposeOnSpawn = false, bExposeToCinematics = false;
	const bool bHasPrivate = Params->TryGetBoolField(TEXT("private"), bPrivate);
	const bool bHasInstanceEditable = Params->TryGetBoolField(TEXT("instanceEditable"), bInstanceEditable);
	const bool bHasReadOnly = Params->TryGetBoolField(TEXT("readOnly"), bReadOnly);
	const bool bHasExposeOnSpawn = Params->TryGetBoolField(TEXT("exposeOnSpawn"), bExposeOnSpawn);
	const bool bHasExposeToCinematics = Params->TryGetBoolField(TEXT("exposeToCinematics"), bExposeToCinematics);

	if (!bHasPrivate && !bHasInstanceEditable && !bHasReadOnly && !bHasExposeOnSpawn && !bHasExposeToCinematics)
	{
		return FailVar(Result, TEXT("missing_param"),
			TEXT("at least one of private, instanceEditable, readOnly, exposeOnSpawn or exposeToCinematics is ")
			TEXT("required, as a boolean."));
	}

	FString LoadError;
	UBlueprint* Blueprint = LoadBlueprintByPath(Path, LoadError);
	if (!Blueprint)
	{
		return FailVar(Result, TEXT("blueprint_not_found"), LoadError);
	}

	const FName VarFName(*VariableName);
	const int32 VarIndex = FBlueprintEditorUtils::FindNewVariableIndex(Blueprint, VarFName);
	if (VarIndex == INDEX_NONE)
	{
		// Same shape as set_variable_replication: an inherited variable is real and lives one class up,
		// and naming that class is a more useful answer than "not found".
		UClass* ParentClass = Blueprint->ParentClass;
		if (ParentClass && ParentClass->FindPropertyByName(VarFName))
		{
			return FailVar(Result, TEXT("variable_is_inherited"), FString::Printf(
				TEXT("\"%s\" is declared on %s, not on %s, so its attributes have to change there. If %s is ")
				TEXT("itself a Blueprint, call this again with its path."),
				*VariableName, *ParentClass->GetName(), *Blueprint->GetName(), *ParentClass->GetName()));
		}
		TArray<FString> Names;
		for (const FBPVariableDescription& Desc : Blueprint->NewVariables)
		{
			Names.Add(Desc.VarName.ToString());
			if (Names.Num() >= 20)
			{
				break;
			}
		}
		return FailVar(Result, TEXT("variable_not_found"), FString::Printf(
			TEXT("%s declares no \"%s\". It has: %s"),
			*Blueprint->GetName(), *VariableName,
			Names.Num() > 0 ? *FString::Join(Names, TEXT(", ")) : TEXT("(no variables of its own)")));
	}

	FBPVariableDescription& Description = Blueprint->NewVariables[VarIndex];

	// Read every attribute before writing any, so the reply can say what each one was. The reads match
	// the editor's checkbox states exactly: Private and ExposeOnSpawn are the presence of a metadata
	// entry, the other three are PropertyFlags.
	const bool bWasPrivate = Description.HasMetaData(FBlueprintMetadata::MD_Private);
	const bool bWasExposeOnSpawn = Description.HasMetaData(FBlueprintMetadata::MD_ExposeOnSpawn);
	const bool bWasInstanceEditable = (Description.PropertyFlags & CPF_DisableEditOnInstance) == 0;
	const bool bWasReadOnly = (Description.PropertyFlags & CPF_BlueprintReadOnly) != 0;
	const bool bWasExposeToCinematics = (Description.PropertyFlags & CPF_Interp) != 0;

	const FScopedTransaction Transaction(
		NSLOCTEXT("UnrealMCPBridge", "MCPSetVariableAttributes", "MCP: Set Variable Attributes"));
	Blueprint->Modify();

	if (bHasPrivate && bPrivate != bWasPrivate)
	{
		if (bPrivate)
		{
			FBlueprintEditorUtils::SetBlueprintVariableMetaData(Blueprint, VarFName, nullptr, FBlueprintMetadata::MD_Private, TEXT("true"));
		}
		else
		{
			FBlueprintEditorUtils::RemoveBlueprintVariableMetaData(Blueprint, VarFName, nullptr, FBlueprintMetadata::MD_Private);
		}
	}

	if (bHasExposeOnSpawn && bExposeOnSpawn != bWasExposeOnSpawn)
	{
		if (bExposeOnSpawn)
		{
			FBlueprintEditorUtils::SetBlueprintVariableMetaData(Blueprint, VarFName, nullptr, FBlueprintMetadata::MD_ExposeOnSpawn, TEXT("true"));
		}
		else
		{
			FBlueprintEditorUtils::RemoveBlueprintVariableMetaData(Blueprint, VarFName, nullptr, FBlueprintMetadata::MD_ExposeOnSpawn);
		}
	}

	// Instance Editable is the inverse of CPF_DisableEditOnInstance, so the editor's OnEditableChanged
	// passes the negation of the checkbox to SetBlueprintOnlyEditableFlag. Matching that exactly is the
	// point: "make it not instance editable" that left the flag the other way would look like it worked.
	if (bHasInstanceEditable && bInstanceEditable != bWasInstanceEditable)
	{
		FBlueprintEditorUtils::SetBlueprintOnlyEditableFlag(Blueprint, VarFName, !bInstanceEditable);
	}

	if (bHasReadOnly && bReadOnly != bWasReadOnly)
	{
		FBlueprintEditorUtils::SetBlueprintPropertyReadOnlyFlag(Blueprint, VarFName, bReadOnly);
	}

	if (bHasExposeToCinematics && bExposeToCinematics != bWasExposeToCinematics)
	{
		FBlueprintEditorUtils::SetInterpFlag(Blueprint, VarFName, bExposeToCinematics);
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

	// Every requested attribute comes back with what it was and what it now is, not only the ones that
	// changed. A caller asking for "not private" on something already public has to be able to tell that
	// apart from "the flag was wrong and I fixed it", and a bare changed:false does not say which.
	auto MakeChange = [](const bool bFrom, const bool bTo)
	{
		TSharedRef<FJsonObject> Change = MakeShared<FJsonObject>();
		Change->SetBoolField(TEXT("from"), bFrom);
		Change->SetBoolField(TEXT("to"), bTo);
		return Change;
	};

	TSharedRef<FJsonObject> Attributes = MakeShared<FJsonObject>();
	if (bHasPrivate)
	{
		Attributes->SetObjectField(TEXT("private"), MakeChange(bWasPrivate, bPrivate));
	}
	if (bHasInstanceEditable)
	{
		Attributes->SetObjectField(TEXT("instanceEditable"), MakeChange(bWasInstanceEditable, bInstanceEditable));
	}
	if (bHasReadOnly)
	{
		Attributes->SetObjectField(TEXT("readOnly"), MakeChange(bWasReadOnly, bReadOnly));
	}
	if (bHasExposeOnSpawn)
	{
		Attributes->SetObjectField(TEXT("exposeOnSpawn"), MakeChange(bWasExposeOnSpawn, bExposeOnSpawn));
	}
	if (bHasExposeToCinematics)
	{
		Attributes->SetObjectField(TEXT("exposeToCinematics"), MakeChange(bWasExposeToCinematics, bExposeToCinematics));
	}

	const bool bAnyChanged =
		(bHasPrivate && bPrivate != bWasPrivate) ||
		(bHasInstanceEditable && bInstanceEditable != bWasInstanceEditable) ||
		(bHasReadOnly && bReadOnly != bWasReadOnly) ||
		(bHasExposeOnSpawn && bExposeOnSpawn != bWasExposeOnSpawn) ||
		(bHasExposeToCinematics && bExposeToCinematics != bWasExposeToCinematics);

	Result->SetStringField(TEXT("variable"), VariableName);
	Result->SetObjectField(TEXT("attributes"), Attributes);
	Result->SetBoolField(TEXT("changed"), bAnyChanged);
	if (bAnyChanged)
	{
		Result->SetStringField(TEXT("next"),
			TEXT("Compile this Blueprint so the change reaches its generated class, then save it. A property ")
			TEXT("flag is not real on the class until the Blueprint compiles."));
	}
	return MCPResponse::Ok(Result);
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleRenameVariable(const TSharedPtr<FJsonObject>& Params)
{
	TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();

	FString Path, OldName;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path) ||
		!Params->TryGetStringField(TEXT("variableName"), OldName) || OldName.IsEmpty())
	{
		return FailVar(Result, TEXT("missing_param"), TEXT("path and variableName are both required."));
	}

	FString LoadError;
	UBlueprint* Blueprint = LoadBlueprintByPath(Path, LoadError);
	if (!Blueprint)
	{
		return FailVar(Result, TEXT("blueprint_not_found"), LoadError);
	}
	if (!ConfirmDeclared(Blueprint, OldName, Result))
	{
		return MCPResponse::Ok(Result);
	}

	FString NewName;
	if (!Params->TryGetStringField(TEXT("newName"), NewName) || NewName.IsEmpty())
	{
		return FailVar(Result, TEXT("missing_param"), TEXT("newName is required - what the variable should be called."));
	}

	if (NewName == OldName)
	{
		return FailVar(Result, TEXT("no_change"),
			FString::Printf(TEXT("\"%s\" is already its name. Nothing was done."), *OldName));
	}

	if (DeclaresVariable(Blueprint, FName(*NewName)))
	{
		return FailVar(Result, TEXT("name_taken"),
			FString::Printf(
				TEXT("This Blueprint already declares a variable called \"%s\". Nothing has been changed."),
				*NewName));
	}

	TArray<FString> Graphs;
	const int32 Nodes = CountVariableNodes(Blueprint, FName(*OldName), Graphs);

	// This is the whole reason the command exists rather than the caller editing NewVariables: it
	// rebinds every GET and SET node to the new name. Doing it by hand leaves the nodes pointing at a
	// name that is gone, which breaks graphs nobody was looking at.
	// Undoable, like every other edit this bridge makes and like the editor's own rename.
	//
	// The thirty commands in MCPCommandHandler.cpp each open a named transaction; the eight added
	// since did not, so a human watching an agent rename a variable across a dozen nodes could not
	// Ctrl+Z it. Found by reading what Epic's own plugin and other MCP servers do about undo, and
	// noticing this project had the habit everywhere except in its newest code.
	const FScopedTransaction Transaction(NSLOCTEXT("UnrealMCPBridge", "MCPRenameVariable", "MCP: Rename Variable"));
	Blueprint->Modify();

	FBlueprintEditorUtils::RenameMemberVariable(Blueprint, FName(*OldName), FName(*NewName));

	if (DeclaresVariable(Blueprint, FName(*OldName)))
	{
		return FailVar(Result, TEXT("rename_failed"),
			FString::Printf(
				TEXT("The editor did not rename \"%s\". The usual cause is the new name colliding with an ")
				TEXT("inherited property or a reserved word. Nothing has been changed."),
				*OldName));
	}

	Result->SetStringField(TEXT("from"), OldName);
	Result->SetStringField(TEXT("to"), NewName);
	Result->SetNumberField(TEXT("nodesUpdated"), Nodes);
	TArray<TSharedPtr<FJsonValue>> GraphList;
	for (const FString& G : Graphs)
	{
		GraphList.Add(MakeShared<FJsonValueString>(G));
	}
	Result->SetArrayField(TEXT("graphsTouched"), GraphList);
	return MCPResponse::Ok(Result);
}

/**
 * Rename a function, macro or event graph, and keep every RepNotify binding pointing at it.
 *
 * There was no way to rename a graph at all - rename_variable, rename_component, rename_asset,
 * rename_struct_field and rename_enum_entry all existed, and the one a person does most often did
 * not. It surfaced as a fix nobody could take: name-has-stray-whitespace tells a caller to rename
 * "OnRep_SiphonDragged " and, for a graph, named an action this bridge could not perform.
 *
 * ## Why this also touches variables
 *
 * A RepNotify handler is bound BY NAME. FBPVariableDescription::RepNotifyFunc holds the function
 * name as an FName, and nothing links it to the graph object - so renaming the graph on its own
 * leaves the variable pointing at a function that no longer exists. The binding does not error. It
 * simply stops firing, on clients only, which is the most expensive shape of bug this project knows
 * about and exactly the one somebody would create while tidying up a name.
 *
 * So the rename updates any variable whose RepNotifyFunc named this graph, and reports how many.
 * Doing half of this would be worse than doing none.
 *
 * Ubergraph pages are refused. "EventGraph" is not a function and renaming it is not the operation
 * anybody means by "rename a function".
 */
TSharedRef<FJsonObject> FMCPCommandHandler::HandleRenameFunction(const TSharedPtr<FJsonObject>& Params)
{
	TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();

	FString Path, OldName, NewName;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path) ||
		!Params->TryGetStringField(TEXT("functionName"), OldName) || OldName.IsEmpty())
	{
		return FailVar(Result, TEXT("missing_param"), TEXT("path and functionName are both required."));
	}
	if (!Params->TryGetStringField(TEXT("newName"), NewName) || NewName.IsEmpty())
	{
		return FailVar(Result, TEXT("missing_param"), TEXT("newName is required - what the function should be called."));
	}

	FString LoadError;
	UBlueprint* Blueprint = LoadBlueprintByPath(Path, LoadError);
	if (!Blueprint)
	{
		return FailVar(Result, TEXT("blueprint_not_found"), LoadError);
	}

	// Matched EXACTLY, including whitespace. The names this is most often reached for are the ones
	// with a stray space in them, and a forgiving match would rename a different graph than the
	// caller named while reporting success.
	UEdGraph* Target = nullptr;
	TArray<FString> Candidates;
	auto Consider = [&](const TArray<TObjectPtr<UEdGraph>>& Graphs)
	{
		for (const TObjectPtr<UEdGraph>& Graph : Graphs)
		{
			if (!Graph) continue;
			const FString Name = Graph->GetName();
			Candidates.Add(Name);
			if (Name.Equals(OldName, ESearchCase::CaseSensitive))
			{
				Target = Graph;
			}
		}
	};
	Consider(Blueprint->FunctionGraphs);
	Consider(Blueprint->MacroGraphs);

	if (!Target)
	{
		// An ubergraph page by that name is a different refusal from "no such graph", because the
		// caller found a real name and this is declining to act on it.
		for (const TObjectPtr<UEdGraph>& Graph : Blueprint->UbergraphPages)
		{
			if (Graph && Graph->GetName().Equals(OldName, ESearchCase::CaseSensitive))
			{
				return FailVar(Result, TEXT("not_a_function"),
					FString::Printf(
						TEXT("\"%s\" is an event graph, not a function or macro. Renaming it is not what ")
						TEXT("\"rename a function\" means, and nothing has been changed."),
						*OldName));
			}
		}
		return FailVar(Result, TEXT("function_not_found"),
			FString::Printf(
				TEXT("No function or macro named \"%s\" on this Blueprint. It declares: %s. Names are matched ")
				TEXT("exactly, including spaces - if the one you want has a stray space in it, pass it with the space."),
				*OldName, Candidates.Num() > 0 ? *FString::Join(Candidates, TEXT(", ")) : TEXT("(none)")));
	}

	if (NewName.Equals(OldName, ESearchCase::CaseSensitive))
	{
		return FailVar(Result, TEXT("no_change"),
			FString::Printf(TEXT("\"%s\" is already its name. Nothing was done."), *OldName));
	}
	for (const FString& Existing : Candidates)
	{
		if (Existing.Equals(NewName, ESearchCase::CaseSensitive))
		{
			return FailVar(Result, TEXT("name_taken"),
				FString::Printf(
					TEXT("This Blueprint already has a graph called \"%s\". Nothing has been changed."), *NewName));
		}
	}

	const FScopedTransaction Transaction(NSLOCTEXT("UnrealMCPBridge", "MCPRenameFunction", "MCP: Rename Function"));
	Blueprint->Modify();

	FBlueprintEditorUtils::RenameGraph(Target, NewName);

	if (!Target->GetName().Equals(NewName, ESearchCase::CaseSensitive))
	{
		return FailVar(Result, TEXT("rename_failed"),
			FString::Printf(
				TEXT("The editor did not rename \"%s\" - it is now called \"%s\". The usual cause is a collision ")
				TEXT("with an inherited function or a reserved word."),
				*OldName, *Target->GetName()));
	}

	// The half that makes this safe. See the note above the function.
	int32 RepNotifiesRebound = 0;
	TArray<TSharedPtr<FJsonValue>> ReboundList;
	for (FBPVariableDescription& Variable : Blueprint->NewVariables)
	{
		if (Variable.RepNotifyFunc == FName(*OldName))
		{
			Variable.RepNotifyFunc = FName(*NewName);
			RepNotifiesRebound += 1;
			ReboundList.Add(MakeShared<FJsonValueString>(Variable.VarName.ToString()));
		}
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

	Result->SetStringField(TEXT("from"), OldName);
	Result->SetStringField(TEXT("to"), NewName);
	Result->SetNumberField(TEXT("repNotifiesRebound"), RepNotifiesRebound);
	if (RepNotifiesRebound > 0)
	{
		Result->SetArrayField(TEXT("repNotifyVariables"), ReboundList);
	}
	Result->SetStringField(TEXT("next"),
		TEXT("Callers of this function were rebound by the editor. compile_blueprint, then save_blueprint."));
	return MCPResponse::Ok(Result);
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleRenameEvent(const TSharedPtr<FJsonObject>& Params)
{
	TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();

	FString Path, OldName, NewName;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path) ||
		!Params->TryGetStringField(TEXT("eventName"), OldName) || OldName.IsEmpty())
	{
		return FailVar(Result, TEXT("missing_param"), TEXT("path and eventName are both required."));
	}
	if (!Params->TryGetStringField(TEXT("newName"), NewName) || NewName.IsEmpty())
	{
		return FailVar(Result, TEXT("missing_param"),
			TEXT("newName is required - what the custom event should be called."));
	}

	FString LoadError;
	UBlueprint* Blueprint = LoadBlueprintByPath(Path, LoadError);
	if (!Blueprint)
	{
		return FailVar(Result, TEXT("blueprint_not_found"), LoadError);
	}

	// Find the custom event by its declared name across every ubergraph page. Matched EXACTLY,
	// including whitespace, for the same reason HandleRenameFunction does: a forgiving match would
	// rename a different event than the caller named while reporting success.
	UK2Node_CustomEvent* Target = nullptr;
	TArray<FString> Candidates;
	for (const TObjectPtr<UEdGraph>& Graph : Blueprint->UbergraphPages)
	{
		if (!Graph) continue;
		for (UEdGraphNode* Node : Graph->Nodes)
		{
			UK2Node_CustomEvent* AsEvent = Cast<UK2Node_CustomEvent>(Node);
			if (!AsEvent) continue;
			const FString EventName = AsEvent->CustomFunctionName.ToString();
			Candidates.Add(EventName);
			if (EventName.Equals(OldName, ESearchCase::CaseSensitive))
			{
				Target = AsEvent;
			}
		}
	}

	if (!Target)
	{
		return FailVar(Result, TEXT("event_not_found"),
			FString::Printf(
				TEXT("No custom event named \"%s\" on this Blueprint. It declares: %s. Names are matched ")
				TEXT("exactly, including spaces - pass the name with the space if it has one."),
				*OldName, Candidates.Num() > 0 ? *FString::Join(Candidates, TEXT(", ")) : TEXT("(none)")));
	}

	if (NewName.Equals(OldName, ESearchCase::CaseSensitive))
	{
		return FailVar(Result, TEXT("no_change"),
			FString::Printf(TEXT("\"%s\" is already its name. Nothing was done."), *OldName));
	}
	for (const FString& Existing : Candidates)
	{
		if (Existing.Equals(NewName, ESearchCase::CaseSensitive))
		{
			return FailVar(Result, TEXT("name_taken"),
				FString::Printf(
					TEXT("This Blueprint already has a custom event called \"%s\". Nothing has been changed."),
					*NewName));
		}
	}
	// A custom event shares its name with the function the compiler emits, so a clash with an existing
	// function or macro graph would not compile. Catch it here rather than after a save.
	for (const TObjectPtr<UEdGraph>& Graph : Blueprint->FunctionGraphs)
	{
		if (Graph && Graph->GetName().Equals(NewName, ESearchCase::CaseSensitive))
		{
			return FailVar(Result, TEXT("name_taken"),
				FString::Printf(
					TEXT("This Blueprint already has a function called \"%s\". Nothing has been changed."),
					*NewName));
		}
	}
	for (const TObjectPtr<UEdGraph>& Graph : Blueprint->MacroGraphs)
	{
		if (Graph && Graph->GetName().Equals(NewName, ESearchCase::CaseSensitive))
		{
			return FailVar(Result, TEXT("name_taken"),
				FString::Printf(
					TEXT("This Blueprint already has a macro called \"%s\". Nothing has been changed."),
					*NewName));
		}
	}

	const FScopedTransaction Transaction(NSLOCTEXT("UnrealMCPBridge", "MCPRenameEvent", "MCP: Rename Event"));
	Blueprint->Modify();
	Target->Modify();

	// The engine's own rename path - what F2 on a custom event does. It updates CustomFunctionName, then
	// marks the Blueprint structurally modified, which synchronously regenerates the skeleton; a
	// CreateDelegate node whose SelectedFunctionGuid still resolves has its SelectedFunctionName
	// refreshed by that, so its binding survives on its own. Measured, not assumed: a delegate bound
	// this way reports 0 rebinds below, both ways round.
	Target->OnRenameNode(NewName);

	// The rebind below is the safety net for the case that does not get refreshed - a delegate whose
	// binding is a name with no resolvable GUID. Those would be left pointing at a name that no longer
	// exists, silently, because nothing errors when a delegate's target name is missing.


	const FName NewFName(*NewName);
	int32 DelegatesRebound = 0;
	auto RebindDelegatesIn = [&](const TArray<TObjectPtr<UEdGraph>>& Graphs)
	{
		for (const TObjectPtr<UEdGraph>& Graph : Graphs)
		{
			if (!Graph) continue;
			for (UEdGraphNode* Node : Graph->Nodes)
			{
				UK2Node_CreateDelegate* Delegate = Cast<UK2Node_CreateDelegate>(Node);
				if (Delegate && Delegate->GetFunctionName().ToString().Equals(OldName, ESearchCase::CaseSensitive))
				{
					Delegate->Modify();
					Delegate->SetFunction(NewFName);
					Delegate->ReconstructNode();
					DelegatesRebound += 1;
				}
			}
		}
	};
	RebindDelegatesIn(Blueprint->UbergraphPages);
	RebindDelegatesIn(Blueprint->FunctionGraphs);
	RebindDelegatesIn(Blueprint->MacroGraphs);

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

	Result->SetStringField(TEXT("from"), OldName);
	Result->SetStringField(TEXT("to"), NewName);
	Result->SetNumberField(TEXT("delegatesRebound"), DelegatesRebound);
	Result->SetStringField(TEXT("next"),
		TEXT("The event and its CreateDelegate nodes were renamed. compile_blueprint, then save_blueprint."));
	return MCPResponse::Ok(Result);
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleRemoveVariable(const TSharedPtr<FJsonObject>& Params)
{
	TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();

	FString Path, Name;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path) ||
		!Params->TryGetStringField(TEXT("variableName"), Name) || Name.IsEmpty())
	{
		return FailVar(Result, TEXT("missing_param"), TEXT("path and variableName are both required."));
	}

	FString LoadError;
	UBlueprint* Blueprint = LoadBlueprintByPath(Path, LoadError);
	if (!Blueprint)
	{
		return FailVar(Result, TEXT("blueprint_not_found"), LoadError);
	}
	if (!ConfirmDeclared(Blueprint, Name, Result))
	{
		return MCPResponse::Ok(Result);
	}

	TArray<FString> Graphs;
	const int32 Nodes = CountVariableNodes(Blueprint, FName(*Name), Graphs);

	bool bForce = false;
	Params->TryGetBoolField(TEXT("force"), bForce);

	// A variable still read by a graph is a different request from an unused one, and only the caller
	// knows which they meant. Removing it takes those nodes with it - the same shape as delete_asset
	// refusing while something still references the asset, and for the same reason: the damage is in
	// graphs the caller is not looking at.
	if (Nodes > 0 && !bForce)
	{
		TArray<TSharedPtr<FJsonValue>> GraphList;
		for (const FString& G : Graphs)
		{
			GraphList.Add(MakeShared<FJsonValueString>(G));
		}
		Result->SetArrayField(TEXT("usedIn"), GraphList);
		Result->SetNumberField(TEXT("nodeCount"), Nodes);
		return FailVar(Result, TEXT("variable_in_use"),
			FString::Printf(
				TEXT("\"%s\" is read or written by %d node(s) in: %s. Removing it deletes those nodes too. ")
				TEXT("Pass force:true if that is what you mean, or rewire them first. Nothing has been changed."),
				*Name, Nodes, *FString::Join(Graphs, TEXT(", "))));
	}

	const FScopedTransaction Transaction(NSLOCTEXT("UnrealMCPBridge", "MCPRemoveVariable", "MCP: Remove Variable"));
	Blueprint->Modify();

	FBlueprintEditorUtils::RemoveMemberVariable(Blueprint, FName(*Name));

	if (DeclaresVariable(Blueprint, FName(*Name)))
	{
		return FailVar(Result, TEXT("remove_failed"),
			FString::Printf(TEXT("The editor did not remove \"%s\". Nothing has been changed."), *Name));
	}

	Result->SetStringField(TEXT("removed"), Name);
	Result->SetNumberField(TEXT("nodesRemoved"), Nodes);
	return MCPResponse::Ok(Result);
}

// ---------------------------------------------------------------------------
// Function-local variables
//
// A Blueprint function can own variables that exist only inside it, stored on the
// UK2Node_FunctionEntry of the graph rather than in Blueprint->NewVariables. The whole authoring
// surface treated these as invisible: list_variables reads NewVariables and so reported a
// function-library Blueprint as declaring nothing, and add_variable has nowhere to put one. The
// linter enforces naming and "variable used" rules on them, so a graph could be non-compliant in a
// way no command could see or fix.
//
// Macros are the exception: FBlueprintEditorUtils::DoesSupportLocalVariables is true only for
// GT_Function, so SortArray-style macros in a macro library genuinely cannot hold locals, and a
// caller asking for one should be told that rather than given a name that does nothing.
// ---------------------------------------------------------------------------

TSharedRef<FJsonObject> FMCPCommandHandler::HandleListLocalVariables(const TSharedPtr<FJsonObject>& Params)
{
	TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();

	FString Path;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path))
	{
		return FailVar(Result, TEXT("missing_param"), TEXT("path is required."));
	}

	FString LoadError;
	UBlueprint* Blueprint = LoadBlueprintByPath(Path, LoadError);
	if (!Blueprint)
	{
		return FailVar(Result, TEXT("blueprint_not_found"), LoadError);
	}

	FString OnlyFunction;
	Params->TryGetStringField(TEXT("functionName"), OnlyFunction);

	TArray<TSharedPtr<FJsonValue>> VarList;
	TArray<UEdGraph*> Graphs;
	Blueprint->GetAllGraphs(Graphs);
	for (UEdGraph* Graph : Graphs)
	{
		if (!GraphSupportsLocalVariables(Graph))
		{
			continue;
		}
		if (!OnlyFunction.IsEmpty() && Graph->GetName() != OnlyFunction)
		{
			continue;
		}
		TArray<UK2Node_FunctionEntry*> Entries;
		Graph->GetNodesOfClass<UK2Node_FunctionEntry>(Entries);
		for (UK2Node_FunctionEntry* Entry : Entries)
		{
			for (const FBPVariableDescription& Var : Entry->LocalVariables)
			{
				TSharedRef<FJsonObject> Item = MakeShared<FJsonObject>();
				Item->SetStringField(TEXT("function"), Graph->GetName());
				Item->SetStringField(TEXT("variable"), Var.VarName.ToString());
				Item->SetStringField(TEXT("type"), LocalVariableTypeToString(Var));
				Item->SetStringField(TEXT("guid"), Var.VarGuid.ToString());
				if (Var.HasMetaData(FBlueprintMetadata::MD_Tooltip))
				{
					Item->SetStringField(TEXT("tooltip"), Var.GetMetaData(FBlueprintMetadata::MD_Tooltip));
				}
				VarList.Add(MakeShared<FJsonValueObject>(Item));
			}
		}
	}

	Result->SetStringField(TEXT("path"), Blueprint->GetPathName());
	Result->SetNumberField(TEXT("count"), VarList.Num());
	Result->SetArrayField(TEXT("variables"), VarList);
	return MCPResponse::Ok(Result);
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleAddLocalVariable(const TSharedPtr<FJsonObject>& Params)
{
	TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();

	FString Path, FunctionName, VariableName, Type;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path) ||
		!Params->TryGetStringField(TEXT("functionName"), FunctionName) || FunctionName.IsEmpty() ||
		!Params->TryGetStringField(TEXT("variableName"), VariableName) || VariableName.IsEmpty() ||
		!Params->TryGetStringField(TEXT("type"), Type) || Type.IsEmpty())
	{
		return FailVar(Result, TEXT("missing_param"),
			TEXT("path, functionName, variableName and type are all required."));
	}

	FString LoadError;
	UBlueprint* Blueprint = LoadBlueprintByPath(Path, LoadError);
	if (!Blueprint)
	{
		return FailVar(Result, TEXT("blueprint_not_found"), LoadError);
	}

	UEdGraph* Graph = FindFunctionGraph(Blueprint, FunctionName);
	if (!Graph)
	{
		return FailVar(Result, TEXT("function_not_found"), FString::Printf(
			TEXT("This Blueprint has no graph called \"%s\". Its function graphs are: %s"),
			*FunctionName, *FunctionGraphNames(Blueprint)));
	}
	if (!GraphSupportsLocalVariables(Graph))
	{
		// The macro case, named explicitly: the request is reasonable and the engine simply does not
		// allow it, so "unsupported" with the reason beats a silent no-op.
		return FailVar(Result, TEXT("not_a_function"), FString::Printf(
			TEXT("\"%s\" is not a function graph (macros cannot own local variables - this is a limit of ")
			TEXT("the engine, not of this command). Bind the value to a parameter or a member variable."),
			*FunctionName));
	}

	UFunction* Scope = ResolveLocalScope(Blueprint, Graph);
	if (!Scope)
	{
		return FailVar(Result, TEXT("local_scope_unavailable"), FString::Printf(
			TEXT("Could not resolve the function object for \"%s\" (the Blueprint has no generated skeleton ")
			TEXT("class yet). Compile the Blueprint first, then call this again."), *FunctionName));
	}

	const FName VarFName(*VariableName);
	if (FBlueprintEditorUtils::FindLocalVariable(Blueprint, Scope, VarFName))
	{
		return FailVar(Result, TEXT("variable_exists"), FString::Printf(
			TEXT("\"%s\" already exists as a local variable of \"%s\"."), *VariableName, *FunctionName));
	}

	FEdGraphPinType PinType;
	FString TypeError;
	if (!ResolvePinType(Type, PinType, TypeError))
	{
		return FailVar(Result, TEXT("bad_type"), TypeError);
	}

	FString DefaultValue;
	Params->TryGetStringField(TEXT("defaultValue"), DefaultValue);

	const FScopedTransaction Transaction(NSLOCTEXT("UnrealMCPBridge", "MCPAddLocalVariable", "MCP: Add Local Variable"));
	Blueprint->Modify();

	if (!FBlueprintEditorUtils::AddLocalVariable(Blueprint, Graph, VarFName, PinType, DefaultValue))
	{
		return FailVar(Result, TEXT("add_failed"), FString::Printf(
			TEXT("The editor declined to add \"%s\" to \"%s\"."), *VariableName, *FunctionName));
	}

	FString Tooltip;
	if (Params->TryGetStringField(TEXT("tooltip"), Tooltip) && !Tooltip.IsEmpty())
	{
		if (FBPVariableDescription* Added = FBlueprintEditorUtils::FindLocalVariable(Blueprint, Scope, VarFName))
		{
			Added->SetMetaData(FBlueprintMetadata::MD_Tooltip, Tooltip);
		}
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

	FBPVariableDescription* Added = FBlueprintEditorUtils::FindLocalVariable(Blueprint, Scope, VarFName);

	Result->SetStringField(TEXT("function"), FunctionName);
	Result->SetStringField(TEXT("variable"), VariableName);
	Result->SetStringField(TEXT("type"), Type);
	if (Added)
	{
		Result->SetStringField(TEXT("guid"), Added->VarGuid.ToString());
	}
	Result->SetStringField(TEXT("next"),
		TEXT("Compile this Blueprint so the local variable reaches its generated function, then save it. ")
		TEXT("To use it in the graph, add a VariableGet or VariableSet node with functionName set to this graph."));
	return MCPResponse::Ok(Result);
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleRenameLocalVariable(const TSharedPtr<FJsonObject>& Params)
{
	TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();

	FString Path, FunctionName, OldName, NewName;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path) ||
		!Params->TryGetStringField(TEXT("functionName"), FunctionName) || FunctionName.IsEmpty() ||
		!Params->TryGetStringField(TEXT("variableName"), OldName) || OldName.IsEmpty() ||
		!Params->TryGetStringField(TEXT("newName"), NewName) || NewName.IsEmpty())
	{
		return FailVar(Result, TEXT("missing_param"),
			TEXT("path, functionName, variableName and newName are all required."));
	}

	FString LoadError;
	UBlueprint* Blueprint = LoadBlueprintByPath(Path, LoadError);
	if (!Blueprint)
	{
		return FailVar(Result, TEXT("blueprint_not_found"), LoadError);
	}

	UEdGraph* Graph = FindFunctionGraph(Blueprint, FunctionName);
	if (!Graph)
	{
		return FailVar(Result, TEXT("function_not_found"), FString::Printf(
			TEXT("This Blueprint has no graph called \"%s\". Its function graphs are: %s"),
			*FunctionName, *FunctionGraphNames(Blueprint)));
	}

	UFunction* Scope = ResolveLocalScope(Blueprint, Graph);
	if (!Scope)
	{
		return FailVar(Result, TEXT("local_scope_unavailable"), FString::Printf(
			TEXT("Could not resolve the function object for \"%s\". Compile the Blueprint first."), *FunctionName));
	}

	if (!FBlueprintEditorUtils::FindLocalVariable(Blueprint, Scope, FName(*OldName)))
	{
		return FailVar(Result, TEXT("variable_not_found"), FString::Printf(
			TEXT("\"%s\" is not a local variable of \"%s\"."), *OldName, *FunctionName));
	}

	const FScopedTransaction Transaction(NSLOCTEXT("UnrealMCPBridge", "MCPRenameLocalVariable", "MCP: Rename Local Variable"));
	Blueprint->Modify();

	FBlueprintEditorUtils::RenameLocalVariable(Blueprint, Scope, FName(*OldName), FName(*NewName));

	// The engine's local-variable rename only rewrites references in the function's own top-level
	// graph. A node inside a collapsed subgraph (a K2Node_Composite's bound graph) is never visited,
	// keeps the old name, and the Blueprint then fails to compile even though the declaration moved.
	// The engine also refuses the whole rename when the compiled UFunction still carries a property
	// under the target name. Both are handled here: the declaration is written directly if the
	// engine declined, then the nodes that belong to this function - its own graph and every
	// collapsed subgraph nested inside it - are rebound by name.
	//
	// Every lookup past this point goes through the graph, not through Scope. RenameLocalVariable
	// ends with MarkBlueprintAsStructurallyModified, which regenerates the function object, so the
	// UFunction* Scope we resolved above is stale by now: FindScopeGraph compares names against it
	// and finds nothing, reporting a rename that did happen as rename_failed.
	if (!FBlueprintEditorUtils::FindLocalVariable(Blueprint, Graph, FName(*NewName)))
	{
		UK2Node_FunctionEntry* EntryNode = nullptr;
		if (FBPVariableDescription* LocalVariable = FBlueprintEditorUtils::FindLocalVariable(Blueprint, Graph, FName(*OldName), &EntryNode))
		{
			if (EntryNode) { EntryNode->Modify(); }

			LocalVariable->VarName = FName(*NewName);
			LocalVariable->FriendlyName = FName::NameToDisplayString(NewName, LocalVariable->VarType.PinCategory == UEdGraphSchema_K2::PC_Boolean);
		}
	}

	{
		// Rebind ONLY inside this function's graph tree. Iterating every graph in the Blueprint (as
		// this used to) also matched a same-named local, parameter or self-member reference in an
		// unrelated function and renamed it there, silently breaking a Blueprint that had nothing to
		// do with this call. Two functions are free to use the same local name; the rename of one
		// must not touch the other.
		TArray<UEdGraph*> GraphsToRebind;
		GraphsToRebind.Add(Graph);
		for (int GraphIndex = 0; GraphIndex < GraphsToRebind.Num(); ++GraphIndex)
		{
			for (UEdGraph* SubGraph : GraphsToRebind[GraphIndex]->SubGraphs)
			{
				if (SubGraph)
				{
					GraphsToRebind.Add(SubGraph);
				}
			}
		}

		for (UEdGraph* CurrentGraph : GraphsToRebind)
		{
			for (UEdGraphNode* GraphNode : CurrentGraph->Nodes)
			{
				if (UK2Node* K2Node = Cast<UK2Node>(GraphNode))
				{
					K2Node->Modify();
					K2Node->HandleVariableRenamed(Blueprint, Blueprint->GeneratedClass, CurrentGraph, FName(*OldName), FName(*NewName));
				}
			}
		}
	}

	if (FBlueprintEditorUtils::FindLocalVariable(Blueprint, Graph, FName(*OldName)) ||
		!FBlueprintEditorUtils::FindLocalVariable(Blueprint, Graph, FName(*NewName)))
	{
		return FailVar(Result, TEXT("rename_failed"), FString::Printf(
			TEXT("The editor did not rename \"%s\" to \"%s\" (usually a collision with a parameter or ")
			TEXT("another local variable)."), *OldName, *NewName));
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

	Result->SetStringField(TEXT("function"), FunctionName);
	Result->SetStringField(TEXT("from"), OldName);
	Result->SetStringField(TEXT("to"), NewName);
	Result->SetStringField(TEXT("next"), TEXT("Compile this Blueprint, then save it."));
	return MCPResponse::Ok(Result);
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleRemoveLocalVariable(const TSharedPtr<FJsonObject>& Params)
{
	TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();

	FString Path, FunctionName, Name;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path) ||
		!Params->TryGetStringField(TEXT("functionName"), FunctionName) || FunctionName.IsEmpty() ||
		!Params->TryGetStringField(TEXT("variableName"), Name) || Name.IsEmpty())
	{
		return FailVar(Result, TEXT("missing_param"), TEXT("path, functionName and variableName are all required."));
	}

	FString LoadError;
	UBlueprint* Blueprint = LoadBlueprintByPath(Path, LoadError);
	if (!Blueprint)
	{
		return FailVar(Result, TEXT("blueprint_not_found"), LoadError);
	}

	UEdGraph* Graph = FindFunctionGraph(Blueprint, FunctionName);
	if (!Graph)
	{
		return FailVar(Result, TEXT("function_not_found"), FString::Printf(
			TEXT("This Blueprint has no graph called \"%s\". Its function graphs are: %s"),
			*FunctionName, *FunctionGraphNames(Blueprint)));
	}

	UFunction* Scope = ResolveLocalScope(Blueprint, Graph);
	if (!Scope)
	{
		return FailVar(Result, TEXT("local_scope_unavailable"), FString::Printf(
			TEXT("Could not resolve the function object for \"%s\". Compile the Blueprint first."), *FunctionName));
	}

	if (!FBlueprintEditorUtils::FindLocalVariable(Blueprint, Scope, FName(*Name)))
	{
		return FailVar(Result, TEXT("variable_not_found"), FString::Printf(
			TEXT("\"%s\" is not a local variable of \"%s\"."), *Name, *FunctionName));
	}

	// Counted before the removal, because "N nodes read it" is what makes this a tidy-up or a
	// breakage, and RemoveLocalVariable takes those nodes with it.
	int32 NodeCount = 0;
	for (UEdGraphNode* Node : Graph->Nodes)
	{
		if (UK2Node_Variable* VarNode = Cast<UK2Node_Variable>(Node))
		{
			if (VarNode->GetVarName() == FName(*Name))
			{
				++NodeCount;
			}
		}
	}

	bool bForce = false;
	Params->TryGetBoolField(TEXT("force"), bForce);
	if (NodeCount > 0 && !bForce)
	{
		Result->SetNumberField(TEXT("nodeCount"), NodeCount);
		return FailVar(Result, TEXT("variable_in_use"), FString::Printf(
			TEXT("\"%s\" is read or written by %d node(s) in \"%s\", which the removal deletes too. Pass ")
			TEXT("force:true if that is what you mean. Nothing has been changed."),
			*Name, NodeCount, *FunctionName));
	}

	const FScopedTransaction Transaction(NSLOCTEXT("UnrealMCPBridge", "MCPRemoveLocalVariable", "MCP: Remove Local Variable"));
	Blueprint->Modify();

	FBlueprintEditorUtils::RemoveLocalVariable(Blueprint, Scope, FName(*Name));

	if (FBlueprintEditorUtils::FindLocalVariable(Blueprint, Scope, FName(*Name)))
	{
		return FailVar(Result, TEXT("remove_failed"), FString::Printf(
			TEXT("The editor did not remove \"%s\". Nothing has been changed."), *Name));
	}

	Result->SetStringField(TEXT("function"), FunctionName);
	Result->SetStringField(TEXT("removed"), Name);
	Result->SetNumberField(TEXT("nodesRemoved"), NodeCount);
	return MCPResponse::Ok(Result);
}

// ---------------------------------------------------------------------------
// Categories
//
// The linter requires every user-defined function, macro and event dispatcher to carry a Category,
// and that category to be on an allowed list. There was no command for either, so every Blueprint
// that failed the rule had to be fixed by opening it. Both setters are the editor's own (the same
// ones SMyBlueprint calls when you edit the field), so the metadata and the compiled UFunction stay
// in step.
// ---------------------------------------------------------------------------

TSharedRef<FJsonObject> FMCPCommandHandler::HandleSetFunctionCategory(const TSharedPtr<FJsonObject>& Params)
{
	TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();

	FString Path, FunctionName, Category;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path) ||
		!Params->TryGetStringField(TEXT("functionName"), FunctionName) || FunctionName.IsEmpty() ||
		!Params->TryGetStringField(TEXT("category"), Category) || Category.IsEmpty())
	{
		return FailVar(Result, TEXT("missing_param"), TEXT("path, functionName and category are all required."));
	}

	FString LoadError;
	UBlueprint* Blueprint = LoadBlueprintByPath(Path, LoadError);
	if (!Blueprint)
	{
		return FailVar(Result, TEXT("blueprint_not_found"), LoadError);
	}

	// Not restricted to function graphs on purpose: SetBlueprintFunctionOrMacroCategory is the same
	// call for a macro, and it is the editor's own path for both.
	UEdGraph* Graph = FindFunctionGraph(Blueprint, FunctionName);
	if (!Graph)
	{
		return FailVar(Result, TEXT("function_not_found"), FString::Printf(
			TEXT("This Blueprint has no graph called \"%s\"."), *FunctionName));
	}

	const FText NewCategory = FText::FromString(Category);
	const FText OldCategory = FBlueprintEditorUtils::GetGraphFunctionMetaData(Graph)
		? FBlueprintEditorUtils::GetGraphFunctionMetaData(Graph)->Category
		: FText::GetEmpty();

	const FScopedTransaction Transaction(NSLOCTEXT("UnrealMCPBridge", "MCPSetFunctionCategory", "MCP: Set Function Category"));
	Blueprint->Modify();
	Graph->Modify();

	FBlueprintEditorUtils::SetBlueprintFunctionOrMacroCategory(Graph, NewCategory);

	// Asked afterwards, not assumed: SetBlueprintFunctionOrMacroCategory silently does nothing when
	// the graph has no function metadata block.
	FKismetUserDeclaredFunctionMetadata* MetaData = FBlueprintEditorUtils::GetGraphFunctionMetaData(Graph);
	const FText NowCategory = MetaData ? MetaData->Category : FText::GetEmpty();

	Result->SetStringField(TEXT("function"), FunctionName);
	Result->SetStringField(TEXT("from"), OldCategory.ToString());
	Result->SetStringField(TEXT("to"), NowCategory.ToString());
	if (!NowCategory.EqualTo(NewCategory))
	{
		return FailVar(Result, TEXT("category_not_set"), FString::Printf(
			TEXT("The category of \"%s\" is still \"%s\" - the graph has no function metadata block to set ")
			TEXT("(is \"%s\" really a function or macro graph?)."), *FunctionName, *NowCategory.ToString(), *FunctionName));
	}

	Result->SetStringField(TEXT("next"), TEXT("Compile this Blueprint, then save it."));
	return MCPResponse::Ok(Result);
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleSetVariableCategory(const TSharedPtr<FJsonObject>& Params)
{
	TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();

	FString Path, VariableName, Category;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path) ||
		!Params->TryGetStringField(TEXT("variableName"), VariableName) || VariableName.IsEmpty() ||
		!Params->TryGetStringField(TEXT("category"), Category) || Category.IsEmpty())
	{
		return FailVar(Result, TEXT("missing_param"), TEXT("path, variableName and category are all required."));
	}

	FString LoadError;
	UBlueprint* Blueprint = LoadBlueprintByPath(Path, LoadError);
	if (!Blueprint)
	{
		return FailVar(Result, TEXT("blueprint_not_found"), LoadError);
	}

	// functionName switches this to a local variable and names the scope. Absent, InLocalVarScope
	// stays null and the call covers member variables and event dispatchers.
	FString FunctionName;
	UStruct* Scope = nullptr;
	if (Params->TryGetStringField(TEXT("functionName"), FunctionName) && !FunctionName.IsEmpty())
	{
		UEdGraph* Graph = FindFunctionGraph(Blueprint, FunctionName);
		if (!Graph)
		{
			return FailVar(Result, TEXT("function_not_found"), FString::Printf(
				TEXT("This Blueprint has no graph called \"%s\"."), *FunctionName));
		}
		Scope = ResolveLocalScope(Blueprint, Graph);
		if (!Scope)
		{
			return FailVar(Result, TEXT("local_scope_unavailable"), FString::Printf(
				TEXT("Could not resolve the function object for \"%s\". Compile the Blueprint first."), *FunctionName));
		}
	}

	const FText NewCategory = FText::FromString(Category);
	const FText OldCategory = FBlueprintEditorUtils::GetBlueprintVariableCategory(Blueprint, FName(*VariableName), Scope);

	const FScopedTransaction Transaction(NSLOCTEXT("UnrealMCPBridge", "MCPSetVariableCategory", "MCP: Set Variable Category"));
	Blueprint->Modify();

	FBlueprintEditorUtils::SetBlueprintVariableCategory(Blueprint, FName(*VariableName), Scope, NewCategory);

	const FText NowCategory = FBlueprintEditorUtils::GetBlueprintVariableCategory(Blueprint, FName(*VariableName), Scope);

	Result->SetStringField(TEXT("variable"), VariableName);
	Result->SetStringField(TEXT("from"), OldCategory.ToString());
	Result->SetStringField(TEXT("to"), NowCategory.ToString());
	if (!NowCategory.EqualTo(NewCategory))
	{
		return FailVar(Result, TEXT("category_not_set"), FString::Printf(
			TEXT("The category of \"%s\" is still \"%s\" - it is neither a variable this Blueprint declares ")
			TEXT("nor a local variable of the named function."), *VariableName, *NowCategory.ToString()));
	}

	Result->SetStringField(TEXT("next"), TEXT("Compile this Blueprint, then save it."));
	return MCPResponse::Ok(Result);
}

// ---------------------------------------------------------------------------
// Function flags and metadata
//
// A user-declared function's Const and Pure ticks, its Access Specifier and its Tooltip all live on
// the function graph, and not one of them had a command. Categories were the only function-level
// property the bridge could set. The linter reads the compiled UFunction, so it enforces both: a
// property binding must be pure, and a private function nothing calls is dead - and every Blueprint
// that tripped either rule had to be opened. Each setter mirrors the editor's own handler in
// BlueprintDetailsCustomization.cpp and writes the graph node and the skeleton UFunction together, so
// the two do not drift apart before the next compile.
// ---------------------------------------------------------------------------

TSharedRef<FJsonObject> FMCPCommandHandler::HandleSetFunctionFlags(const TSharedPtr<FJsonObject>& Params)
{
	TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();

	FString Path, FunctionName;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path) ||
		!Params->TryGetStringField(TEXT("functionName"), FunctionName) || FunctionName.IsEmpty())
	{
		return FailVar(Result, TEXT("missing_param"), TEXT("path and functionName are required."));
	}

	bool bConst = false;
	bool bPure = false;
	const bool bHasConst = Params->TryGetBoolField(TEXT("const"), bConst);
	const bool bHasPure = Params->TryGetBoolField(TEXT("pure"), bPure);
	if (!bHasConst && !bHasPure)
	{
		return FailVar(Result, TEXT("missing_param"),
			TEXT("Supply const and/or pure - there is nothing else this command changes."));
	}

	FString LoadError;
	UBlueprint* Blueprint = LoadBlueprintByPath(Path, LoadError);
	if (!Blueprint)
	{
		return FailVar(Result, TEXT("blueprint_not_found"), LoadError);
	}

	UEdGraph* Graph = FindFunctionGraph(Blueprint, FunctionName);
	if (!Graph)
	{
		return FailVar(Result, TEXT("function_not_found"), FString::Printf(
			TEXT("This Blueprint has no graph called \"%s\". Its function graphs are: %s"),
			*FunctionName, *FunctionGraphNames(Blueprint)));
	}

	UK2Node_FunctionEntry* Entry = FindFunctionEntry(Graph);
	if (!Entry)
	{
		return FailVar(Result, TEXT("not_a_function"), FString::Printf(
			TEXT("\"%s\" is not a function graph (a macro opens with a tunnel, not a function entry), so it ")
			TEXT("has no Const or Pure flag to set."), *FunctionName));
	}

	UFunction* Function = FFunctionFromNodeHelper::FunctionFromNode(Entry);
	if (!Function)
	{
		return FailVar(Result, TEXT("function_object_unavailable"), FString::Printf(
			TEXT("Could not resolve the function object for \"%s\". Compile the Blueprint first."), *FunctionName));
	}

	const bool bWasConst = Function->HasAnyFunctionFlags(FUNC_Const);
	const bool bWasPure = Function->HasAnyFunctionFlags(FUNC_BlueprintPure);

	const FScopedTransaction Transaction(NSLOCTEXT("UnrealMCPBridge", "MCPSetFunctionFlags", "MCP: Set Function Flags"));
	Blueprint->Modify();
	Entry->Modify();
	Function->Modify();

	// Both flags are carried on the entry node AND the UFunction - the editor's checkbox handler flips
	// them together, and reading them from only the function would leave the graph recompiling stale.
	auto ApplyFlag = [Function, Entry](EFunctionFlags Flag, bool bWasSet, bool bWanted)
	{
		if (bWasSet != bWanted)
		{
			// EFunctionFlags is an unscoped enum, so int32 ^= it has no operator and the cast is not
			// decoration: it is what keeps this compiling.
			Function->FunctionFlags = Function->FunctionFlags ^ Flag;
			Entry->SetExtraFlags(Entry->GetExtraFlags() ^ (int32)Flag);
		}
	};

	if (bHasConst)
	{
		ApplyFlag(FUNC_Const, bWasConst, bConst);
	}
	if (bHasPure)
	{
		ApplyFlag(FUNC_BlueprintPure, bWasPure, bPure);
	}

	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);

	Result->SetStringField(TEXT("function"), FunctionName);
	Result->SetBoolField(TEXT("constBefore"), bWasConst);
	Result->SetBoolField(TEXT("pureBefore"), bWasPure);
	Result->SetBoolField(TEXT("const"), Function->HasAnyFunctionFlags(FUNC_Const));
	Result->SetBoolField(TEXT("pure"), Function->HasAnyFunctionFlags(FUNC_BlueprintPure));
	Result->SetStringField(TEXT("next"), TEXT("Compile this Blueprint, then save it."));
	return MCPResponse::Ok(Result);
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleSetFunctionAccess(const TSharedPtr<FJsonObject>& Params)
{
	TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();

	FString Path, FunctionName, Access;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path) ||
		!Params->TryGetStringField(TEXT("functionName"), FunctionName) || FunctionName.IsEmpty() ||
		!Params->TryGetStringField(TEXT("access"), Access) || Access.IsEmpty())
	{
		return FailVar(Result, TEXT("missing_param"), TEXT("path, functionName and access are all required."));
	}

	int32 NewAccess = 0;
	const FString LowerAccess = Access.ToLower();
	if (LowerAccess == TEXT("public"))
	{
		NewAccess = FUNC_Public;
	}
	else if (LowerAccess == TEXT("protected"))
	{
		NewAccess = FUNC_Protected;
	}
	else if (LowerAccess == TEXT("private"))
	{
		NewAccess = FUNC_Private;
	}
	else
	{
		return FailVar(Result, TEXT("bad_param"), FString::Printf(
			TEXT("access must be one of public, protected, private - not \"%s\"."), *Access));
	}

	FString LoadError;
	UBlueprint* Blueprint = LoadBlueprintByPath(Path, LoadError);
	if (!Blueprint)
	{
		return FailVar(Result, TEXT("blueprint_not_found"), LoadError);
	}

	UEdGraph* Graph = FindFunctionGraph(Blueprint, FunctionName);
	if (!Graph)
	{
		return FailVar(Result, TEXT("function_not_found"), FString::Printf(
			TEXT("This Blueprint has no graph called \"%s\". Its function graphs are: %s"),
			*FunctionName, *FunctionGraphNames(Blueprint)));
	}

	UK2Node_FunctionEntry* Entry = FindFunctionEntry(Graph);
	if (!Entry)
	{
		return FailVar(Result, TEXT("not_a_function"), FString::Printf(
			TEXT("\"%s\" is not a function graph, so it has no Access Specifier to set."), *FunctionName));
	}

	UFunction* Function = FFunctionFromNodeHelper::FunctionFromNode(Entry);
	if (!Function)
	{
		return FailVar(Result, TEXT("function_object_unavailable"), FString::Printf(
			TEXT("Could not resolve the function object for \"%s\". Compile the Blueprint first."), *FunctionName));
	}

	const int32 OldFlags = Function->FunctionFlags;
	const FString OldAccess = FunctionAccessName(OldFlags);

	if ((OldFlags & FUNC_AccessSpecifiers) != NewAccess)
	{
		const FScopedTransaction Transaction(NSLOCTEXT("UnrealMCPBridge", "MCPSetFunctionAccess", "MCP: Set Function Access"));
		Blueprint->Modify();
		Entry->Modify();
		Function->Modify();

		Function->FunctionFlags = static_cast<EFunctionFlags>((OldFlags & ~FUNC_AccessSpecifiers) | NewAccess);
		Entry->SetExtraFlags((Entry->GetExtraFlags() & ~FUNC_AccessSpecifiers) | NewAccess);

		FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);
	}

	Result->SetStringField(TEXT("function"), FunctionName);
	Result->SetStringField(TEXT("from"), OldAccess);
	Result->SetStringField(TEXT("to"), FunctionAccessName(Function->FunctionFlags));
	Result->SetStringField(TEXT("next"), TEXT("Compile this Blueprint, then save it."));
	return MCPResponse::Ok(Result);
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleSetFunctionMetadata(const TSharedPtr<FJsonObject>& Params)
{
	TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();

	FString Path, FunctionName;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path) ||
		!Params->TryGetStringField(TEXT("functionName"), FunctionName) || FunctionName.IsEmpty())
	{
		return FailVar(Result, TEXT("missing_param"), TEXT("path and functionName are required."));
	}

	FString Tooltip, Keywords;
	const bool bHasTooltip = Params->TryGetStringField(TEXT("tooltip"), Tooltip);
	const bool bHasKeywords = Params->TryGetStringField(TEXT("keywords"), Keywords);
	if (!bHasTooltip && !bHasKeywords)
	{
		return FailVar(Result, TEXT("missing_param"),
			TEXT("Supply tooltip and/or keywords - there is nothing else this command changes."));
	}

	FString LoadError;
	UBlueprint* Blueprint = LoadBlueprintByPath(Path, LoadError);
	if (!Blueprint)
	{
		return FailVar(Result, TEXT("blueprint_not_found"), LoadError);
	}

	UEdGraph* Graph = FindFunctionGraph(Blueprint, FunctionName);
	if (!Graph)
	{
		return FailVar(Result, TEXT("function_not_found"), FString::Printf(
			TEXT("This Blueprint has no graph called \"%s\". Its function graphs are: %s"),
			*FunctionName, *FunctionGraphNames(Blueprint)));
	}

	FKismetUserDeclaredFunctionMetadata* MetaData = FBlueprintEditorUtils::GetGraphFunctionMetaData(Graph);
	if (!MetaData)
	{
		return FailVar(Result, TEXT("no_function_metadata"), FString::Printf(
			TEXT("\"%s\" has no function metadata block - is it really a function or macro graph?"), *FunctionName));
	}

	const FString OldTooltip = MetaData->ToolTip.ToString();
	const FString OldKeywords = MetaData->Keywords.ToString();

	const FScopedTransaction Transaction(NSLOCTEXT("UnrealMCPBridge", "MCPSetFunctionMetadata", "MCP: Set Function Metadata"));
	Blueprint->Modify();

	if (bHasTooltip)
	{
		MetaData->ToolTip = FText::FromString(Tooltip);
	}
	if (bHasKeywords)
	{
		MetaData->Keywords = FText::FromString(Keywords);
	}

	FBlueprintEditorUtils::MarkBlueprintAsModified(Blueprint);

	Result->SetStringField(TEXT("function"), FunctionName);
	Result->SetStringField(TEXT("tooltipFrom"), OldTooltip);
	Result->SetStringField(TEXT("tooltipTo"), MetaData->ToolTip.ToString());
	Result->SetStringField(TEXT("keywordsFrom"), OldKeywords);
	Result->SetStringField(TEXT("keywordsTo"), MetaData->Keywords.ToString());
	Result->SetStringField(TEXT("next"), TEXT("Compile this Blueprint, then save it."));
	return MCPResponse::Ok(Result);
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleGetFunctionInfo(const TSharedPtr<FJsonObject>& Params)
{
	TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();

	FString Path;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path))
	{
		return FailVar(Result, TEXT("missing_param"), TEXT("path is required."));
	}

	FString LoadError;
	UBlueprint* Blueprint = LoadBlueprintByPath(Path, LoadError);
	if (!Blueprint)
	{
		return FailVar(Result, TEXT("blueprint_not_found"), LoadError);
	}

	FString OnlyFunction;
	Params->TryGetStringField(TEXT("functionName"), OnlyFunction);

	TArray<TSharedPtr<FJsonValue>> Functions;
	TArray<UEdGraph*> Graphs;
	Blueprint->GetAllGraphs(Graphs);
	for (UEdGraph* Graph : Graphs)
	{
		if (!Graph)
		{
			continue;
		}
		FKismetUserDeclaredFunctionMetadata* MetaData = FBlueprintEditorUtils::GetGraphFunctionMetaData(Graph);
		if (!MetaData)
		{
			// Event, ubergraph and other non-function graphs carry no metadata, so they are simply not
			// functions from this command's point of view.
			continue;
		}
		if (!OnlyFunction.IsEmpty() && Graph->GetName() != OnlyFunction)
		{
			continue;
		}

		UK2Node_FunctionEntry* Entry = FindFunctionEntry(Graph);
		int32 Flags = Entry ? Entry->GetExtraFlags() : 0;
		if (Entry)
		{
			if (UFunction* Function = FFunctionFromNodeHelper::FunctionFromNode(Entry))
			{
				// The compiled UFunction is what the linter reads, so it wins when it exists.
				Flags = Function->FunctionFlags;
			}
		}

		TSharedRef<FJsonObject> Item = MakeShared<FJsonObject>();
		Item->SetStringField(TEXT("name"), Graph->GetName());
		Item->SetStringField(TEXT("kind"), GraphSupportsLocalVariables(Graph) ? TEXT("function") : TEXT("macro"));
		Item->SetBoolField(TEXT("pure"), (Flags & FUNC_BlueprintPure) != 0);
		Item->SetBoolField(TEXT("const"), (Flags & FUNC_Const) != 0);
		Item->SetBoolField(TEXT("static"), (Flags & FUNC_Static) != 0);
		Item->SetStringField(TEXT("access"), FunctionAccessName(Flags));
		Item->SetStringField(TEXT("category"), MetaData->Category.ToString());
		Item->SetStringField(TEXT("tooltip"), MetaData->ToolTip.ToString());
		Item->SetStringField(TEXT("keywords"), MetaData->Keywords.ToString());
		Functions.Add(MakeShared<FJsonValueObject>(Item));
	}

	Result->SetStringField(TEXT("path"), Blueprint->GetPathName());
	Result->SetNumberField(TEXT("count"), Functions.Num());
	Result->SetArrayField(TEXT("functions"), Functions);
	return MCPResponse::Ok(Result);
}

// ---------------------------------------------------------------------------
// Widget property bindings
//
// A binding ("ToolTipWidget on btButton is filled by GetToolTipWidget") is a FDelegateEditorBinding
// on the Widget Blueprint. Nothing could read one and nothing could set one, so a binding pointing at
// a function that no longer exists looked exactly like a function nothing calls - which is how a
// stale binding turns into an unused-function lint finding. set_widget_property_binding mirrors the
// editor's own OnBind chain in UMGDetailCustomizations.cpp, including the MemberGuid that keeps a
// binding attached across a function rename, and refuses a binding the compiler would reject.
// ---------------------------------------------------------------------------

TSharedRef<FJsonObject> FMCPCommandHandler::HandleSetWidgetPropertyBinding(const TSharedPtr<FJsonObject>& Params)
{
	TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();

	FString Path, WidgetName, PropertyName;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path) ||
		!Params->TryGetStringField(TEXT("widget"), WidgetName) || WidgetName.IsEmpty() ||
		!Params->TryGetStringField(TEXT("property"), PropertyName) || PropertyName.IsEmpty())
	{
		return FailVar(Result, TEXT("missing_param"), TEXT("path, widget and property are all required."));
	}

	FString LoadError;
	UWidgetBlueprint* Blueprint = LoadWidgetBlueprint(Path, LoadError);
	if (!Blueprint)
	{
		return FailVar(Result, TEXT("blueprint_not_found"), LoadError);
	}

	UWidget* Target = Blueprint->WidgetTree->FindWidget(FName(*WidgetName));
	if (!Target)
	{
		return FailVar(Result, TEXT("widget_not_found"), FString::Printf(
			TEXT("This Widget Blueprint has no widget called \"%s\"."), *WidgetName));
	}

	const FName PropertyFName(*PropertyName);
	TArray<FDelegateEditorBinding>& Bindings = Blueprint->Bindings;
	const int32 ExistingIndex = Bindings.IndexOfByPredicate(
		[&WidgetName, PropertyFName](const FDelegateEditorBinding& Binding)
		{
			return Binding.ObjectName == WidgetName && Binding.PropertyName == PropertyFName;
		});

	// An absent or empty functionName means "remove the binding", the same gesture as clearing the
	// field in the details panel.
	FString FunctionName;
	Params->TryGetStringField(TEXT("functionName"), FunctionName);

	if (FunctionName.IsEmpty())
	{
		if (ExistingIndex == INDEX_NONE)
		{
			return FailVar(Result, TEXT("binding_not_found"), FString::Printf(
				TEXT("\"%s.%s\" has no binding to remove."), *WidgetName, *PropertyName));
		}

		const FString WasFunction = Bindings[ExistingIndex].FunctionName.ToString();

		const FScopedTransaction Transaction(NSLOCTEXT("UnrealMCPBridge", "MCPRemoveWidgetBinding", "MCP: Remove Widget Binding"));
		Blueprint->Modify();
		Bindings.RemoveAt(ExistingIndex);
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

		Result->SetStringField(TEXT("widget"), WidgetName);
		Result->SetStringField(TEXT("property"), PropertyName);
		Result->SetStringField(TEXT("removed"), WasFunction);
		Result->SetStringField(TEXT("next"), TEXT("Compile this Widget Blueprint, then save it."));
		return MCPResponse::Ok(Result);
	}

	UFunction* Function = Blueprint->SkeletonGeneratedClass
		? Blueprint->SkeletonGeneratedClass->FindFunctionByName(FName(*FunctionName), EIncludeSuperFlag::IncludeSuper)
		: nullptr;
	if (!Function)
	{
		return FailVar(Result, TEXT("function_not_found"), FString::Printf(
			TEXT("This Widget Blueprint has no function called \"%s\". Its function graphs are: %s"),
			*FunctionName, *FunctionGraphNames(Blueprint)));
	}

	// A property binding resolves the delegate "<property>Delegate" on the widget (IsBindingValid in
	// WidgetBlueprint.cpp), and the compiler insists that delegate be filled by a pure function. A
	// non-pure one here would compile straight to an error, so it is refused before anything is written.
	FDelegateProperty* BindableProperty = FindFProperty<FDelegateProperty>(
		Target->GetClass(), FName(*(PropertyName + TEXT("Delegate"))));
	if (BindableProperty && !Function->HasAnyFunctionFlags(FUNC_Const | FUNC_BlueprintPure))
	{
		return FailVar(Result, TEXT("function_not_pure"), FString::Printf(
			TEXT("\"%s\" is neither Pure nor Const, and a property binding must be filled by a pure ")
			TEXT("function. Set const:true with set_function_flags first."), *FunctionName));
	}

	FDelegateEditorBinding Binding;
	Binding.ObjectName = WidgetName;
	Binding.PropertyName = PropertyFName;
	Binding.FunctionName = Function->GetFName();
	Binding.Kind = EBindingKind::Function;
	// The GUID is what keeps the binding attached when the function is later renamed; the editor sets
	// it for graph functions and leaves it invalid for native ones, which is exactly this fallback.
	UBlueprint::GetGuidFromClassByFieldName<UFunction>(Function->GetOwnerClass(), Function->GetFName(), Binding.MemberGuid);
	Binding.SourcePath.Segments.Add(FEditorPropertyPathSegment(Function));

	const FString WasFunction = (ExistingIndex != INDEX_NONE) ? Bindings[ExistingIndex].FunctionName.ToString() : FString();

	const FScopedTransaction Transaction(NSLOCTEXT("UnrealMCPBridge", "MCPSetWidgetBinding", "MCP: Set Widget Binding"));
	Blueprint->Modify();

	if (ExistingIndex != INDEX_NONE)
	{
		Bindings.RemoveAt(ExistingIndex);
	}
	Bindings.Add(Binding);

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

	Result->SetStringField(TEXT("widget"), WidgetName);
	Result->SetStringField(TEXT("property"), PropertyName);
	Result->SetStringField(TEXT("from"), WasFunction);
	Result->SetStringField(TEXT("to"), FunctionName);
	Result->SetBoolField(TEXT("memberGuid"), Binding.MemberGuid.IsValid());
	Result->SetStringField(TEXT("next"), TEXT("Compile this Widget Blueprint, then save it."));
	return MCPResponse::Ok(Result);
}

TSharedRef<FJsonObject> FMCPCommandHandler::HandleListWidgetBindings(const TSharedPtr<FJsonObject>& Params)
{
	TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();

	FString Path;
	if (!Params.IsValid() || !Params->TryGetStringField(TEXT("path"), Path))
	{
		return FailVar(Result, TEXT("missing_param"), TEXT("path is required."));
	}

	FString LoadError;
	UWidgetBlueprint* Blueprint = LoadWidgetBlueprint(Path, LoadError);
	if (!Blueprint)
	{
		return FailVar(Result, TEXT("blueprint_not_found"), LoadError);
	}

	TArray<TSharedPtr<FJsonValue>> Items;
	for (const FDelegateEditorBinding& Binding : Blueprint->Bindings)
	{
		TSharedRef<FJsonObject> Item = MakeShared<FJsonObject>();
		Item->SetStringField(TEXT("widget"), Binding.ObjectName);
		Item->SetStringField(TEXT("property"), Binding.PropertyName.ToString());
		Item->SetStringField(TEXT("function"), Binding.FunctionName.ToString());
		Item->SetStringField(TEXT("kind"), Binding.Kind == EBindingKind::Function ? TEXT("function") : TEXT("property"));
		if (!Binding.SourceProperty.IsNone())
		{
			Item->SetStringField(TEXT("sourceProperty"), Binding.SourceProperty.ToString());
		}
		Item->SetBoolField(TEXT("hasGuid"), Binding.MemberGuid.IsValid());
		Items.Add(MakeShared<FJsonValueObject>(Item));
	}

	Result->SetStringField(TEXT("path"), Blueprint->GetPathName());
	Result->SetNumberField(TEXT("count"), Items.Num());
	Result->SetArrayField(TEXT("bindings"), Items);
	return MCPResponse::Ok(Result);
}
