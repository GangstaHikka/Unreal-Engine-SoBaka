// Andriy Kalysh - 2026. All Rights Reserved.

// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Containers/Utf8String.h"
#include "HAL/PlatformProcess.h"
#include "HAL/Runnable.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "Serialization/JsonWriter.h"
#include "TraceServices/Model/AnalysisSession.h"

#include <atomic>

class FJsonObject;
class FRunnableThread;

namespace TraceServices
{
class ITimingProfilerProvider;
class ITimingProfilerTimerReader;
} // namespace TraceServices

namespace X::Editor
{

using FRedoxJsonWriter = TJsonWriter<UTF8CHAR, TCondensedJsonPrintPolicy<UTF8CHAR>>;

struct FRedoxExportOptions
{
	bool bSummary = true;
	bool bFrames = true;
	bool bCpuScopes = true;
	bool bGpuScopes = true;
	bool bGpuFences = false;
	bool bTasks = false;
	bool bRdgGraphs = true;
	bool bRdgDetail = false;
	bool bLogs = true;
	bool bBookmarks = true;
	bool bCounters = true;
	bool bNoiseScopes = false;

	TArray<FString> ExcludePatterns;
	TArray<FString> WaitPatterns;
	double MinScopeSeconds = 0.0;
	double HitchMilliseconds = 0.0;
	int32 TopTimers = 25;
	int32 MaxHitches = 10;

	static const TCHAR* DefaultExports;
	static const TCHAR* DefaultExclude;
	static const TCHAR* DefaultWaits;
	static FRedoxExportOptions FromCommandLine(const TCHAR* CommandLine);
	FString DescribeExports() const;
	bool IsExcluded(const TCHAR* TimerName) const;
	bool IsWait(const FString& Name) const;
};

class FRedoxSessionExporter : public FRunnable
{
public:
	virtual ~FRedoxSessionExporter() override;
	bool Start(const FString& Executable, const FString& OutputDirectory, const FString& InStatusFile);
	bool Attach(TSharedPtr<const TraceServices::IAnalysisSession> InSession);
	void Shutdown();
	bool IsFinished() const
	{
		return bFinished.load();
	}
	bool IsStopRequested() const
	{
		return bStopRequested.load();
	}
	virtual uint32 Run() override;
	virtual void Stop() override
	{
		bStopRequested.store(true);
	}

private:
	struct FCursor
	{
		double Time = -1.0;
		uint64 CountAtTime = 0;
		uint64 ExportedRecords = 0;
		uint64 ExcludedRecords = 0;
		uint64 ShortRecords = 0;
	};

	struct FCounterSample
	{
		double Time;
		double FloatValue;
		int64 IntegerValue;
	};

	struct FCounterBuffer
	{
		FCursor Cursor;
		TArray<FCounterSample> Samples;
		int32 NextSample = 0;
		double LastScan = -1.0;
		bool bFinalSnapshot = false;
		bool bHasLastValue = false;
		double LastFloatValue = 0.0;
		int64 LastIntegerValue = 0;
	};

	struct FScopeColumns
	{
		TArray<int32> Defs;
		TArray<int64> Starts;
		TArray<int64> Durations;
		TArray<int32> Depths;
		TArray<int64> Exclusive;
		TArray<int32> IncompleteIndices;
		TArray<int32> TaskIndices;
		TArray<FString> TaskIds;
		TArray<int32> WaitIndices;
		TArray<TArray<FString>> WaitedTasks;

		bool IsEmpty() const
		{
			return Defs.IsEmpty();
		}
	};

	using FLines = TArray<FUtf8String>;

	template <typename FBody>
	void Emit(FLines& Lines, const TCHAR* Kind, FBody&& Body);
	void EmitObject(FLines& Lines, const TSharedRef<FJsonObject>& Object);
	void EmitScopes(FLines& Lines, const TCHAR* Kind, const FScopeColumns& Columns, int64 BaseTick, TFunctionRef<void(FRedoxJsonWriter&)> Header);
	int32 ResolveDef(const TraceServices::ITimingProfilerProvider& Timing, const TraceServices::ITimingProfilerTimerReader& Reader, uint32 TimerIndex,
		FLines& Lines);
	TSharedRef<FJsonObject> Record(const TCHAR* Kind) const;
	bool Collect(FLines& Lines, bool bFinal);
	void CollectSummary(FLines& Lines);
	void CollectTimelineSummary(FLines& Lines, TFunctionRef<void()> Heartbeat);
	FString FormatEventName(const TraceServices::ITimingProfilerProvider& Timing, const TraceServices::ITimingProfilerTimerReader& Reader,
		uint32 TimerIndex, bool bNormalize) const;
	bool SendLines(FLines& Lines, bool bInterruptible = true);
	bool Flush();
	void PollChild();
	void WriteStatus(const TCHAR* State, const FString& Error = FString());
	void CloseChild();

	FRedoxExportOptions Options;
	TSharedPtr<const TraceServices::IAnalysisSession> Session;
	FRunnableThread* Thread = nullptr;
	FProcHandle Process;
	void* ChildInputRead = nullptr;
	void* InputWrite = nullptr;
	void* OutputRead = nullptr;
	void* ChildOutputWrite = nullptr;
	FString ChildOutput;
	FString ReceiverError;
	FUtf8String PendingOutput;
	TArray<int32> TimerDefs;
	TMap<uint32, int32> MetadataDefs;
	TMap<FString, int32> DefKeys;
	TMap<uint32, int32> EventNameVariants;
	FString StatusFile;
	FString Archive;
	FString SessionId;
	uint64 Sequence = 0;
	uint64 SentSequence = 0;
	uint64 SentBytes = 0;
	std::atomic<double> WriteStarted = 0.0;
	std::atomic<bool> bPipeStalled = false;
	uint32 OwnerProcessId = 0;
	double LastOwnerCheck = 0.0;
	double LastReceiverActivity = 0.0;
	uint64 AcknowledgedRecords = 0;
	uint64 AcknowledgedEvents = 0;
	const TCHAR* Stage = TEXT("Starting");
	bool bReady = false;
	bool bDone = false;
	std::atomic<bool> bStopRequested = false;
	std::atomic<bool> bFinished = false;
	TMap<uint32, FCursor> CpuCursors;
	TMap<uint32, FCursor> GpuCursors;
	TMap<uint32, FCursor> FenceCursors;
	TSet<uint64> KnownTasks;
	TArray<uint64> PendingTasks;
	int32 NextPendingTask = 0;
	double LastTaskDiscovery = -1.0;
	bool bFinalTasksDiscovered = false;
	uint64 NextGraph = 0;
	uint64 NextGraphItem = 0;
	TMap<uint32, FCounterBuffer> CounterBuffers;
	uint64 NextLog = 0;
	uint64 NextBookmark = 0;
	uint64 NextGameFrame = 0;
	uint64 NextRenderingFrame = 0;
};

} // namespace X::Editor
