// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"

#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "Misc/CommandLine.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/ConfigContext.h"
#include "Misc/DateTime.h"
#include "Misc/Guid.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"

namespace UE::Insights
{

struct FRedoxStatus
{
	FString State = TEXT("Configured");
	FString Error;
	FString Archive;
	int64 Records = 0;
};

struct FRedoxExportCategory
{
	const TCHAR* Name;
	const TCHAR* Label;
	const TCHAR* Tooltip;
};

/** Contains all settings for the Unreal Insights, accessible through the main manager. */
class FInsightsFrontendSettings
{
public:
	FInsightsFrontendSettings(bool bInIsDefault = false)
		: bIsEditing(false)
		, bIsDefault(bInIsDefault)
		, bAutoConnect(true)
		, bAutoStartAnalysis(false)
	{
		if (!bIsDefault)
		{
			LoadFromConfig();
			if (FParse::Param(FCommandLine::Get(), TEXT("Redox")))
			{
				bRedoxEnabled = true;
			}
			FParse::Value(FCommandLine::Get(), TEXT("RedoxExe="), RedoxExecutable);
			FParse::Value(FCommandLine::Get(), TEXT("RedoxOutput="), RedoxOutputDirectory);
			RedoxStatusFile = FPaths::ConvertRelativePathToFull(FPaths::Combine(FPaths::ProjectSavedDir(),
				TEXT("REDox"), TEXT("frontend-") + FGuid::NewGuid().ToString(EGuidFormats::Digits) + TEXT(".ini")));
		}
	}

	~FInsightsFrontendSettings() = default;

	void LoadFromConfig()
	{
		if (!FConfigContext::ReadIntoGConfig().Load(TEXT("UnrealInsightsFrontendSettings"), SettingsIni))
		{
			return;
		}

		GConfig->GetBool(TEXT("Insights.SessionBrowser"), TEXT("AutoConnect"), bAutoConnect, SettingsIni);
		GConfig->GetBool(TEXT("Insights.SessionBrowser"), TEXT("AutoStartAnalysis"), bAutoStartAnalysis, SettingsIni);
		GConfig->GetString(TEXT("Insights.SessionBrowser"), TEXT("AutoStartAnalysisPlatform"), AutoStartAnalysisPlatform, SettingsIni);
		GConfig->GetString(TEXT("Insights.SessionBrowser"), TEXT("AutoStartAnalysisAppName"), AutoStartAnalysisAppName, SettingsIni);
		GConfig->GetBool(TEXT("Insights.REDox"), TEXT("Enabled"), bRedoxEnabled, SettingsIni);
		GConfig->GetString(TEXT("Insights.REDox"), TEXT("Executable"), RedoxExecutable, SettingsIni);
		GConfig->GetString(TEXT("Insights.REDox"), TEXT("OutputDirectory"), RedoxOutputDirectory, SettingsIni);
		GConfig->GetString(TEXT("Insights.REDox"), TEXT("Exports"), RedoxExports, SettingsIni);
		GConfig->GetString(TEXT("Insights.REDox"), TEXT("Exclude"), RedoxExclude, SettingsIni);
		GConfig->GetString(TEXT("Insights.REDox"), TEXT("Waits"), RedoxWaits, SettingsIni);
		GConfig->GetFloat(TEXT("Insights.REDox"), TEXT("MinScopeUs"), RedoxMinScopeUs, SettingsIni);
		GConfig->GetFloat(TEXT("Insights.REDox"), TEXT("HitchMs"), RedoxHitchMs, SettingsIni);
		GConfig->GetInt(TEXT("Insights.REDox"), TEXT("TopTimers"), RedoxTopTimers, SettingsIni);
		GConfig->GetInt(TEXT("Insights.REDox"), TEXT("MaxHitches"), RedoxMaxHitches, SettingsIni);
	}

	void SaveToConfig()
	{
		GConfig->SetBool(TEXT("Insights.SessionBrowser"), TEXT("AutoConnect"), bAutoConnect, SettingsIni);
		GConfig->SetBool(TEXT("Insights.SessionBrowser"), TEXT("AutoStartAnalysis"), bAutoStartAnalysis, SettingsIni);
		GConfig->SetString(TEXT("Insights.SessionBrowser"), TEXT("AutoStartAnalysisPlatform"), *AutoStartAnalysisPlatform, SettingsIni);
		GConfig->SetString(TEXT("Insights.SessionBrowser"), TEXT("AutoStartAnalysisAppName"), *AutoStartAnalysisAppName, SettingsIni);
		GConfig->SetBool(TEXT("Insights.REDox"), TEXT("Enabled"), bRedoxEnabled, SettingsIni);
		GConfig->SetString(TEXT("Insights.REDox"), TEXT("Executable"), *RedoxExecutable, SettingsIni);
		GConfig->SetString(TEXT("Insights.REDox"), TEXT("OutputDirectory"), *RedoxOutputDirectory, SettingsIni);
		GConfig->SetString(TEXT("Insights.REDox"), TEXT("Exports"), *RedoxExports, SettingsIni);
		GConfig->SetString(TEXT("Insights.REDox"), TEXT("Exclude"), *RedoxExclude, SettingsIni);
		GConfig->SetString(TEXT("Insights.REDox"), TEXT("Waits"), *RedoxWaits, SettingsIni);
		GConfig->SetFloat(TEXT("Insights.REDox"), TEXT("MinScopeUs"), RedoxMinScopeUs, SettingsIni);
		GConfig->SetFloat(TEXT("Insights.REDox"), TEXT("HitchMs"), RedoxHitchMs, SettingsIni);
		GConfig->SetInt(TEXT("Insights.REDox"), TEXT("TopTimers"), RedoxTopTimers, SettingsIni);
		GConfig->SetInt(TEXT("Insights.REDox"), TEXT("MaxHitches"), RedoxMaxHitches, SettingsIni);

		GConfig->Flush(false, SettingsIni);
	}

	void EnterEditMode()
	{
		bIsEditing = true;
	}

	void ExitEditMode()
	{
		bIsEditing = false;
	}

	const bool IsEditing() const
	{
		return bIsEditing;
	}

	const FInsightsFrontendSettings& GetDefaults() const
	{
		return Defaults;
	}

	void ResetToDefaults()
	{
		bAutoConnect = Defaults.bAutoConnect;
	}

	#define SET_AND_SAVE(Option, Value) { if (Option != Value) { Option = Value; SaveToConfig(); } }

	bool IsAutoConnectEnabled() const { return bAutoConnect; }
	void SetAutoConnect(bool bOnOff) { bAutoConnect = bOnOff; }
	void SetAndSaveAutoConnect(bool bOnOff) { SET_AND_SAVE(bAutoConnect, bOnOff); }

	bool IsAutoStartAnalysisEnabled() const { return bAutoStartAnalysis; }
	void SetAutoStartAnalysis(bool bOnOff) { bAutoStartAnalysis = bOnOff; }
	void SetAndSaveAutoStartAnalysis(bool bOnOff) { SET_AND_SAVE(bAutoStartAnalysis, bOnOff); }

	FString GetAutoStartAnalysisPlatform() const { return AutoStartAnalysisPlatform; }
	void SetAutoStartAnalysisPlatform(const FString& Value) { AutoStartAnalysisPlatform = Value; }
	void SetAndSaveAutoStartAnalysisPlatform(const FString& Value) { SET_AND_SAVE(AutoStartAnalysisPlatform, Value); }

	FString GetAutoStartAnalysisAppName() const { return AutoStartAnalysisAppName; }
	void SetAutoStartAnalysisAppName(const FString& Value) { AutoStartAnalysisAppName = Value; }
	void SetAndSaveAutoStartAnalysisAppName(const FString& Value) { SET_AND_SAVE(AutoStartAnalysisAppName, Value); }

	bool IsRedoxEnabled() const { return bRedoxEnabled; }
	void SetAndSaveRedoxEnabled(bool bOnOff) { SET_AND_SAVE(bRedoxEnabled, bOnOff); }

	// AK CHANGES - X:RE:Dox
	FString GetRedoxExecutable() const
	{
		if (!RedoxExecutable.IsEmpty() && IFileManager::Get().FileExists(*RedoxExecutable))
		{
			return RedoxExecutable;
		}
		const FString BuiltExecutable = FPaths::ConvertRelativePathToFull(
			FPaths::Combine(FPaths::EngineDir(), TEXT("Binaries/DotNET/XREDox/REDox.Unreal.exe")));
		return IFileManager::Get().FileExists(*BuiltExecutable) ? BuiltExecutable : RedoxExecutable;
	}
	void SetAndSaveRedoxExecutable(const FString& Value) { SET_AND_SAVE(RedoxExecutable, Value); }

	FString GetRedoxOutputDirectory() const
	{
		return FPaths::ConvertRelativePathToFull(RedoxOutputDirectory.IsEmpty()
			? FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("REDox"))
			: RedoxOutputDirectory);
	}

	void SetAndSaveRedoxOutputDirectory(const FString& Value) { SET_AND_SAVE(RedoxOutputDirectory, Value); }

	const FString& GetRedoxExclude() const { return RedoxExclude; }
	void SetAndSaveRedoxExclude(const FString& Value) { SET_AND_SAVE(RedoxExclude, Value.Replace(TEXT("\""), TEXT(""))); }

	const FString& GetRedoxWaits() const
	{
		return RedoxWaits;
	}
	void SetAndSaveRedoxWaits(const FString& Value)
	{
		SET_AND_SAVE(RedoxWaits, Value.Replace(TEXT("\""), TEXT("")));
	}

	float GetRedoxMinScopeUs() const { return RedoxMinScopeUs; }
	void SetAndSaveRedoxMinScopeUs(float Value) { SET_AND_SAVE(RedoxMinScopeUs, FMath::Max(0.0f, Value)); }

	float GetRedoxHitchMs() const { return RedoxHitchMs; }
	void SetAndSaveRedoxHitchMs(float Value) { SET_AND_SAVE(RedoxHitchMs, FMath::Max(0.0f, Value)); }

	int32 GetRedoxTopTimers() const { return RedoxTopTimers; }
	void SetAndSaveRedoxTopTimers(int32 Value) { SET_AND_SAVE(RedoxTopTimers, FMath::Clamp(Value, 1, 200)); }

	int32 GetRedoxMaxHitches() const { return RedoxMaxHitches; }
	void SetAndSaveRedoxMaxHitches(int32 Value) { SET_AND_SAVE(RedoxMaxHitches, FMath::Clamp(Value, 0, 100)); }

	#undef SET_AND_SAVE

	const FString& GetRedoxStatusFile() const { return RedoxStatusFile; }

	static TConstArrayView<FRedoxExportCategory> GetRedoxExportCategories()
	{
		static const FRedoxExportCategory Categories[] =
		{
			{ TEXT("Summary"), TEXT("LLM summary"), TEXT("Per-phase frame percentiles and timer stats, the worst hitches, startup, a typical frame per phase, and missed PSO precaches. Writes a .summary.md next to the capture.") },
			{ TEXT("Frames"), TEXT("Frames"), TEXT("Every game and rendering frame interval.") },
			{ TEXT("CpuScopes"), TEXT("CPU scopes"), TEXT("Raw CPU timing scopes, needed for report --frame drill-down.") },
			{ TEXT("GpuScopes"), TEXT("GPU scopes"), TEXT("Raw GPU timing scopes per queue.") },
			{ TEXT("GpuFences"), TEXT("GPU fences"), TEXT("GPU queue signal/wait fences.") },
			{ TEXT("Tasks"), TEXT("Tasks"), TEXT("Task biographies plus task/wait links on CPU scopes. Requires the task channel.") },
			{ TEXT("RdgGraphs"), TEXT("RDG graphs"), TEXT("One summary per render graph (pass, texture and buffer counts, transient memory).") },
			{ TEXT("RdgDetail"), TEXT("RDG passes and resources"), TEXT("Every RDG pass, scope, texture and buffer. Large.") },
			{ TEXT("Logs"), TEXT("Logs"), TEXT("Trace log messages. Requires the log channel.") },
			{ TEXT("Bookmarks"), TEXT("Bookmarks"), TEXT("Trace bookmarks. Requires the bookmark channel.") },
			{ TEXT("Counters"), TEXT("Counters"), TEXT("Counter samples. Requires the counters channel.") },
			{ TEXT("NoiseScopes"), TEXT("Keep noise scopes"), TEXT("Export scopes matching the exclude patterns instead of dropping them.") },
		};
		return Categories;
	}

	bool IsRedoxExportEnabled(const TCHAR* Name) const
	{
		TArray<FString> Names;
		RedoxExports.ParseIntoArray(Names, TEXT(","));
		return Names.ContainsByPredicate([Name](const FString& Item) { return Item.Equals(Name, ESearchCase::IgnoreCase); });
	}

	void SetAndSaveRedoxExportEnabled(const TCHAR* Name, bool bEnabled)
	{
		TArray<FString> Names;
		RedoxExports.ParseIntoArray(Names, TEXT(","));
		Names.RemoveAll([Name](const FString& Item) { return Item.Equals(Name, ESearchCase::IgnoreCase); });
		if (bEnabled)
		{
			Names.Add(Name);
		}
		RedoxExports = FString::Join(Names, TEXT(","));
		SaveToConfig();
	}

	bool IsRedoxAvailable() const
	{
		const FString Executable = GetRedoxExecutable();
		return bRedoxEnabled
			&& !Executable.IsEmpty()
			&& !Executable.Contains(TEXT("\""))
			&& !GetRedoxOutputDirectory().Contains(TEXT("\""))
			&& IFileManager::Get().FileExists(*Executable);
	}

	bool AppendRedoxArguments(FString& Arguments, const FString& StatusFile = FString()) const
	{
		if (!IsRedoxAvailable())
		{
			return false;
		}
		Arguments += FString::Printf(TEXT(" -Redox -RedoxOwnerPid=%u -RedoxExe=\"%s\" -RedoxOutput=\"%s\" -RedoxStatus=\"%s\""),
			FPlatformProcess::GetCurrentProcessId(),
			*FPaths::ConvertRelativePathToFull(GetRedoxExecutable()),
			*GetRedoxOutputDirectory(),
			*(StatusFile.IsEmpty() ? RedoxStatusFile : StatusFile));
		Arguments +=
			FString::Printf(TEXT(" -RedoxExports=\"%s\" -RedoxExclude=\"%s\" -RedoxWaits=\"%s\""), *RedoxExports, *RedoxExclude, *RedoxWaits);
		Arguments += FString::Printf(TEXT(" -RedoxMinScopeUs=%g -RedoxHitchMs=%g -RedoxTopTimers=%d -RedoxMaxHitches=%d"),
			RedoxMinScopeUs, RedoxHitchMs, RedoxTopTimers, RedoxMaxHitches);
		return true;
	}

	static FRedoxStatus ReadRedoxStatus(const FString& Filename)
	{
		FRedoxStatus Result;
		if (!IFileManager::Get().FileExists(*Filename))
		{
			return Result;
		}

		FConfigFile File;
		File.Read(Filename);
		File.GetString(TEXT("REDox"), TEXT("State"), Result.State);
		File.GetString(TEXT("REDox"), TEXT("Error"), Result.Error);
		File.GetString(TEXT("REDox"), TEXT("Archive"), Result.Archive);
		File.GetInt64(TEXT("REDox"), TEXT("Records"), Result.Records);
		int64 Updated = 0;
		File.GetInt64(TEXT("REDox"), TEXT("Updated"), Updated);

		const bool bRunning = Result.State == TEXT("Starting") || Result.State == TEXT("Ready")
			|| Result.State == TEXT("Live") || Result.State == TEXT("Draining");
		const int64 TimeoutSeconds = Result.State == TEXT("Starting") ? 30 : 10;
		if (bRunning && FDateTime::UtcNow().ToUnixTimestamp() - Updated > TimeoutSeconds)
		{
			Result.State = TEXT("Error");
			Result.Error = TEXT("REDox viewer stopped responding. Check the partial capture.");
		}
		return Result;
	}

	static void MarkRedoxStarting(const FString& Filename)
	{
		IFileManager::Get().MakeDirectory(*FPaths::GetPath(Filename), true);
		FConfigFile File;
		File.SetString(TEXT("REDox"), TEXT("State"), TEXT("Starting"));
		File.SetString(TEXT("REDox"), TEXT("Updated"), *FString::Printf(TEXT("%lld"), FDateTime::UtcNow().ToUnixTimestamp()));
		File.Write(Filename);
	}

private:
	/** Contains default settings. */
	static FInsightsFrontendSettings Defaults;

	/** Setting filename ini. */
	FString SettingsIni;

	/** Whether profiler settings is in edit mode. */
	bool bIsEditing;

	/** Whether this instance contains defaults. */
	bool bIsDefault;

	//////////////////////////////////////////////////
	// Actual settings.

	/** Whether Insights should signal to the Editor to auto connect and start tracing when Insights is running */
	bool bAutoConnect;

	/** Whether Insights should auto start analysis when a new live trace in received.*/
	bool bAutoStartAnalysis;

	/** If specified, auto-start analysis will be enabled only for live trace sessions with this specified Platform.*/
	FString AutoStartAnalysisPlatform;

	/** If specified, auto-start analysis will be enabled only for live trace sessions with this specified App Name.*/
	FString AutoStartAnalysisAppName;

	bool bRedoxEnabled = false;
	FString RedoxExecutable;
	FString RedoxOutputDirectory;
	FString RedoxExports = TEXT("Summary,Frames,CpuScopes,GpuScopes,RdgGraphs,Logs,Bookmarks,Counters");
	FString RedoxExclude = TEXT("FRHICommand*;TRHILambdaCommand*;BeginBreadcrumbGPU;EndBreadcrumbGPU;TaskWorkerIsLookingForWork;FWaitingQueue_Unpark*");
	FString RedoxWaits = TEXT("Game thread idle time;STAT_FCurlMultiPollIOManager_Poll*;STAT_EventLoop_TEventLoop_Run*");
	float RedoxMinScopeUs = 0.0f;
	float RedoxHitchMs = 0.0f;
	int32 RedoxTopTimers = 25;
	int32 RedoxMaxHitches = 10;
	FString RedoxStatusFile;
};

} // namespace UE::Insights
