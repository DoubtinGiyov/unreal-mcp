using namespace System.IO

# Create a throwaway Unreal project that hosts our editor plugin(s) as SOURCE (junctioned),
# build it, and run C++ automation tests headless. Modelled on K2-Workbench's
# scripts/New-BenchmarkProject.ps1, but built for `Automation RunTests` rather than a live
# benchmark editor.
#
# Source plugins are junctioned into <Project>/Plugins, so UnrealBuildTool compiles them
# in-place. Nothing is packaged, and neither source repo is modified.

[CmdletBinding()]
param(
    # Engine root, e.g. "C:\Program Files\Epic Games\UE_5.6".
    [Parameter(Mandatory)][string]$EngineRoot,

    # Where to create the throwaway project. Defaults to <repo>\.build\test-project.
    [string]$Directory,

    # Which plugin(s) to junction in and build. "UnrealMCPBridge" is ours; "K2Workbench" is the
    # colleague's fork. Pass both to compare in one project.
    [string[]]$Plugins = @('UnrealMCPBridge'),

    # Automation filter(s) passed to `Automation RunTests`. Separate by "+".
    [string]$TestFilter = 'UnrealMCPBridge',

    # Build the project's modules only; do not launch the editor / run tests.
    [switch]$BuildOnly,

    # Keep an existing project instead of recreating it. Use this to skip the first (slow) build.
    [switch]$Keep
)

$ErrorActionPreference = 'Stop'

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
if (-not $Directory) { $Directory = Join-Path $RepoRoot '.build\test-project' }

# Source location of each supported plugin (the folder holding its .uplugin).
$PluginSources = @{
    UnrealMCPBridge = (Join-Path $RepoRoot 'UnrealMCPBridge')
    K2Workbench     = if ($env:K2_WORKBENCH_SOURCE) { $env:K2_WORKBENCH_SOURCE } else { Join-Path $RepoRoot '..\K2-Workbench' }
}
# Engine plugins a source plugin needs switched on in the project to load.
$PluginRequirements = @{
    K2Workbench = @('EnhancedInput', 'Niagara', 'PythonScriptPlugin')
}

# Plugins copied instead of junctioned. UnrealBuildTool writes Intermediate/ and Binaries/ into
# whatever plugin folder it builds; a reparse point would therefore drop build artefacts into the
# colleague's source repository, which is not ours to litter. Ours can be junctioned safely.
$CopiedPlugins = @('K2Workbench')
$PluginCopyEntries = @('Source', 'Config', 'Resources', 'Shaders')

# When the comparison fixture is wanted, the game module gets K2-Workbench and the editor headers
# the Phase 2 tests need: scripts/K2Compare/MCPK2CompareTests.cpp.
$CompareTestSources = @('K2Compare\MCPK2CompareTests.cpp', 'K2Compare\MCPK2FunctionFlagsProbe.cpp')

$EditorCmd = Join-Path $EngineRoot 'Engine/Binaries/Win64/UnrealEditor-Cmd.exe'
if (-not (Test-Path -LiteralPath $EditorCmd)) { throw "UnrealEditor-Cmd.exe not found under $EngineRoot." }
$BuildBat = Join-Path $EngineRoot 'Engine/Build/BatchFiles/Build.bat'
if (-not (Test-Path -LiteralPath $BuildBat)) { throw "Build.bat not found under $EngineRoot." }

# `powershell -File` does not split a comma list into an array, so accept both forms:
# -Plugins A,B and -Plugins A -Plugins B.
$requested = @($Plugins | ForEach-Object { $_ -split ',' } | Where-Object { $_ } | Select-Object -Unique)
foreach ($name in $requested) {
    if (-not $PluginSources.ContainsKey($name)) { throw "Unknown plugin '$name'. Known: $($PluginSources.Keys -join ', ')." }
    $source = $PluginSources[$name]
    if (-not (Test-Path -LiteralPath (Join-Path $source "$name.uplugin"))) {
        throw "Source for '$name' has no $name.uplugin at $source."
    }
}

if ((Test-Path -LiteralPath $Directory) -and -not $Keep) {
    Remove-Item -LiteralPath $Directory -Recurse -Force
}
$PluginsDir = Join-Path $Directory 'Plugins'
New-Item -ItemType Directory -Path $PluginsDir -Force | Out-Null

# Junction or copy each source plugin into the project.
foreach ($name in $requested) {
    $link = Join-Path $PluginsDir $name
    if (Test-Path -LiteralPath $link) { continue }
    if ($CopiedPlugins -contains $name) {
        New-Item -ItemType Directory -Path $link -Force | Out-Null
        Copy-Item -LiteralPath (Join-Path $PluginSources[$name] "$name.uplugin") -Destination $link
        foreach ($entry in $PluginCopyEntries) {
            $from = Join-Path $PluginSources[$name] $entry
            if (Test-Path -LiteralPath $from) { Copy-Item -LiteralPath $from -Destination $link -Recurse -Force }
        }
        Write-Host "copied $name from $($PluginSources[$name])"
    } else {
        New-Item -ItemType Junction -Path $link -Target $PluginSources[$name] | Out-Null
        Write-Host "junctioned $name -> $($PluginSources[$name])"
    }
}

# The Phase 2 probe drives the real bridge by calling FMCPCommandHandler::Dispatch - the exact
# entry point the MCP server uses. The class is not exported, so a caller in another module cannot
# link it. Export just that one entry point, and only in the COPY under the throwaway project;
# the colleague's repository is never touched.
if ($requested -contains 'K2Workbench' -and $CopiedPlugins -contains 'K2Workbench') {
    $header = Join-Path $PluginsDir 'K2Workbench\Source\K2Workbench\Public\MCPCommandHandler.h'
    if (Test-Path -LiteralPath $header) {
        (Get-Content -LiteralPath $header -Raw) `
            -replace 'static TSharedRef<FJsonObject> Dispatch\(', 'static K2WORKBENCH_API TSharedRef<FJsonObject> Dispatch(' |
            Set-Content -LiteralPath $header -NoNewline
    }
}

# The project descriptor: engine version plus every requested plugin and its requirements.
$enabled = [System.Collections.Generic.List[hashtable]]::new()
foreach ($name in $requested) { $enabled.Add(@{ Name = $name; Enabled = $true }) }
foreach ($name in $requested) {
    if ($PluginRequirements.ContainsKey($name)) {
        foreach ($req in $PluginRequirements[$name]) {
            if (-not ($enabled | Where-Object { $_.Name -eq $req })) { $enabled.Add(@{ Name = $req; Enabled = $true }) }
        }
    }
}
$ProjectName = 'MCPTestProject'
$ProjectPath = Join-Path $Directory "$ProjectName.uproject"
@{
    FileVersion       = 3
    EngineAssociation = (Split-Path $EngineRoot -Leaf) -replace '^UE_', ''
    Modules           = @(@{ Name = $ProjectName; Type = 'Runtime'; LoadingPhase = 'Default' })
    Plugins           = $enabled
} | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $ProjectPath -Encoding utf8
Write-Host "project: $ProjectPath"

# A source project needs a game module and its target rules, or UBT has no
# `<Project>Editor` target to build the plugins against.
$SourceDir = Join-Path $Directory 'Source'
$ModuleDir = Join-Path $SourceDir $ProjectName
New-Item -ItemType Directory -Path $ModuleDir -Force | Out-Null

@"
using UnrealBuildTool;
using System.Collections.Generic;

public class ${ProjectName}Target : TargetRules
{
	public ${ProjectName}Target(TargetInfo Target) : base(Target)
	{
		Type = TargetType.Game;
		DefaultBuildSettings = BuildSettingsVersion.V5;
		IncludeOrderVersion = EngineIncludeOrderVersion.Latest;
		ExtraModuleNames.Add("$ProjectName");
	}
}
"@ | Set-Content -LiteralPath (Join-Path $SourceDir "$ProjectName.Target.cs") -Encoding utf8

@"
using UnrealBuildTool;
using System.Collections.Generic;

public class ${ProjectName}EditorTarget : TargetRules
{
	public ${ProjectName}EditorTarget(TargetInfo Target) : base(Target)
	{
		Type = TargetType.Editor;
		DefaultBuildSettings = BuildSettingsVersion.V5;
		IncludeOrderVersion = EngineIncludeOrderVersion.Latest;
		ExtraModuleNames.Add("$ProjectName");
	}
}
"@ | Set-Content -LiteralPath (Join-Path $SourceDir "${ProjectName}Editor.Target.cs") -Encoding utf8

$editorDeps = if ($requested -contains 'K2Workbench') {
@'

		// Only the editor target carries the Phase 2 comparison tests (scripts/K2Compare).
		if (Target.bBuildEditor)
		{
			PrivateDependencyModuleNames.AddRange(new string[]
			{
				"UnrealEd", "BlueprintGraph", "Kismet", "KismetCompiler", "GraphEditor",
				"Json", "JsonUtilities", "K2Workbench"
			});
		}
'@
} else { '' }

@"
using UnrealBuildTool;

public class $ProjectName : ModuleRules
{
	public $ProjectName(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
		PublicDependencyModuleNames.AddRange(new string[] { "Core", "CoreUObject", "Engine" });
$editorDeps	}
}
"@ | Set-Content -LiteralPath (Join-Path $ModuleDir "$ProjectName.Build.cs") -Encoding utf8

@"
#include "Modules/ModuleManager.h"

IMPLEMENT_PRIMARY_GAME_MODULE(FDefaultGameModuleImpl, $ProjectName, "$ProjectName");
"@ | Set-Content -LiteralPath (Join-Path $ModuleDir "$ProjectName.cpp") -Encoding utf8

# Phase 2 comparison tests, when K2-Workbench is part of the host. They are copied into the game
# module (which now depends on K2Workbench) rather than living in either plugin.
if ($requested -contains 'K2Workbench') {
    $privateDir = Join-Path $ModuleDir 'Private'
    New-Item -ItemType Directory -Path $privateDir -Force | Out-Null
    foreach ($relative in $CompareTestSources) {
        $source = Join-Path $PSScriptRoot $relative
        if (-not (Test-Path -LiteralPath $source)) { throw "Missing comparison test source: $source" }
        Copy-Item -LiteralPath $source -Destination $privateDir -Force
        Write-Host "added $(Split-Path $relative -Leaf) to the game module"
    }
}

# Build the editor target. This is the slow part on a cold run; -Keep skips it afterwards.
Write-Host "building ${ProjectName}Editor ..."
& $BuildBat "$($ProjectName)Editor" Win64 Development "-project=$ProjectPath" -waitmutex
if ($LASTEXITCODE -ne 0) { throw "Build failed with exit code $LASTEXITCODE." }

if ($BuildOnly) { Write-Host 'build complete (-BuildOnly)'; return }

# Run the automation tests, headless. -testexit makes the editor quit once the queue drains.
$reports = Join-Path $Directory 'TestReports'
New-Item -ItemType Directory -Path $reports -Force | Out-Null
Write-Host "running automation: $TestFilter"
& $EditorCmd $ProjectPath `
    "-ExecCmds=Automation RunTests $TestFilter" `
    -unattended -nop4 -nullrhi -nosplash -NoSound `
    '-testexit=Automation Test Queue Empty' `
    "-ReportExportPath=$reports"
$code = $LASTEXITCODE
Write-Host "editor exit code: $code"
Write-Host "reports: $reports"

$index = Join-Path $reports 'index.json'
if (Test-Path -LiteralPath $index) {
    Write-Host '--- report index.json ---'
    Get-Content -LiteralPath $index -Raw
}
exit $code
