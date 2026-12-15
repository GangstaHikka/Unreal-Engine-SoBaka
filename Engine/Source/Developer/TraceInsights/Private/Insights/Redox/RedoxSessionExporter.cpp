// Andriy Kalysh - 2026. All Rights Reserved.

// Copyright Epic Games, Inc. All Rights Reserved.

#include "RedoxSessionExporter.h"

#include "Algo/BinarySearch.h"
#include "Async/Async.h"
#include "Dom/JsonObject.h"
#include "Insights/Log.h"
#include "Insights/Redox/IRedoxRenderGraphProvider.h"
#include "TraceServices/Containers/Tables.h"
#include "TraceServices/Model/TasksProfiler.h"
#include "HAL/FileManager.h"
#include "HAL/RunnableThread.h"
#include "Misc/DateTime.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/EngineVersion.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/JsonSerializer.h"
#include "TraceServices/Model/Bookmarks.h"
#include "TraceServices/Model/Counters.h"
#include "TraceServices/Model/Frames.h"
#include "TraceServices/Model/Log.h"
#include "TraceServices/Model/Threads.h"
#include "TraceServices/Model/TimingProfiler.h"

namespace UE::Insights::TimingProfiler
{
void AppendTimingEventMetadataName(FString& InOutStr, const FString& InFormat, TArrayView<const uint8> InMetadata);
}

namespace X::Editor
{

	namespace REDOX_INTERNAL
	{

		constexpr double TicksPerSecond = 1.0e7;
		constexpr uint64 ProviderLimit = 512;
		constexpr uint64 ScopeLimit = 4096;
		constexpr int32 FrameTreeLimit = 400;
		constexpr uint32 FrameTreeMaxDepth = 8;
		constexpr int32 PsoEventLimit = 100;
		constexpr double LongScopeSeconds = 0.05;
		constexpr int32 LongScopeLimit = 40;
		constexpr double BoundarySettleSeconds = 0.25;

		int64 ToTicks(double Seconds)
		{
			return FMath::RoundToInt64(Seconds * TicksPerSecond);
		}

		int64 ToMicroseconds(double Seconds)
		{
			return FMath::IsFinite(Seconds) ? FMath::RoundToInt64(Seconds * 1.0e6) : 0;
		}

		struct FExportFlag
		{
			const TCHAR* Name;
			bool FRedoxExportOptions::* Member;
		};

		const FExportFlag ExportFlags[] = {
			{TEXT("Summary"), &FRedoxExportOptions::bSummary},
			{TEXT("Frames"), &FRedoxExportOptions::bFrames},
			{TEXT("CpuScopes"), &FRedoxExportOptions::bCpuScopes},
			{TEXT("GpuScopes"), &FRedoxExportOptions::bGpuScopes},
			{TEXT("GpuFences"), &FRedoxExportOptions::bGpuFences},
			{TEXT("Tasks"), &FRedoxExportOptions::bTasks},
			{TEXT("RdgGraphs"), &FRedoxExportOptions::bRdgGraphs},
			{TEXT("RdgDetail"), &FRedoxExportOptions::bRdgDetail},
			{TEXT("Logs"), &FRedoxExportOptions::bLogs},
			{TEXT("Bookmarks"), &FRedoxExportOptions::bBookmarks},
			{TEXT("Counters"), &FRedoxExportOptions::bCounters},
			{TEXT("NoiseScopes"), &FRedoxExportOptions::bNoiseScopes},
		};

		const TCHAR* ThreadGroup(const TCHAR* ThreadName)
		{
			const FStringView Name = ThreadName ? FStringView(ThreadName) : FStringView();
			if (Name.StartsWith(TEXTVIEW("RHIFrameFlipStatTracking")))
			{
				return nullptr;
			}
			return Name == TEXTVIEW("GameThread")			   ? TEXT("GameThread")
				   : Name.StartsWith(TEXTVIEW("RenderThread")) ? TEXT("RenderThread")
				   : Name.StartsWith(TEXTVIEW("RHI"))		   ? TEXT("RHI")
															   : TEXT("Workers");
		}

		FString NormalizeDigits(const FString& Text)
		{
			FString Result;
			Result.Reserve(Text.Len());
			for (int32 Index = 0; Index < Text.Len();)
			{
				if (FChar::IsDigit(Text[Index]) && (Index == 0 || !FChar::IsAlnum(Text[Index - 1])))
				{
					int32 End = Index;
					while (End < Text.Len() && FChar::IsDigit(Text[End]))
					{
						++End;
					}
					if (End == Text.Len() || !FChar::IsAlnum(Text[End]))
					{
						Result.AppendChar(TEXT('#'));
						Index = End;
						continue;
					}
				}
				Result.AppendChar(Text[Index++]);
			}
			return Result;
		}

		struct FIntervalSum
		{
			TArray<double> Starts;
			TArray<double> Ends;
			TArray<double> Before;
			bool bEverything = false;

			void Add(double Start, double End)
			{
				if (End <= Start)
				{
					return;
				}
				if (!Ends.IsEmpty() && Start <= Ends.Last())
				{
					Ends.Last() = FMath::Max(Ends.Last(), End);
					return;
				}
				Before.Add(Ends.IsEmpty() ? 0.0 : Before.Last() + Ends.Last() - Starts.Last());
				Starts.Add(Start);
				Ends.Add(End);
			}

			double At(double Time) const
			{
				if (bEverything)
				{
					return Time;
				}
				const int32 Index = Algo::UpperBound(Starts, Time) - 1;
				return Index < 0 ? 0.0 : Before[Index] + FMath::Clamp(Time - Starts[Index], 0.0, Ends[Index] - Starts[Index]);
			}

			double Between(double Start, double End) const
			{
				return End > Start ? At(End) - At(Start) : 0.0;
			}

			double FirstBusyAtOrAfter(double Time, double Limit) const
			{
				if (bEverything)
				{
					return Time;
				}
				int32 Index = Algo::UpperBound(Starts, Time) - 1;
				if (Index >= 0 && Ends[Index] > Time)
				{
					return Time;
				}
				++Index;
				return Index < Starts.Num() && Starts[Index] < Limit ? Starts[Index] : Limit;
			}

			double LastBusyAtOrBefore(double Time, double Limit) const
			{
				if (bEverything)
				{
					return Time;
				}
				const int32 Index = Algo::UpperBound(Starts, Time) - 1;
				if (Index < 0)
				{
					return Limit;
				}
				const double Last = FMath::Min(Ends[Index], Time);
				return Last > Limit ? Last : Limit;
			}
		};

		bool ParseTrailingNumber(const FString& Text, int64& OutNumber)
		{
			int32 Begin = Text.Len();
			while (Begin > 0 && FChar::IsDigit(Text[Begin - 1]))
			{
				--Begin;
			}
			if (Begin == Text.Len())
			{
				return false;
			}
			OutNumber = FCString::Atoi64(*Text.Mid(Begin));
			return true;
		}

	} // namespace REDOX_INTERNAL

const TCHAR* FRedoxExportOptions::DefaultExports = TEXT("Summary,Frames,CpuScopes,GpuScopes,RdgGraphs,Logs,Bookmarks,Counters");
const TCHAR* FRedoxExportOptions::DefaultExclude = TEXT("FRHICommand*;TRHILambdaCommand*;BeginBreadcrumbGPU;EndBreadcrumbGPU;TaskWorkerIsLookingForWork;FWaitingQueue_Unpark*");

const TCHAR* FRedoxExportOptions::DefaultWaits = TEXT("Game thread idle time;STAT_FCurlMultiPollIOManager_Poll*;STAT_EventLoop_TEventLoop_Run*");

FRedoxExportOptions FRedoxExportOptions::FromCommandLine(const TCHAR* CommandLine)
{
	FRedoxExportOptions Result;
	FString Exports = DefaultExports;
	FParse::Value(CommandLine, TEXT("RedoxExports="), Exports, false);
	TArray<FString> Names;
	Exports.ParseIntoArray(Names, TEXT(","));
	for (const REDOX_INTERNAL::FExportFlag& Flag : REDOX_INTERNAL::ExportFlags)
	{
		Result.*Flag.Member = Names.ContainsByPredicate(
			[&Flag](const FString& Name)
			{
				return Name.TrimStartAndEnd().Equals(Flag.Name, ESearchCase::IgnoreCase);
			});
	}

	FString Exclude = DefaultExclude;
	FParse::Value(CommandLine, TEXT("RedoxExclude="), Exclude, false);
	Exclude.ParseIntoArray(Result.ExcludePatterns, TEXT(";"));
	for (FString& Pattern : Result.ExcludePatterns)
	{
		Pattern.TrimStartAndEndInline();
	}
	Result.ExcludePatterns.RemoveAll(
		[](const FString& Pattern)
		{
			return Pattern.IsEmpty();
		});

	FString Waits = DefaultWaits;
	FParse::Value(CommandLine, TEXT("RedoxWaits="), Waits, false);
	Waits.ParseIntoArray(Result.WaitPatterns, TEXT(";"));
	for (FString& Pattern : Result.WaitPatterns)
	{
		Pattern.TrimStartAndEndInline();
	}
	Result.WaitPatterns.RemoveAll(
		[](const FString& Pattern)
		{
			return Pattern.IsEmpty();
		});

	float MinScopeUs = 0.0f;
	float HitchMs = 0.0f;
	FParse::Value(CommandLine, TEXT("RedoxMinScopeUs="), MinScopeUs);
	FParse::Value(CommandLine, TEXT("RedoxHitchMs="), HitchMs);
	FParse::Value(CommandLine, TEXT("RedoxTopTimers="), Result.TopTimers);
	FParse::Value(CommandLine, TEXT("RedoxMaxHitches="), Result.MaxHitches);
	Result.MinScopeSeconds = FMath::Max(0.0, static_cast<double>(MinScopeUs) * 1.0e-6);
	Result.HitchMilliseconds = FMath::Max(0.0, static_cast<double>(HitchMs));
	Result.TopTimers = FMath::Clamp(Result.TopTimers, 1, 200);
	Result.MaxHitches = FMath::Clamp(Result.MaxHitches, 0, 100);
	return Result;
}

FString FRedoxExportOptions::DescribeExports() const
{
	TArray<FString> Names;
	for (const REDOX_INTERNAL::FExportFlag& Flag : REDOX_INTERNAL::ExportFlags)
	{
		if (this->*Flag.Member)
		{
			Names.Add(Flag.Name);
		}
	}
	return FString::Join(Names, TEXT(","));
}

bool FRedoxExportOptions::IsExcluded(const TCHAR* TimerName) const
{
	if (bNoiseScopes || !TimerName || !*TimerName)
	{
		return false;
	}
	const FString Name(TimerName);
	return ExcludePatterns.ContainsByPredicate(
		[&Name](const FString& Pattern)
		{
			return Name.MatchesWildcard(Pattern);
		});
}

bool FRedoxExportOptions::IsWait(const FString& Name) const
{
	if (Name.Contains(TEXT("Wait")) || Name.Contains(TEXT("Sleep")))
	{
		return true;
	}
	return WaitPatterns.ContainsByPredicate(
		[&Name](const FString& Pattern)
		{
			return Name.MatchesWildcard(Pattern);
		});
}

FRedoxSessionExporter::~FRedoxSessionExporter()
{
	Shutdown();
}

bool FRedoxSessionExporter::Start(const FString& Executable, const FString& OutputDirectory, const FString& InStatusFile)
{
	StatusFile = InStatusFile;
	Options = FRedoxExportOptions::FromCommandLine(FCommandLine::Get());
	FParse::Value(FCommandLine::Get(), TEXT("RedoxOwnerPid="), OwnerProcessId);
	SessionId = FGuid::NewGuid().ToString(EGuidFormats::Digits);
	const FString Directory = FPaths::ConvertRelativePathToFull(OutputDirectory);
	Archive =
		FPaths::Combine(Directory, FString::Printf(TEXT("REDox-%s-%s.ndjson.gz"), *FDateTime::Now().ToString(TEXT("%Y%m%d-%H%M%S")), *SessionId));
	if (!IFileManager::Get().FileExists(*Executable) || Directory.Contains(TEXT("\"")) || !IFileManager::Get().MakeDirectory(*Directory, true))
	{
		WriteStatus(TEXT("Error"), TEXT("Invalid REDox executable or output directory."));
		return false;
	}
	if (!FPlatformProcess::CreatePipe(OutputRead, ChildOutputWrite) || !FPlatformProcess::CreatePipe(ChildInputRead, InputWrite, true))
	{
		WriteStatus(TEXT("Error"), TEXT("Could not create REDox pipes."));
		CloseChild();
		return false;
	}

	const FString Arguments = FString::Printf(TEXT("receive-live --out \"%s\"%s"), *Archive, Options.bSummary ? TEXT(" --summary") : TEXT(""));
	Process = FPlatformProcess::CreateProc(
		*Executable, *Arguments, false, true, true, nullptr, 0, nullptr, ChildOutputWrite, ChildInputRead, ChildOutputWrite);
	FPlatformProcess::ClosePipe(ChildInputRead, ChildOutputWrite);
	ChildInputRead = ChildOutputWrite = nullptr;
	const double Deadline = FPlatformTime::Seconds() + 10.0;
	while (Process.IsValid() && FPlatformProcess::IsProcRunning(Process) && FPlatformTime::Seconds() < Deadline)
	{
		PollChild();
		if (bReady)
		{
			return true;
		}
		FPlatformProcess::Sleep(0.01f);
	}
	WriteStatus(TEXT("Error"), ReceiverError.IsEmpty() ? TEXT("REDox did not acknowledge protocol 3. Rebuild REDox.Unreal.") : ReceiverError);
	CloseChild();
	return false;
}

bool FRedoxSessionExporter::Attach(TSharedPtr<const TraceServices::IAnalysisSession> InSession)
{
	Session = MoveTemp(InSession);
	PendingOutput.Reserve(65536);
	WriteStatus(TEXT("Ready"));
	Thread = FRunnableThread::Create(this, TEXT("REDoxSessionExporter"));
	if (!Thread)
	{
		WriteStatus(TEXT("Error"), TEXT("Could not start REDox export worker."));
		CloseChild();
		return false;
	}
	return true;
}

TSharedRef<FJsonObject> FRedoxSessionExporter::Record(const TCHAR* Kind) const
{
	TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
	Object->SetStringField(TEXT("Kind"), Kind);
	return Object;
}

template <typename FBody>
void FRedoxSessionExporter::Emit(FLines& Lines, const TCHAR* Kind, FBody&& Body)
{
	FUtf8String& Line = Lines.AddDefaulted_GetRef();
	const TSharedRef<FRedoxJsonWriter> Writer = TJsonWriterFactory<UTF8CHAR, TCondensedJsonPrintPolicy<UTF8CHAR>>::Create(&Line);
	Writer->WriteObjectStart();
	Writer->WriteValue(TEXT("Kind"), Kind);
	Writer->WriteValue(TEXT("SourceRecord"), static_cast<int64>(++Sequence));
	Body(*Writer);
	Writer->WriteObjectEnd();
	Writer->Close();
}

void FRedoxSessionExporter::EmitObject(FLines& Lines, const TSharedRef<FJsonObject>& Object)
{
	Object->SetNumberField(TEXT("SourceRecord"), static_cast<double>(++Sequence));
	FUtf8String& Line = Lines.AddDefaulted_GetRef();
	const TSharedRef<FRedoxJsonWriter> Writer = TJsonWriterFactory<UTF8CHAR, TCondensedJsonPrintPolicy<UTF8CHAR>>::Create(&Line);
	FJsonSerializer::Serialize(Object, Writer);
}

void FRedoxSessionExporter::EmitScopes(
	FLines& Lines, const TCHAR* Kind, const FScopeColumns& Columns, int64 BaseTick, TFunctionRef<void(FRedoxJsonWriter&)> Header)
{
	Emit(Lines, Kind,
		[&](FRedoxJsonWriter& Writer)
		{
			Header(Writer);
			auto WriteIntegers = [&Writer](const TCHAR* Name, const auto& Values)
			{
				Writer.WriteArrayStart(Name);
				for (const auto Value : Values)
				{
					Writer.WriteValue(static_cast<int64>(Value));
				}
				Writer.WriteArrayEnd();
			};
			Writer.WriteValue(TEXT("BaseTick"), BaseTick);
			WriteIntegers(TEXT("Defs"), Columns.Defs);
			Writer.WriteArrayStart(TEXT("Starts"));
			for (const int64 Start : Columns.Starts)
			{
				Writer.WriteValue(Start - BaseTick);
			}
			Writer.WriteArrayEnd();
			WriteIntegers(TEXT("Durations"), Columns.Durations);
			WriteIntegers(TEXT("Depths"), Columns.Depths);
			if (!Columns.Exclusive.IsEmpty())
			{
				WriteIntegers(TEXT("Exclusive"), Columns.Exclusive);
			}
			if (!Columns.IncompleteIndices.IsEmpty())
			{
				WriteIntegers(TEXT("IncompleteIndices"), Columns.IncompleteIndices);
			}
			if (!Columns.TaskIndices.IsEmpty())
			{
				WriteIntegers(TEXT("TaskIndices"), Columns.TaskIndices);
				Writer.WriteValue(TEXT("TaskIds"), Columns.TaskIds);
			}
			if (!Columns.WaitIndices.IsEmpty())
			{
				WriteIntegers(TEXT("WaitIndices"), Columns.WaitIndices);
				Writer.WriteArrayStart(TEXT("WaitedTasks"));
				for (const TArray<FString>& Ids : Columns.WaitedTasks)
				{
					Writer.WriteArrayStart();
					for (const FString& Id : Ids)
					{
						Writer.WriteValue(Id);
					}
					Writer.WriteArrayEnd();
				}
				Writer.WriteArrayEnd();
			}
		});
}

int32 FRedoxSessionExporter::ResolveDef(
	const TraceServices::ITimingProfilerProvider& Timing, const TraceServices::ITimingProfilerTimerReader& Reader, uint32 TimerIndex, FLines& Lines)
{
	const bool bMetadata = static_cast<int32>(TimerIndex) < 0;
	if (bMetadata)
	{
		if (const int32* Found = MetadataDefs.Find(TimerIndex))
		{
			return *Found;
		}
	}
	else if (TimerIndex < static_cast<uint32>(TimerDefs.Num()) && TimerDefs[TimerIndex] != -2)
	{
		return TimerDefs[TimerIndex];
	}

	const TraceServices::FTimingProfilerTimer* Timer = Reader.GetTimer(TimerIndex);
	if (!Timer)
	{
		return INDEX_NONE;
	}
	const bool bNamed = Timer->Name && *Timer->Name;
	int32 Def = INDEX_NONE;
	if (!Options.IsExcluded(Timer->Name))
	{
		const FString Name = Timer->Name ? Timer->Name : TEXT("");
		FString EventName;
		if (bMetadata && !Reader.GetMetadata(TimerIndex).IsEmpty())
		{
			EventName = FormatEventName(Timing, Reader, TimerIndex, EventNameVariants.FindRef(Timer->Id) >= 32);
		}
		const TCHAR* File = Timer->File ? Timer->File : TEXT("");
		const int32 Line = static_cast<int32>(Timer->Line);
		const FString Key = FString::Printf(TEXT("%u|%s|%s|%s|%d"), Timer->Id, *Name, *EventName, File, Line);
		if (const int32* Existing = DefKeys.Find(Key))
		{
			Def = *Existing;
		}
		else
		{
			Def = DefKeys.Num();
			DefKeys.Add(Key, Def);
			if (!EventName.IsEmpty())
			{
				++EventNameVariants.FindOrAdd(Timer->Id);
			}
			Emit(Lines, TEXT("TimerDef"),
				[&](FRedoxJsonWriter& Writer)
				{
					Writer.WriteValue(TEXT("DefId"), Def);
					Writer.WriteValue(TEXT("TimerId"), LexToString(Timer->Id));
					Writer.WriteValue(TEXT("Name"), Name);
					if (!EventName.IsEmpty() && EventName != Name)
					{
						Writer.WriteValue(TEXT("EventName"), EventName);
					}
					if (*File)
					{
						Writer.WriteValue(TEXT("CodeFile"), File);
						Writer.WriteValue(TEXT("CodeLine"), Line);
					}
				});
		}
	}

	if (bNamed)
	{
		if (bMetadata)
		{
			if (MetadataDefs.Num() >= 65536)
			{
				MetadataDefs.Reset();
			}
			MetadataDefs.Add(TimerIndex, Def);
		}
		else
		{
			if (TimerDefs.Num() <= static_cast<int32>(TimerIndex))
			{
				const int32 Previous = TimerDefs.Num();
				TimerDefs.SetNumUninitialized(static_cast<int32>(TimerIndex) + 1);
				for (int32 Index = Previous; Index < TimerDefs.Num(); ++Index)
				{
					TimerDefs[Index] = -2;
				}
			}
			TimerDefs[TimerIndex] = Def;
		}
	}
	return Def;
}

bool FRedoxSessionExporter::SendLines(FLines& Lines, bool bInterruptible)
{
	bool bOk = true;
	int32 Sent = 0;
	for (const FUtf8String& Line : Lines)
	{
		if ((++Sent % 64) == 0)
		{
			PollChild();
		}
		if (bInterruptible && bStopRequested.load())
		{
			break;
		}
		PendingOutput.Append(Line);
		PendingOutput.AppendChar(static_cast<UTF8CHAR>('\n'));
		++SentSequence;
		if (PendingOutput.Len() >= 65536 && !Flush())
		{
			bOk = false;
			break;
		}
	}
	Lines.Reset();
	Sequence = SentSequence;
	return bOk && Flush();
}

bool FRedoxSessionExporter::Flush()
{
	if (PendingOutput.IsEmpty())
	{
		return true;
	}
	PollChild();
	int32 Offset = 0;
	while (Offset < PendingOutput.Len())
	{
		int32 Written = 0;
		WriteStarted.store(FPlatformTime::Seconds());
		const bool bWritten =
			FPlatformProcess::WritePipe(InputWrite, reinterpret_cast<const uint8*>(*PendingOutput) + Offset, PendingOutput.Len() - Offset, &Written);
		WriteStarted.store(0.0);
		if (!bWritten || Written <= 0)
		{
			return false;
		}
		Offset += Written;
		SentBytes += Written;
	}
	PendingOutput.Reset();
	return true;
}

bool FRedoxSessionExporter::Collect(FLines& Lines, bool bFinal)
{
	using namespace REDOX_INTERNAL;
	TraceServices::FAnalysisSessionReadScope ReadScope(*Session);
	bool bMore = false;
	const TraceServices::IThreadProvider& Threads = TraceServices::ReadThreadProvider(*Session);
	const TraceServices::ITasksProvider* TaskProvider = Options.bTasks ? TraceServices::ReadTasksProvider(*Session) : nullptr;

	if (Options.bFrames)
	{
		const TraceServices::IFrameProvider& Frames = TraceServices::ReadFrameProvider(*Session);
		for (ETraceFrameType Type : {ETraceFrameType::TraceFrameType_Game, ETraceFrameType::TraceFrameType_Rendering})
		{
			uint64& NextFrame = Type == ETraceFrameType::TraceFrameType_Game ? NextGameFrame : NextRenderingFrame;
			const uint64 End = FMath::Min(Frames.GetFrameCount(Type), NextFrame + ProviderLimit);
			Frames.EnumerateFrames(Type, NextFrame, End,
				[&](const TraceServices::FFrame& Frame)
				{
					const bool bIncomplete = !FMath::IsFinite(Frame.EndTime) || Frame.EndTime == DBL_MAX;
					if (bIncomplete && !bFinal)
					{
						return;
					}
					Emit(Lines, TEXT("Frame"),
						[&](FRedoxJsonWriter& Writer)
						{
							Writer.WriteValue(TEXT("FrameIndex"), static_cast<int64>(Frame.Index));
							Writer.WriteValue(TEXT("FrameType"), Type == ETraceFrameType::TraceFrameType_Game ? TEXT("Game") : TEXT("Rendering"));
							Writer.WriteValue(TEXT("StartTimeSeconds"), Frame.StartTime);
							Writer.WriteValue(
								TEXT("EndTimeSeconds"), bIncomplete ? FMath::Max(Frame.StartTime, Session->GetDurationSeconds()) : Frame.EndTime);
							if (bIncomplete)
							{
								Writer.WriteValue(TEXT("Incomplete"), true);
							}
						});
					NextFrame = Frame.Index + 1;
				});
			bMore |= NextFrame == End && End < Frames.GetFrameCount(Type);
		}
	}

	if (Options.bLogs)
	{
		const TraceServices::ILogProvider& Logs = TraceServices::ReadLogProvider(*Session);
		const uint64 LogEnd = FMath::Min(Logs.GetMessageCount(), NextLog + ProviderLimit);
		Logs.EnumerateMessagesByIndex(NextLog, LogEnd,
			[&](const TraceServices::FLogMessageInfo& Log)
			{
				Emit(Lines, TEXT("TraceLog"),
					[&](FRedoxJsonWriter& Writer)
					{
						Writer.WriteValue(TEXT("StartTimeSeconds"), Log.Time);
						Writer.WriteValue(TEXT("Category"), Log.Category && Log.Category->Name ? Log.Category->Name : TEXT(""));
						const ELogVerbosity::Type Verbosity = static_cast<ELogVerbosity::Type>(Log.Verbosity & ELogVerbosity::VerbosityMask);
						Writer.WriteValue(TEXT("Severity"), ToString(Verbosity));
						Writer.WriteValue(TEXT("Message"), Log.Message ? Log.Message : TEXT(""));
						if (Log.File && *Log.File)
						{
							Writer.WriteValue(TEXT("CodeFile"), Log.File);
							Writer.WriteValue(TEXT("CodeLine"), Log.Line);
						}
					});
			});
		NextLog = LogEnd;
		bMore |= NextLog < Logs.GetMessageCount();
	}

	if (Options.bBookmarks)
	{
		const TraceServices::IBookmarkProvider& Bookmarks = TraceServices::ReadBookmarkProvider(*Session);
		if (NextBookmark < Bookmarks.GetBookmarkCount())
		{
			uint64 Index = 0;
			uint64 Added = 0;
			const uint64 PreviousBookmark = NextBookmark;
			Bookmarks.EnumerateBookmarks(0.0, DBL_MAX,
				[&](const TraceServices::FBookmark& Bookmark)
				{
					if (Index++ < PreviousBookmark || Added >= ProviderLimit)
					{
						return;
					}
					Emit(Lines, TEXT("Bookmark"),
						[&](FRedoxJsonWriter& Writer)
						{
							Writer.WriteValue(TEXT("StartTimeSeconds"), Bookmark.Time);
							Writer.WriteValue(TEXT("Message"), Bookmark.Text ? Bookmark.Text : TEXT(""));
						});
					++NextBookmark;
					++Added;
				});
			bMore |= NextBookmark < Bookmarks.GetBookmarkCount();
		}
	}

	if (Options.bCounters)
	{
		const double CounterScanTime = FPlatformTime::Seconds();
		TraceServices::ReadCounterProvider(*Session).EnumerateCounters(
			[&](uint32 Id, const TraceServices::ICounter& Counter)
			{
				FCounterBuffer& Buffer = CounterBuffers.FindOrAdd(Id);
				const bool bFloat = Counter.IsFloatingPoint();
				if (bFinal ? !Buffer.bFinalSnapshot : Buffer.Samples.IsEmpty() && CounterScanTime - Buffer.LastScan >= 1.0)
				{
					FCursor& Cursor = Buffer.Cursor;
					const double PreviousTime = Cursor.Time;
					const uint64 PreviousCount = Cursor.CountAtTime;
					uint64 EqualCount = 0;
					auto Append = [&](double Time, double FloatValue, int64 IntegerValue)
					{
						if (Time < PreviousTime || (Time == PreviousTime && ++EqualCount <= PreviousCount))
						{
							return;
						}
						Cursor.CountAtTime = Time == Cursor.Time ? Cursor.CountAtTime + 1 : 1;
						Cursor.Time = Time;
						if (Buffer.bHasLastValue && (bFloat ? FloatValue == Buffer.LastFloatValue : IntegerValue == Buffer.LastIntegerValue))
						{
							return;
						}
						Buffer.bHasLastValue = true;
						Buffer.LastFloatValue = FloatValue;
						Buffer.LastIntegerValue = IntegerValue;
						Buffer.Samples.Add({Time, FloatValue, IntegerValue});
					};
					if (bFloat)
					{
						Counter.EnumerateFloatValues(FMath::Max(0.0, PreviousTime), DBL_MAX, false,
							[&](double Time, double Value)
							{
								Append(Time, Value, 0);
							});
					}
					else
					{
						Counter.EnumerateValues(FMath::Max(0.0, PreviousTime), DBL_MAX, false,
							[&](double Time, int64 Value)
							{
								Append(Time, 0.0, Value);
							});
					}
					Buffer.LastScan = CounterScanTime;
					Buffer.bFinalSnapshot = bFinal;
				}

				if (Buffer.NextSample == Buffer.Samples.Num())
				{
					return;
				}
				const int32 Count = FMath::Min(Buffer.Samples.Num() - Buffer.NextSample, static_cast<int32>(ProviderLimit));
				const TArrayView<const FCounterSample> Samples(Buffer.Samples.GetData() + Buffer.NextSample, Count);
				Emit(Lines, TEXT("CounterBatch"),
					[&](FRedoxJsonWriter& Writer)
					{
						Writer.WriteValue(TEXT("CounterId"), LexToString(Id));
						Writer.WriteValue(TEXT("Name"), Counter.GetName() ? Counter.GetName() : TEXT(""));
						Writer.WriteValue(TEXT("Category"), Counter.GetGroup() ? Counter.GetGroup() : TEXT(""));
						Writer.WriteValue(TEXT("Description"), Counter.GetDescription() ? Counter.GetDescription() : TEXT(""));
						Writer.WriteValue(TEXT("DisplayHint"), static_cast<uint32>(Counter.GetDisplayHint()));
						Writer.WriteValue(TEXT("IsResetEveryFrame"), Counter.IsResetEveryFrame());
						Writer.WriteArrayStart(TEXT("SampleTicks"));
						for (const FCounterSample& Sample : Samples)
						{
							Writer.WriteValue(ToTicks(Sample.Time));
						}
						Writer.WriteArrayEnd();
						Writer.WriteArrayStart(bFloat ? TEXT("SampleValues") : TEXT("SampleIntegers"));
						for (const FCounterSample& Sample : Samples)
						{
							if (!bFloat)
							{
								Writer.WriteValue(LexToString(Sample.IntegerValue));
							}
							else if (FMath::IsFinite(Sample.FloatValue))
							{
								Writer.WriteValue(Sample.FloatValue);
							}
							else
							{
								Writer.WriteNull();
							}
						}
						Writer.WriteArrayEnd();
					});
				Buffer.NextSample += Count;
				if (Buffer.NextSample == Buffer.Samples.Num())
				{
					Buffer.Samples.Empty();
					Buffer.NextSample = 0;
				}
				else
				{
					bMore = true;
				}
			});
	}

	if (const TraceServices::ITasksProvider* Tasks = TaskProvider)
	{
		const double Now = FPlatformTime::Seconds();
		if (bFinal ? !bFinalTasksDiscovered : Now - LastTaskDiscovery >= 1.0)
		{
			Tasks->EnumerateTasks(0.0, DBL_MAX, TraceServices::ETaskEnumerationOption::Alive,
				[&](const TraceServices::FTaskInfo& Task)
				{
					if (!KnownTasks.Contains(Task.Id))
					{
						KnownTasks.Add(Task.Id);
						PendingTasks.Add(Task.Id);
					}
					return TraceServices::ETaskEnumerationResult::Continue;
				});
			LastTaskDiscovery = Now;
			bFinalTasksDiscovered = bFinal;
		}
		const int32 Attempts = FMath::Min(PendingTasks.Num(), static_cast<int32>(ProviderLimit));
		for (int32 Attempt = 0; Attempt < Attempts && !PendingTasks.IsEmpty(); ++Attempt)
		{
			NextPendingTask %= PendingTasks.Num();
			const TraceServices::FTaskInfo* Info = Tasks->TryGetTask(PendingTasks[NextPendingTask]);
			if (!Info)
			{
				PendingTasks.RemoveAtSwap(NextPendingTask, 1, EAllowShrinking::No);
				continue;
			}
			if (!bFinal && Info->DestroyedTimestamp == TraceServices::FTaskInfo::InvalidTimestamp)
			{
				++NextPendingTask;
				continue;
			}
			const TraceServices::FTaskInfo& Task = *Info;
			const double Start = Task.CreatedTimestamp >= 0.0 ? Task.CreatedTimestamp : Task.StartedTimestamp;
			if (Start < 0.0)
			{
				PendingTasks.RemoveAtSwap(NextPendingTask, 1, EAllowShrinking::No);
				continue;
			}
			TSharedRef<FJsonObject> Object = Record(TEXT("Task"));
			Object->SetStringField(TEXT("TaskId"), LexToString(Task.Id));
			Object->SetStringField(TEXT("Name"), Task.DebugName ? Task.DebugName : TEXT(""));
			Object->SetStringField(TEXT("ThreadId"), LexToString(Task.StartedThreadId));
			const TCHAR* TaskThreadName = Threads.GetThreadName(Task.StartedThreadId);
			Object->SetStringField(TEXT("ThreadName"), TaskThreadName ? TaskThreadName : TEXT(""));
			Object->SetNumberField(TEXT("StartTimeSeconds"), Start);
			const double Destroyed = Task.DestroyedTimestamp >= 0.0 ? Task.DestroyedTimestamp : Session->GetDurationSeconds();
			Object->SetNumberField(TEXT("EndTimeSeconds"), FMath::Max(Start, Destroyed));
			Object->SetBoolField(TEXT("Incomplete"), Task.FinishedTimestamp < 0.0 || (Task.bTracked && Task.CompletedTimestamp < 0.0));
			TSharedRef<FJsonObject> Attributes = MakeShared<FJsonObject>();
			auto AddTime = [&](const TCHAR* Key, double Time)
			{
				if (Time >= 0.0 && FMath::IsFinite(Time))
				{
					Attributes->SetStringField(Key, FString::Printf(TEXT("%.17g"), Time));
				}
			};
			AddTime(TEXT("CreatedSeconds"), Task.CreatedTimestamp);
			AddTime(TEXT("LaunchedSeconds"), Task.LaunchedTimestamp);
			AddTime(TEXT("ScheduledSeconds"), Task.ScheduledTimestamp);
			AddTime(TEXT("StartedSeconds"), Task.StartedTimestamp);
			AddTime(TEXT("FinishedSeconds"), Task.FinishedTimestamp);
			AddTime(TEXT("CompletedSeconds"), Task.CompletedTimestamp);
			AddTime(TEXT("DestroyedSeconds"), Task.DestroyedTimestamp);
			if (Task.ScheduledTimestamp >= 0.0 && Task.StartedTimestamp >= Task.ScheduledTimestamp)
			{
				AddTime(TEXT("QueueSeconds"), Task.StartedTimestamp - Task.ScheduledTimestamp);
			}
			if (Task.LaunchedTimestamp >= 0.0 && Task.ScheduledTimestamp >= Task.LaunchedTimestamp)
			{
				AddTime(TEXT("PrerequisiteWaitSeconds"), Task.ScheduledTimestamp - Task.LaunchedTimestamp);
			}
			Attributes->SetStringField(TEXT("CreatedThreadId"), LexToString(Task.CreatedThreadId));
			Attributes->SetStringField(TEXT("LaunchedThreadId"), LexToString(Task.LaunchedThreadId));
			Attributes->SetStringField(TEXT("ScheduledThreadId"), LexToString(Task.ScheduledThreadId));
			Attributes->SetStringField(TEXT("ThreadToExecuteOn"), LexToString(Task.ThreadToExecuteOn));
			Attributes->SetStringField(TEXT("Tracked"), Task.bTracked ? TEXT("true") : TEXT("false"));
			Attributes->SetStringField(TEXT("TaskSize"), LexToString(Task.TaskSize));
			Object->SetObjectField(TEXT("Attributes"), Attributes);
			TSharedRef<FJsonObject> Links = MakeShared<FJsonObject>();
			auto AddRelations = [&](const TCHAR* Key, const TArray<TraceServices::FTaskInfo::FRelationInfo>& Relations)
			{
				TArray<TSharedPtr<FJsonValue>> Ids;
				for (const auto& Relation : Relations)
				{
					Ids.Add(MakeShared<FJsonValueString>(LexToString(Relation.RelativeId)));
				}
				Links->SetArrayField(Key, Ids);
			};
			AddRelations(TEXT("Prerequisites"), Task.Prerequisites);
			AddRelations(TEXT("Subsequents"), Task.Subsequents);
			AddRelations(TEXT("ParentTasks"), Task.ParentTasks);
			AddRelations(TEXT("NestedTasks"), Task.NestedTasks);
			Object->SetObjectField(TEXT("Links"), Links);
			EmitObject(Lines, Object);
			PendingTasks.RemoveAtSwap(NextPendingTask, 1, EAllowShrinking::No);
		}
		bMore |= bFinal && !PendingTasks.IsEmpty();
	}

	if (Options.bRdgGraphs || Options.bRdgDetail)
	{
		if (const IRedoxRenderGraphProvider* Graphs = Session->ReadProvider<IRedoxRenderGraphProvider>(FName(TEXT("RedoxRenderGraph"))))
		{
			TArray<TSharedRef<FJsonObject>> GraphRecords;
			bMore |= Graphs->CollectRedox(NextGraph, NextGraphItem, static_cast<uint32>(ProviderLimit), Options.bRdgDetail, GraphRecords);
			for (const TSharedRef<FJsonObject>& Object : GraphRecords)
			{
				EmitObject(Lines, Object);
			}
		}
	}

	const TraceServices::ITimingProfilerProvider* Timing = TraceServices::ReadTimingProfilerProvider(*Session);
	if (Timing && (Options.bCpuScopes || Options.bGpuScopes || Options.bGpuFences))
	{
		const TraceServices::ITimingProfilerTimerReader& Reader = Timing->GetTimerReader();
		auto CollectTimeline = [&](uint32 TimelineIndex, const FString& TrackId, const FString& TrackName, bool bGpu, FCursor& Cursor)
		{
			FScopeColumns Columns;
			int64 BaseTick = MAX_int64;
			Timing->ReadTimeline(TimelineIndex,
				[&](const TraceServices::ITimingProfilerProvider::Timeline& Timeline)
				{
					const double PreviousTime = Cursor.Time;
					const uint64 PreviousCount = Cursor.CountAtTime;
					const double Frontier = FMath::Min(Timeline.GetEndTime(), Session->GetDurationSeconds());
					uint64 EqualCount = 0;
					uint64 Visited = 0;
					struct FScope
					{
						double Start;
						double Children = 0.0;
					};
					TArray<FScope, TInlineAllocator<64>> Stack;
					Timeline.EnumerateEvents(FMath::Max(0.0, PreviousTime), Frontier,
						[&](bool bStart, double Time, const TraceServices::FTimingProfilerEvent& Event)
						{
							if (bStart)
							{
								Stack.Add({Time});
								return TraceServices::EEventEnumerate::Continue;
							}
							if (Stack.IsEmpty())
							{
								return TraceServices::EEventEnumerate::Continue;
							}
							const FScope Scope = Stack.Pop(EAllowShrinking::No);
							const bool bIncomplete = !FMath::IsFinite(Time) || Time >= Frontier;
							if (bIncomplete)
							{
								Time = Frontier;
							}
							if (!Stack.IsEmpty())
							{
								Stack.Last().Children += Time - Scope.Start;
							}
							if (Time < PreviousTime || (Time == PreviousTime && ++EqualCount <= PreviousCount) || (!bFinal && Time >= Frontier))
							{
								return TraceServices::EEventEnumerate::Continue;
							}
							Cursor.CountAtTime = Time == Cursor.Time ? Cursor.CountAtTime + 1 : 1;
							Cursor.Time = Time;
							const int32 Def = ResolveDef(*Timing, Reader, Event.TimerIndex, Lines);
							if (Def == INDEX_NONE)
							{
								++Cursor.ExcludedRecords;
							}
							else if (!bGpu && !bIncomplete && Time - Scope.Start < Options.MinScopeSeconds)
							{
								++Cursor.ShortRecords;
							}
							else
							{
								const int32 Index = Columns.Defs.Add(Def);
								const int64 StartTick = ToTicks(Scope.Start);
								BaseTick = FMath::Min(BaseTick, StartTick);
								Columns.Starts.Add(StartTick);
								Columns.Durations.Add(ToTicks(Time) - StartTick);
								Columns.Depths.Add(Stack.Num());
								Columns.Exclusive.Add(
									Scope.Start >= PreviousTime && !bIncomplete ? ToTicks(FMath::Max(0.0, Time - Scope.Start - Scope.Children)) : -1);
								if (bIncomplete)
								{
									Columns.IncompleteIndices.Add(Index);
								}
								if (!bGpu && TaskProvider)
								{
									const uint32 ThreadId = static_cast<uint32>(FCString::Strtoui64(*TrackId, nullptr, 10));
									const double Midpoint = Scope.Start + (Time - Scope.Start) * 0.5;
									if (const TraceServices::FTaskInfo* Task = TaskProvider->TryGetTask(ThreadId, Midpoint);
										Task && Scope.Start >= Task->StartedTimestamp && Time <= Task->FinishedTimestamp)
									{
										Columns.TaskIndices.Add(Index);
										Columns.TaskIds.Add(LexToString(Task->Id));
									}
									const TraceServices::FTimingProfilerTimer* Timer = Reader.GetTimer(Event.TimerIndex);
									if (Timer && Timer->Name)
									{
										if (const TraceServices::FWaitingForTasks* Waiting =
												TaskProvider->TryGetWaiting(Timer->Name, ThreadId, Midpoint))
										{
											TArray<FString>& Ids = Columns.WaitedTasks.AddDefaulted_GetRef();
											for (TaskTrace::FId Id : Waiting->Tasks)
											{
												Ids.Add(LexToString(Id));
											}
											Columns.WaitIndices.Add(Index);
										}
									}
								}
								++Cursor.ExportedRecords;
							}
							if (++Visited >= ScopeLimit)
							{
								bMore = true;
								return TraceServices::EEventEnumerate::Stop;
							}
							return TraceServices::EEventEnumerate::Continue;
						});
				});
			if (!Columns.IsEmpty())
			{
				EmitScopes(Lines, bGpu ? TEXT("GpuScopeBatch") : TEXT("ScopeBatch"), Columns, BaseTick,
					[&](FRedoxJsonWriter& Writer)
					{
						Writer.WriteValue(bGpu ? TEXT("QueueId") : TEXT("ThreadId"), TrackId);
						Writer.WriteValue(TEXT("ThreadName"), TrackName);
					});
			}
		};
		if (Options.bCpuScopes)
		{
			Threads.EnumerateThreads(
				[&](const TraceServices::FThreadInfo& ThreadInfo)
				{
					uint32 Index = 0;
					if (Timing->GetCpuThreadTimelineIndex(ThreadInfo.Id, Index))
					{
						CollectTimeline(Index, LexToString(ThreadInfo.Id), ThreadInfo.Name ? ThreadInfo.Name : TEXT(""), false,
							CpuCursors.FindOrAdd(ThreadInfo.Id));
					}
				});
		}
		bool bHasQueues = false;
		Timing->EnumerateGpuQueues(
			[&](const TraceServices::FGpuQueueInfo& Queue)
			{
				bHasQueues = true;
				uint32 Index = 0;
				if (Options.bGpuScopes && Timing->GetGpuQueueTimelineIndex(Queue.Id, Index))
				{
					CollectTimeline(Index, LexToString(Queue.Id), Queue.GetDisplayName(), true, GpuCursors.FindOrAdd(Index));
				}
				if (Options.bGpuScopes && Queue.WorkTimelineIndex != ~0u)
				{
					CollectTimeline(Queue.WorkTimelineIndex, LexToString(Queue.Id), Queue.GetDisplayName() + TEXT(" Work/Wait"), true,
						GpuCursors.FindOrAdd(Queue.WorkTimelineIndex));
				}
				if (!Options.bGpuFences)
				{
					return;
				}
				FCursor& Cursor = FenceCursors.FindOrAdd(Queue.Id);
				const double PreviousTime = Cursor.Time;
				const uint64 PreviousCount = Cursor.CountAtTime;
				uint64 EqualCount = 0;
				uint64 Added = 0;
				Timing->EnumerateGpuFences(Queue.Id, FMath::Max(0.0, PreviousTime), DBL_MAX,
					[&](const TraceServices::FGpuFenceWrapper& Fence)
					{
						const bool bWait = Fence.FenceType == TraceServices::WaitFence;
						const double Time = bWait ? Fence.Fence.Get<const TraceServices::FGpuWaitFence*>()->Timestamp
												  : Fence.Fence.Get<const TraceServices::FGpuSignalFence*>()->Timestamp;
						if (Time < PreviousTime || (Time == PreviousTime && ++EqualCount <= PreviousCount))
						{
							return TraceServices::EEnumerateResult::Continue;
						}
						if (Added >= ProviderLimit)
						{
							bMore = true;
							return TraceServices::EEnumerateResult::Stop;
						}
						const uint64 Value = bWait ? Fence.Fence.Get<const TraceServices::FGpuWaitFence*>()->Value
												   : Fence.Fence.Get<const TraceServices::FGpuSignalFence*>()->Value;
						Emit(Lines, bWait ? TEXT("GpuWaitFence") : TEXT("GpuSignalFence"),
							[&](FRedoxJsonWriter& Writer)
							{
								Writer.WriteValue(TEXT("StartTimeSeconds"), Time);
								Writer.WriteValue(TEXT("QueueId"), LexToString(Queue.Id));
								Writer.WriteValue(TEXT("ThreadName"), Queue.GetDisplayName());
								Writer.WriteValue(TEXT("IntegerValue"), LexToString(Value));
								if (bWait)
								{
									Writer.WriteValue(TEXT("RelatedQueueId"),
										LexToString(Fence.Fence.Get<const TraceServices::FGpuWaitFence*>()->QueueToWaitForId));
								}
							});
						Cursor.CountAtTime = Time == Cursor.Time ? Cursor.CountAtTime + 1 : 1;
						Cursor.Time = Time;
						if (++Added >= ProviderLimit)
						{
							bMore = true;
							return TraceServices::EEnumerateResult::Stop;
						}
						return TraceServices::EEnumerateResult::Continue;
					});
			});
		if (!bHasQueues && Options.bGpuScopes)
		{
			uint32 Index = 0;
			if (Timing->GetGpuTimelineIndex(Index))
			{
				CollectTimeline(Index, TEXT("LegacyGPU1"), TEXT("GPU1"), true, GpuCursors.FindOrAdd(Index));
			}
			if (Timing->GetGpu2TimelineIndex(Index))
			{
				CollectTimeline(Index, TEXT("LegacyGPU2"), TEXT("GPU2"), true, GpuCursors.FindOrAdd(Index));
			}
		}
	}

	return bMore;
}

FString FRedoxSessionExporter::FormatEventName(const TraceServices::ITimingProfilerProvider& Timing,
	const TraceServices::ITimingProfilerTimerReader& Reader, uint32 TimerIndex, bool bNormalize) const
{
	const TraceServices::FTimingProfilerTimer* Timer = Reader.GetTimer(TimerIndex);
	if (!Timer || !Timer->Name)
	{
		return FString();
	}
	FString Name = Timer->Name;
	if (static_cast<int32>(TimerIndex) < 0)
	{
		const TArrayView<const uint8> Metadata = Reader.GetMetadata(TimerIndex);
		if (!Metadata.IsEmpty())
		{
			const TraceServices::FMetadataSpec* Spec = Timer->HasValidMetadataSpecId() ? Timing.GetMetadataSpec(Timer->MetadataSpecId) : nullptr;
			UE::Insights::TimingProfiler::AppendTimingEventMetadataName(Name, Spec && Spec->Format ? FString(Spec->Format) : FString(), Metadata);
		}
	}
	return bNormalize ? REDOX_INTERNAL::NormalizeDigits(Name) : Name;
}

void FRedoxSessionExporter::CollectSummary(FLines& Lines)
{
	using namespace REDOX_INTERNAL;
	TraceServices::FAnalysisSessionReadScope ReadScope(*Session);
	const TraceServices::IFrameProvider& Frames = TraceServices::ReadFrameProvider(*Session);
	const TraceServices::IThreadProvider& Threads = TraceServices::ReadThreadProvider(*Session);
	const TraceServices::ITimingProfilerProvider* Timing = TraceServices::ReadTimingProfilerProvider(*Session);

	double LastHeartbeat = FPlatformTime::Seconds();
	auto Heartbeat = [this, &LastHeartbeat]()
	{
		if (FPlatformTime::Seconds() - LastHeartbeat >= 1.0)
		{
			WriteStatus(TEXT("Draining"));
			LastHeartbeat = FPlatformTime::Seconds();
		}
	};

	struct FFrameSample
	{
		uint64 Index;
		uint64 LastIndex;
		double Start;
		double End;
		double Duration() const
		{
			return End - Start;
		}
		int64 Count() const
		{
			return static_cast<int64>(LastIndex - Index + 1);
		}
	};
	auto ReadFrames = [&Frames](ETraceFrameType Type)
	{
		TArray<FFrameSample> Samples;
		Frames.EnumerateFrames(Type, 0, Frames.GetFrameCount(Type),
			[&Samples](const TraceServices::FFrame& Frame)
			{
				if (FMath::IsFinite(Frame.EndTime) && Frame.EndTime != DBL_MAX && Frame.EndTime > Frame.StartTime)
				{
					Samples.Add({Frame.Index, Frame.Index, Frame.StartTime, Frame.EndTime});
				}
			});
		return Samples;
	};
	auto SortedDurations = [](TArrayView<const FFrameSample> Samples)
	{
		TArray<double> Durations;
		Durations.Reserve(Samples.Num());
		for (const FFrameSample& Sample : Samples)
		{
			Durations.Add(Sample.Duration());
		}
		Durations.Sort();
		return Durations;
	};
	auto Percentile = [](const TArray<double>& Sorted, double Fraction)
	{
		return Sorted[FMath::Clamp(static_cast<int32>(FMath::CeilToDouble(Fraction * Sorted.Num())) - 1, 0, Sorted.Num() - 1)];
	};
	auto HitchThreshold = [this](double Median)
	{
		return Options.HitchMilliseconds > 0.0 ? Options.HitchMilliseconds * 1.0e-3 : FMath::Max(Median * 1.5, Median + 0.004);
	};

	const TArray<FFrameSample> GameFrames = ReadFrames(ETraceFrameType::TraceFrameType_Game);
	const int32 NumFrames = GameFrames.Num();
	if (NumFrames == 0)
	{
		return;
	}

	constexpr int32 LocalWindow = 60;
	TArray<double> LocalMedian;
	LocalMedian.SetNumUninitialized(NumFrames);
	{
		TArray<double> Window;
		for (int32 Index = 0; Index < NumFrames; ++Index)
		{
			Window.Reset();
			for (int32 Other = FMath::Max(0, Index - LocalWindow); Other <= FMath::Min(NumFrames - 1, Index + LocalWindow); ++Other)
			{
				Window.Add(GameFrames[Other].Duration());
			}
			Window.Sort();
			LocalMedian[Index] = Window[Window.Num() / 2];
		}
	}
	auto IsOver = [&](int32 Index)
	{
		return GameFrames[Index].Duration() > HitchThreshold(LocalMedian[Index]);
	};
	auto IsBreak = [&](int32 Index)
	{
		return GameFrames[Index].Duration() >= FMath::Max(0.1, 10.0 * LocalMedian[Index]);
	};

	struct FBookmarkEntry
	{
		double Time;
		FString Text;
	};
	TArray<FBookmarkEntry> Bookmarks;
	TraceServices::ReadBookmarkProvider(*Session).EnumerateBookmarks(0.0, DBL_MAX,
		[&Bookmarks](const TraceServices::FBookmark& Bookmark)
		{
			if (Bookmark.Text)
			{
				Bookmarks.Add({Bookmark.Time, Bookmark.Text});
			}
		});
	Bookmarks.StableSort(
		[](const FBookmarkEntry& A, const FBookmarkEntry& B)
		{
			return A.Time < B.Time;
		});
	TArray<double> BoundaryTimes;
	for (const FBookmarkEntry& Bookmark : Bookmarks)
	{
		if (Bookmark.Text.StartsWith(TEXT("CVar ")) || Bookmark.Text.StartsWith(TEXT("LoadMap")) || Bookmark.Text.StartsWith(TEXT("LoadingScreen/")))
		{
			BoundaryTimes.Add(Bookmark.Time);
		}
	}
	BoundaryTimes.Sort();
	auto IsBoundary = [&](int32 Index)
	{
		const FFrameSample& Frame = GameFrames[Index];
		const int32 Candidate = Algo::UpperBound(BoundaryTimes, Frame.Start - BoundarySettleSeconds);
		return Candidate < BoundaryTimes.Num() && BoundaryTimes[Candidate] < Frame.End;
	};

	struct FPhase
	{
		int32 First;
		int32 Last;
		double Start;
		double End;
		double Median;
		double Threshold;
		int32 Frames() const
		{
			return Last - First + 1;
		}
	};
	constexpr int32 SteadyRun = 30;
	TArray<FPhase> Phases;
	for (int32 SegmentFirst = 0; SegmentFirst < NumFrames;)
	{
		int32 SegmentEnd = SegmentFirst;
		while (SegmentEnd < NumFrames && !IsBreak(SegmentEnd) && !IsBoundary(SegmentEnd))
		{
			++SegmentEnd;
		}
		int32 First = INDEX_NONE;
		int32 Last = INDEX_NONE;
		for (int32 Index = SegmentFirst, Run = 0; Index < SegmentEnd; ++Index)
		{
			Run = IsOver(Index) ? 0 : Run + 1;
			if (Run >= SteadyRun)
			{
				First = First == INDEX_NONE ? Index - SteadyRun + 1 : First;
				Last = Index;
			}
		}
		if (First != INDEX_NONE)
		{
			Phases.Add({First, Last});
		}
		SegmentFirst = SegmentEnd + 1;
	}
	if (Phases.IsEmpty())
	{
		Phases.Add({0, NumFrames - 1});
	}
	for (FPhase& Phase : Phases)
	{
		const TArrayView<const FFrameSample> Samples(GameFrames.GetData() + Phase.First, Phase.Frames());
		Phase.Start = Samples[0].Start;
		Phase.End = Samples.Last().End;
		Phase.Median = Percentile(SortedDurations(Samples), 0.5);
		Phase.Threshold = HitchThreshold(Phase.Median);
	}
	struct FPhaseManifest
	{
		FString Map;
		FString CVars;
		FString Changed;
		bool bLoadingScreen = false;
		bool bDetailed = false;
	};
	auto ParseCVar = [](const FString& Text, FString& OutName, FString& OutValue)
	{
		if (!Text.StartsWith(TEXT("CVar ")) || !Text.Mid(5).Split(TEXT(" = "), &OutName, &OutValue))
		{
			return false;
		}
		OutName.TrimStartAndEndInline();
		OutValue.TrimStartAndEndInline();
		return !OutName.IsEmpty();
	};
	auto JoinCVars = [](const TArray<FString>& Names, const TMap<FString, FString>& Values)
	{
		TArray<FString> Pairs;
		for (const FString& Name : Names)
		{
			Pairs.Add(FString::Printf(TEXT("%s=%s"), *Name, *Values.FindChecked(Name)));
		}
		return FString::Join(Pairs, TEXT("; "));
	};
	TArray<FPhaseManifest> Manifests;
	Manifests.SetNum(Phases.Num());
	for (int32 PhaseIndex = 0; PhaseIndex < Phases.Num(); ++PhaseIndex)
	{
		FPhaseManifest& Manifest = Manifests[PhaseIndex];
		const double PhaseStart = Phases[PhaseIndex].Start;
		const double PreviousEnd = PhaseIndex > 0 ? Phases[PhaseIndex - 1].End : PhaseStart;
		TArray<FString> Names;
		TMap<FString, FString> Values;
		TArray<FString> ChangedNames;
		TMap<FString, FString> ChangedValues;
		for (const FBookmarkEntry& Bookmark : Bookmarks)
		{
			if (Bookmark.Time > PhaseStart)
			{
				break;
			}
			FString Name;
			FString Value;
			if (ParseCVar(Bookmark.Text, Name, Value))
			{
				if (!Values.Contains(Name))
				{
					Names.Add(Name);
				}
				Values.Add(Name, Value);
				if (Bookmark.Time > PreviousEnd)
				{
					if (!ChangedValues.Contains(Name))
					{
						ChangedNames.Add(Name);
					}
					ChangedValues.Add(Name, Value);
				}
			}
			else if (Bookmark.Text.StartsWith(TEXT("LoadMap - ")))
			{
				FString Path = Bookmark.Text.Mid(10);
				int32 Slash = INDEX_NONE;
				if (Path.FindLastChar(TEXT('/'), Slash))
				{
					Path.RightChopInline(Slash + 1);
				}
				Manifest.Map = Path.TrimStartAndEnd();
			}
			else if (Bookmark.Text.StartsWith(TEXT("LoadingScreen/Show")))
			{
				Manifest.bLoadingScreen = true;
			}
			else if (Bookmark.Text.StartsWith(TEXT("LoadingScreen/Hide")))
			{
				Manifest.bLoadingScreen = false;
			}
		}
		Manifest.CVars = JoinCVars(Names, Values);
		Manifest.Changed = JoinCVars(ChangedNames, ChangedValues);
	}
	auto PhaseOf = [&Phases, &LocalMedian](int32 Index)
	{
		int32 Best = 0;
		for (int32 Phase = 0; Phase < Phases.Num(); ++Phase)
		{
			if (Index >= Phases[Phase].First && Index <= Phases[Phase].Last)
			{
				return Phase + 1;
			}
			const double Distance = FMath::Abs(FMath::Loge(Phases[Phase].Median / LocalMedian[Index]));
			Best = Distance < FMath::Abs(FMath::Loge(Phases[Best].Median / LocalMedian[Index])) ? Phase : Best;
		}
		return Best + 1;
	};
	constexpr int32 MaxDetailedPhases = 10;
	const bool bAllLoadingScreen = !Manifests.ContainsByPredicate(
		[](const FPhaseManifest& Manifest)
		{
			return !Manifest.bLoadingScreen;
		});
	TArray<int32> DetailedPhases;
	for (int32 Phase = 1; Phase <= Phases.Num(); ++Phase)
	{
		if (bAllLoadingScreen || !Manifests[Phase - 1].bLoadingScreen)
		{
			DetailedPhases.Add(Phase);
		}
	}
	DetailedPhases.Sort(
		[&Phases](int32 A, int32 B)
		{
			return Phases[A - 1].Frames() > Phases[B - 1].Frames();
		});
	DetailedPhases.SetNum(FMath::Min(DetailedPhases.Num(), MaxDetailedPhases));
	DetailedPhases.Sort();
	for (int32 Phase : DetailedPhases)
	{
		Manifests[Phase - 1].bDetailed = true;
	}

	auto EmitFrameStats = [&](ETraceFrameType Type, const TArray<FFrameSample>& All, int32 Phase)
	{
		const bool bGame = Type == ETraceFrameType::TraceFrameType_Game;
		const double Start = Phase > 0 ? Phases[Phase - 1].Start : All[0].Start;
		const double End = Phase > 0 ? Phases[Phase - 1].End : All.Last().End;
		TArray<FFrameSample> Samples;
		double StartupSeconds = 0.0;
		double TransitionSeconds = 0.0;
		int64 StartupFrames = 0;
		int64 ShutdownFrames = 0;
		int64 TransitionFrames = 0;
		for (const FFrameSample& Sample : All)
		{
			if (Sample.Start >= Start && Sample.End <= End)
			{
				Samples.Add(Sample);
			}
			if (Phase > 0)
			{
				continue;
			}
			if (Sample.Start < Phases[0].Start)
			{
				++StartupFrames;
				StartupSeconds += Sample.Duration();
			}
			else if (Sample.End > Phases.Last().End)
			{
				++ShutdownFrames;
			}
			else if (!Phases.ContainsByPredicate(
						 [&Sample](const FPhase& Other)
						 {
							 return Sample.Start >= Other.Start && Sample.End <= Other.End;
						 }))
			{
				++TransitionFrames;
				TransitionSeconds += Sample.Duration();
			}
		}
		if (Samples.IsEmpty())
		{
			return;
		}
		const TArray<double> Sorted = SortedDurations(Samples);
		double Total = 0.0;
		const FFrameSample* Longest = &Samples[0];
		for (const FFrameSample& Sample : Samples)
		{
			Total += Sample.Duration();
			Longest = Sample.Duration() > Longest->Duration() ? &Sample : Longest;
		}
		auto CountOver = [&Sorted](double Seconds)
		{
			return static_cast<int64>(Sorted.Num() - Algo::UpperBound(Sorted, Seconds));
		};
		Emit(Lines, TEXT("FrameStats"),
			[&](FRedoxJsonWriter& Writer)
			{
				Writer.WriteValue(TEXT("FrameType"), bGame ? TEXT("Game") : TEXT("Rendering"));
				Writer.WriteValue(TEXT("FrameIndex"), static_cast<int64>(Longest->Index));
				Writer.WriteValue(TEXT("StartTimeSeconds"), Start);
				Writer.WriteValue(TEXT("EndTimeSeconds"), End);
				Writer.WriteObjectStart(TEXT("Metrics"));
				Writer.WriteValue(TEXT("Frames"), static_cast<int64>(Sorted.Num()));
				Writer.WriteValue(TEXT("MeanUs"), ToMicroseconds(Total / Sorted.Num()));
				Writer.WriteValue(TEXT("P50Us"), ToMicroseconds(Percentile(Sorted, 0.50)));
				Writer.WriteValue(TEXT("P90Us"), ToMicroseconds(Percentile(Sorted, 0.90)));
				Writer.WriteValue(TEXT("P95Us"), ToMicroseconds(Percentile(Sorted, 0.95)));
				Writer.WriteValue(TEXT("P99Us"), ToMicroseconds(Percentile(Sorted, 0.99)));
				Writer.WriteValue(TEXT("MaxUs"), ToMicroseconds(Sorted.Last()));
				Writer.WriteValue(TEXT("Over16_7MsFrames"), CountOver(1.0 / 60.0));
				Writer.WriteValue(TEXT("Over33_3MsFrames"), CountOver(1.0 / 30.0));
				if (Phase > 0)
				{
					Writer.WriteValue(TEXT("Phase"), static_cast<int64>(Phase));
					Writer.WriteValue(TEXT("HitchThresholdUs"), ToMicroseconds(Phases[Phase - 1].Threshold));
					Writer.WriteValue(TEXT("HitchFrames"), CountOver(Phases[Phase - 1].Threshold));
				}
				else
				{
					Writer.WriteValue(TEXT("Phases"), static_cast<int64>(Phases.Num()));
					Writer.WriteValue(TEXT("StartupFrames"), StartupFrames);
					Writer.WriteValue(TEXT("StartupUs"), ToMicroseconds(StartupSeconds));
					Writer.WriteValue(TEXT("TransitionFrames"), TransitionFrames);
					Writer.WriteValue(TEXT("TransitionUs"), ToMicroseconds(TransitionSeconds));
					Writer.WriteValue(TEXT("ShutdownFrames"), ShutdownFrames);
				}
				Writer.WriteObjectEnd();
				if (Phase > 0)
				{
					const FPhaseManifest& Manifest = Manifests[Phase - 1];
					Writer.WriteObjectStart(TEXT("Attributes"));
					if (!Manifest.Map.IsEmpty())
					{
						Writer.WriteValue(TEXT("Map"), Manifest.Map);
					}
					if (Manifest.bLoadingScreen)
					{
						Writer.WriteValue(TEXT("LoadingScreen"), TEXT("1"));
					}
					if (!Manifest.CVars.IsEmpty())
					{
						Writer.WriteValue(TEXT("CVars"), Manifest.CVars);
					}
					if (!Manifest.Changed.IsEmpty())
					{
						Writer.WriteValue(TEXT("Changed"), Manifest.Changed);
					}
					if (Manifest.bDetailed)
					{
						Writer.WriteValue(TEXT("Detailed"), TEXT("1"));
					}
					Writer.WriteObjectEnd();
				}
			});
	};
	for (ETraceFrameType Type : {ETraceFrameType::TraceFrameType_Game, ETraceFrameType::TraceFrameType_Rendering})
	{
		const TArray<FFrameSample> All = Type == ETraceFrameType::TraceFrameType_Game ? GameFrames : ReadFrames(Type);
		if (!All.IsEmpty())
		{
			for (int32 Phase = 0; Phase <= Phases.Num(); ++Phase)
			{
				EmitFrameStats(Type, All, Phase);
			}
		}
	}

	if (!Timing)
	{
		return;
	}
	const TraceServices::ITimingProfilerTimerReader& Reader = Timing->GetTimerReader();
	TMap<uint32, const TCHAR*> ThreadGroups;
	Threads.EnumerateThreads(
		[&ThreadGroups](const TraceServices::FThreadInfo& Info)
		{
			if (const TCHAR* Group = REDOX_INTERNAL::ThreadGroup(Info.Name))
			{
				ThreadGroups.Add(Info.Id, Group);
			}
		});
	auto InGroup = [&ThreadGroups](const TCHAR* Group)
	{
		return TFunction<bool(uint32)>(
			[&ThreadGroups, Group](uint32 ThreadId)
			{
				const TCHAR* const* Found = ThreadGroups.Find(ThreadId);
				return Found && FCString::Strcmp(*Found, Group) == 0;
			});
	};

	struct FGpuQueue
	{
		FString Id;
		FString Name;
		uint32 TimelineIndex = 0;
		FIntervalSum Work;
		FIntervalSum Wait;
	};
	TArray<FGpuQueue> Queues;
	Timing->EnumerateGpuQueues(
		[&](const TraceServices::FGpuQueueInfo& Queue)
		{
			uint32 TimelineIndex = 0;
			if (!Timing->GetGpuQueueTimelineIndex(Queue.Id, TimelineIndex))
			{
				return;
			}
			FGpuQueue& Entry = Queues.AddDefaulted_GetRef();
			Entry.Id = LexToString(Queue.Id);
			Entry.Name = Queue.GetDisplayName();
			Entry.TimelineIndex = TimelineIndex;
			Entry.Work.bEverything = Queue.WorkTimelineIndex == ~0u;
			if (Queue.WorkTimelineIndex == ~0u)
			{
				return;
			}
			Timing->ReadTimeline(Queue.WorkTimelineIndex,
				[&](const TraceServices::ITimingProfilerProvider::Timeline& Timeline)
				{
					Timeline.EnumerateEvents(0.0, Session->GetDurationSeconds(),
						[&](double Start, double End, uint32 Depth, const TraceServices::FTimingProfilerEvent& Event)
						{
							const TraceServices::FTimingProfilerTimer* Timer = Reader.GetTimer(Event.TimerIndex);
							const bool bWait = Timer && Timer->Name && FCString::Strcmp(Timer->Name, TEXT("GpuWait")) == 0;
							(bWait ? Entry.Wait : Entry.Work).Add(Start, End);
							return TraceServices::EEventEnumerate::Continue;
						});
				});
			if (Entry.Work.Starts.IsEmpty())
			{
				Queues.Pop(EAllowShrinking::No);
			}
		});
	if (Queues.IsEmpty())
	{
		uint32 TimelineIndex = 0;
		if (Timing->GetGpuTimelineIndex(TimelineIndex))
		{
			Queues.Add({TEXT("LegacyGPU1"), TEXT("GPU1"), TimelineIndex});
			Queues.Last().Work.bEverything = true;
		}
		if (Timing->GetGpu2TimelineIndex(TimelineIndex))
		{
			Queues.Add({TEXT("LegacyGPU2"), TEXT("GPU2"), TimelineIndex});
			Queues.Last().Work.bEverything = true;
		}
	}

	struct FTimerRow
	{
		FString Name;
		uint32 TimerId = 0;
		uint64 Calls = 0;
		double Incl = 0.0;
		double Excl = 0.0;
		double MaxIncl = 0.0;
		double MaxExcl = 0.0;
		double AvgIncl = 0.0;
		double AvgExcl = 0.0;
	};

	auto AggregateCpu = [&](TFunction<bool(uint32)> ThreadFilter, double Start, double End, bool bPerFrame)
	{
		Heartbeat();
		TraceServices::FCreateAggregationParams Params;
		Params.IntervalStart = Start;
		Params.IntervalEnd = End;
		if (bPerFrame)
		{
			Params.FrameType = ETraceFrameType::TraceFrameType_Game;
		}
		Params.CpuThreadFilter = MoveTemp(ThreadFilter);
		TArray<FTimerRow> Rows;
		TMap<FString, int32> RowIndices;
		TUniquePtr<TraceServices::ITable<TraceServices::FTimingProfilerAggregatedStats>> Table(Timing->CreateAggregation(Params));
		if (!Table)
		{
			return Rows;
		}
		TUniquePtr<TraceServices::ITableReader<TraceServices::FTimingProfilerAggregatedStats>> TableReader(Table->CreateReader());
		for (; TableReader && TableReader->IsValid(); TableReader->NextRow())
		{
			const TraceServices::FTimingProfilerAggregatedStats* Row = TableReader->GetCurrentRow();
			if (!Row || !Row->Timer || !Row->Timer->Name || Row->InstanceCount == 0 || Options.IsExcluded(Row->Timer->Name))
			{
				continue;
			}
			const int32* Found = RowIndices.Find(Row->Timer->Name);
			FTimerRow& Merged = Found ? Rows[*Found] : Rows[RowIndices.Add(Row->Timer->Name, Rows.Add({Row->Timer->Name, Row->Timer->Id}))];
			Merged.Calls += Row->InstanceCount;
			Merged.Incl += Row->TotalInclusiveTime;
			Merged.Excl += Row->TotalExclusiveTime;
			Merged.MaxIncl = FMath::Max(Merged.MaxIncl, Row->MaxInclusiveTime);
			Merged.MaxExcl = FMath::Max(Merged.MaxExcl, Row->MaxExclusiveTime);
			Merged.AvgIncl += Row->AverageInclusiveTime;
			Merged.AvgExcl += Row->AverageExclusiveTime;
		}
		return Rows;
	};

	auto AggregateGpu = [&](const FGpuQueue& Queue, double Start, double End, int32 PerFrames)
	{
		Heartbeat();
		struct FOpenScope
		{
			uint32 Depth;
			int32 Row;
			double Busy;
			double ChildBusy;
		};
		TArray<FTimerRow> Rows;
		TMap<FString, int32> RowIndices;
		TArray<FOpenScope, TInlineAllocator<32>> Stack;
		auto Close = [&Stack, &Rows]()
		{
			const FOpenScope Scope = Stack.Pop(EAllowShrinking::No);
			if (Scope.Row != INDEX_NONE)
			{
				FTimerRow& Row = Rows[Scope.Row];
				const double Excl = FMath::Max(0.0, Scope.Busy - Scope.ChildBusy);
				++Row.Calls;
				Row.Incl += Scope.Busy;
				Row.Excl += Excl;
				Row.MaxIncl = FMath::Max(Row.MaxIncl, Scope.Busy);
				Row.MaxExcl = FMath::Max(Row.MaxExcl, Excl);
			}
			if (!Stack.IsEmpty())
			{
				Stack.Last().ChildBusy += Scope.Busy;
			}
		};
		Timing->ReadTimeline(Queue.TimelineIndex,
			[&](const TraceServices::ITimingProfilerProvider::Timeline& Timeline)
			{
				Timeline.EnumerateEvents(Start, End,
					[&](double EventStart, double EventEnd, uint32 Depth, const TraceServices::FTimingProfilerEvent& Event)
					{
						while (!Stack.IsEmpty() && Stack.Last().Depth >= Depth)
						{
							Close();
						}
						int32 Row = INDEX_NONE;
						const TraceServices::FTimingProfilerTimer* Timer = Reader.GetTimer(Event.TimerIndex);
						if (Timer && Timer->Name && !Options.IsExcluded(Timer->Name))
						{
							const FString Name = FormatEventName(*Timing, Reader, Event.TimerIndex, true);
							const int32* Found = RowIndices.Find(Name);
							Row = Found ? *Found : RowIndices.Add(Name, Rows.Add({Name, Timer->Id}));
						}
						Stack.Add({Depth, Row, Queue.Work.Between(FMath::Max(EventStart, Start), FMath::Min(EventEnd, End)), 0.0});
						return TraceServices::EEventEnumerate::Continue;
					});
			});
		while (!Stack.IsEmpty())
		{
			Close();
		}
		for (FTimerRow& Row : Rows)
		{
			Row.AvgIncl = Row.Incl / FMath::Max(PerFrames, 1);
			Row.AvgExcl = Row.Excl / FMath::Max(PerFrames, 1);
		}
		return Rows;
	};

	auto WriteScope = [](FRedoxJsonWriter& Writer, const FFrameSample* Frame)
	{
		Writer.WriteValue(TEXT("FrameType"), TEXT("Game"));
		if (Frame)
		{
			Writer.WriteValue(TEXT("FrameIndex"), static_cast<int64>(Frame->Index));
		}
	};

	auto EmitRows = [&](TArray<FTimerRow>& Rows, int32 Limit, int32 Phase, const FFrameSample* Frame, int32 PhaseFrames,
						TFunctionRef<void(FRedoxJsonWriter&)> Header)
	{
		TSet<FString> Selected;
		Rows.Sort(
			[](const FTimerRow& A, const FTimerRow& B)
			{
				return A.Incl > B.Incl;
			});
		for (int32 Index = 0; Index < FMath::Min(Rows.Num(), Limit); ++Index)
		{
			Selected.Add(Rows[Index].Name);
		}
		Rows.StableSort(
			[](const FTimerRow& A, const FTimerRow& B)
			{
				return A.Excl > B.Excl;
			});
		for (int32 Index = 0; Index < FMath::Min(Rows.Num(), Limit); ++Index)
		{
			Selected.Add(Rows[Index].Name);
		}
		for (const FTimerRow& Row : Rows)
		{
			if (!Selected.Contains(Row.Name))
			{
				continue;
			}
			Emit(Lines, TEXT("TimerStat"),
				[&](FRedoxJsonWriter& Writer)
				{
					Header(Writer);
					Writer.WriteValue(TEXT("Name"), Row.Name);
					Writer.WriteValue(TEXT("TimerId"), LexToString(Row.TimerId));
					WriteScope(Writer, Frame);
					Writer.WriteObjectStart(TEXT("Metrics"));
					Writer.WriteValue(TEXT("Phase"), static_cast<int64>(Phase));
					Writer.WriteValue(TEXT("Calls"), static_cast<int64>(Row.Calls));
					Writer.WriteValue(TEXT("TotalInclUs"), ToMicroseconds(Row.Incl));
					Writer.WriteValue(TEXT("TotalExclUs"), ToMicroseconds(Row.Excl));
					Writer.WriteValue(TEXT("MaxInclUs"), ToMicroseconds(Row.MaxIncl));
					Writer.WriteValue(TEXT("MaxExclUs"), ToMicroseconds(Row.MaxExcl));
					if (!Frame)
					{
						Writer.WriteValue(TEXT("Frames"), static_cast<int64>(PhaseFrames));
						Writer.WriteValue(TEXT("AvgInclUs"), ToMicroseconds(Row.AvgIncl));
						Writer.WriteValue(TEXT("AvgExclUs"), ToMicroseconds(Row.AvgExcl));
					}
					Writer.WriteObjectEnd();
				});
		}
	};
	auto GroupHeader = [](const TCHAR* Group)
	{
		return [Group](FRedoxJsonWriter& Writer)
		{
			Writer.WriteValue(TEXT("Category"), Group);
		};
	};
	auto QueueHeader = [](const FGpuQueue& Queue)
	{
		return [&Queue](FRedoxJsonWriter& Writer)
		{
			Writer.WriteValue(TEXT("Category"), Queue.Name);
			Writer.WriteValue(TEXT("QueueId"), Queue.Id);
		};
	};

	struct FAsyncStats
	{
		int64 GpuFrames = 0;
		double GraphicsFrame = 0.0;
		double Idle = 0.0;
		double HeadIdle = 0.0;
		double TailIdle = 0.0;
		int64 CrossingFrames = 0;
		double Cross = 0.0;
	};
	auto EmitQueueStat = [&](const FGpuQueue& Queue, int32 Phase, const FFrameSample* Frame, const FAsyncStats* Async = nullptr)
	{
		Emit(Lines, TEXT("GpuQueueStat"),
			[&](FRedoxJsonWriter& Writer)
			{
				QueueHeader(Queue)(Writer);
				WriteScope(Writer, Frame);
				Writer.WriteObjectStart(TEXT("Metrics"));
				Writer.WriteValue(TEXT("Phase"), static_cast<int64>(Phase));
				Writer.WriteValue(TEXT("HasWorkTimeline"), Queue.Work.bEverything ? 0 : 1);
				if (Frame)
				{
					Writer.WriteValue(TEXT("BusyUs"), ToMicroseconds(Queue.Work.Between(Frame->Start, Frame->End)));
					Writer.WriteValue(TEXT("WaitUs"), ToMicroseconds(Queue.Wait.Between(Frame->Start, Frame->End)));
				}
				else
				{
					const FPhase& Range = Phases[Phase - 1];
					TArray<double> Busy;
					double TotalBusy = 0.0;
					double TotalWait = 0.0;
					int32 Busiest = Range.First;
					for (int32 Index = Range.First; Index <= Range.Last; ++Index)
					{
						const FFrameSample& Sample = GameFrames[Index];
						const double FrameBusy = Queue.Work.Between(Sample.Start, Sample.End);
						Busiest = FrameBusy > Queue.Work.Between(GameFrames[Busiest].Start, GameFrames[Busiest].End) ? Index : Busiest;
						Busy.Add(FrameBusy);
						TotalBusy += FrameBusy;
						TotalWait += Queue.Wait.Between(Sample.Start, Sample.End);
					}
					Busy.Sort();
					Writer.WriteValue(TEXT("Frames"), static_cast<int64>(Range.Frames()));
					Writer.WriteValue(TEXT("AvgBusyUs"), ToMicroseconds(TotalBusy / Range.Frames()));
					Writer.WriteValue(TEXT("P50BusyUs"), ToMicroseconds(Percentile(Busy, 0.50)));
					Writer.WriteValue(TEXT("P95BusyUs"), ToMicroseconds(Percentile(Busy, 0.95)));
					Writer.WriteValue(TEXT("MaxBusyUs"), ToMicroseconds(Busy.Last()));
					Writer.WriteValue(TEXT("MaxBusyFrame"), static_cast<int64>(GameFrames[Busiest].Index));
					Writer.WriteValue(TEXT("AvgWaitUs"), ToMicroseconds(TotalWait / Range.Frames()));
					if (Async)
					{
						const double AsyncFrames = static_cast<double>(FMath::Max<int64>(Async->GpuFrames, 1));
						Writer.WriteValue(TEXT("GpuFrames"), Async->GpuFrames);
						Writer.WriteValue(TEXT("AvgGraphicsFrameUs"), ToMicroseconds(Async->GraphicsFrame / AsyncFrames));
						Writer.WriteValue(TEXT("AvgIdleUs"), ToMicroseconds(Async->Idle / AsyncFrames));
						Writer.WriteValue(TEXT("AvgHeadIdleUs"), ToMicroseconds(Async->HeadIdle / AsyncFrames));
						Writer.WriteValue(TEXT("AvgTailIdleUs"), ToMicroseconds(Async->TailIdle / AsyncFrames));
						Writer.WriteValue(TEXT("CrossingFrames"), Async->CrossingFrames);
						Writer.WriteValue(TEXT("AvgCrossUs"), ToMicroseconds(Async->Cross / AsyncFrames));
					}
				}
				Writer.WriteObjectEnd();
			});
	};

	struct FQueueLeaf
	{
		double Start;
		double End;
		int32 NameId;
		int64 Frame;
	};
	struct FQueueScan
	{
		TMap<int64, TPair<double, double>> Frames;
		TArray<FQueueLeaf> Leaves;
	};
	struct FPassStat
	{
		int64 Calls = 0;
		int64 CrossingCalls = 0;
		double Busy = 0.0;
		double GraphicsOverlap = 0.0;
		double NextFrame = 0.0;
		TMap<int32, double> PerGraphics;
	};
	struct FScanScope
	{
		uint32 Depth;
		uint32 TimerIndex;
		double Start;
		double End;
		int64 Frame;
		bool bHasChild;
	};
	constexpr double AsyncMarginSeconds = 0.1;
	constexpr int32 AsyncPassLimit = 8;
	constexpr int32 AsyncGraphicsLimit = 3;
	TMap<FString, int32> NameIds;
	TArray<FString> NameList;
	auto InternName = [&NameIds, &NameList](const FString& Name) -> int32
	{
		if (const int32* Found = NameIds.Find(Name))
		{
			return *Found;
		}
		NameList.Add(Name);
		return NameIds.Add(Name, NameList.Num() - 1);
	};
	auto IsGpuIdleName = [](const FString& Name)
	{
		return Name.StartsWith(TEXT("GpuWork")) || Name.StartsWith(TEXT("GpuWait"));
	};
	const FGpuQueue* GraphicsQueue = Queues.FindByPredicate(
		[](const FGpuQueue& Queue)
		{
			return Queue.Name.Contains(TEXT("Graphics"));
		});
	const bool bHasAsyncQueue = Queues.ContainsByPredicate(
		[](const FGpuQueue& Queue)
		{
			return Queue.Name.Contains(TEXT("Compute"));
		});

	auto ScanQueue = [&](const FGpuQueue& Queue, double From, double To)
	{
		Heartbeat();
		FQueueScan Scan;
		TArray<FScanScope, TInlineAllocator<32>> Stack;
		auto Close = [&]()
		{
			const FScanScope Scope = Stack.Pop(EAllowShrinking::No);
			if (Scope.bHasChild)
			{
				return;
			}
			const TraceServices::FTimingProfilerTimer* Timer = Reader.GetTimer(Scope.TimerIndex);
			if (!Timer || !Timer->Name || Options.IsExcluded(Timer->Name))
			{
				return;
			}
			const FString Name = FormatEventName(*Timing, Reader, Scope.TimerIndex, true);
			if (!IsGpuIdleName(Name))
			{
				Scan.Leaves.Add({Scope.Start, Scope.End, InternName(Name), Stack.IsEmpty() ? Scope.Frame : Stack[0].Frame});
			}
		};
		Timing->ReadTimeline(Queue.TimelineIndex,
			[&](const TraceServices::ITimingProfilerProvider::Timeline& Timeline)
			{
				Timeline.EnumerateEvents(From, To,
					[&](double Start, double End, uint32 Depth, const TraceServices::FTimingProfilerEvent& Event)
					{
						if (!FMath::IsFinite(End))
						{
							End = Session->GetDurationSeconds();
						}
						while (!Stack.IsEmpty() && Stack.Last().Depth >= Depth)
						{
							Close();
						}
						if (!Stack.IsEmpty())
						{
							Stack.Last().bHasChild = true;
						}
						int64 Frame = INDEX_NONE;
						if (Depth == 0)
						{
							const FString FrameName = FormatEventName(*Timing, Reader, Event.TimerIndex, false);
							if (FrameName.StartsWith(TEXT("Frame")) && ParseTrailingNumber(FrameName, Frame))
							{
								Scan.Frames.Add(Frame, TPair<double, double>(Start, End));
							}
							else
							{
								Frame = INDEX_NONE;
							}
						}
						Stack.Add({Depth, Event.TimerIndex, Start, End, Frame, false});
						return TraceServices::EEventEnumerate::Continue;
					});
			});
		while (!Stack.IsEmpty())
		{
			Close();
		}
		return Scan;
	};

	auto AnalyzeAsync = [&](const FGpuQueue& Async, const FGpuQueue& Graphics, const FQueueScan& GraphicsScan, const FPhase& Range, int32 Phase)
	{
		const FQueueScan AsyncScan = ScanQueue(Async, Range.Start - AsyncMarginSeconds, Range.End + AsyncMarginSeconds);
		FAsyncStats Stats;
		for (const TPair<int64, TPair<double, double>>& Pair : AsyncScan.Frames)
		{
			const double AsyncStart = Pair.Value.Key;
			const double AsyncEnd = Pair.Value.Value;
			const TPair<double, double>* Current = GraphicsScan.Frames.Find(Pair.Key);
			if (AsyncStart < Range.Start || AsyncStart >= Range.End || !Current)
			{
				continue;
			}
			const double GraphicsStart = Current->Key;
			const double GraphicsEnd = Current->Value;
			const double GraphicsLength = GraphicsEnd - GraphicsStart;
			++Stats.GpuFrames;
			Stats.GraphicsFrame += GraphicsLength;
			Stats.Idle += FMath::Max(0.0, GraphicsLength - Async.Work.Between(GraphicsStart, GraphicsEnd));
			Stats.HeadIdle += Async.Work.FirstBusyAtOrAfter(GraphicsStart, GraphicsEnd) - GraphicsStart;
			const double LastInsideGraphics = Async.Work.LastBusyAtOrBefore(GraphicsEnd, GraphicsStart);
			Stats.TailIdle += LastInsideGraphics > GraphicsStart ? GraphicsEnd - LastInsideGraphics : 0.0;
			const TPair<double, double>* Next = GraphicsScan.Frames.Find(Pair.Key + 1);
			if (Next)
			{
				const double AsyncLast = Async.Work.LastBusyAtOrBefore(AsyncEnd, AsyncStart);
				if (AsyncLast > Next->Key)
				{
					++Stats.CrossingFrames;
					Stats.Cross += Async.Work.Between(Next->Key, AsyncLast);
				}
			}
		}

		TMap<int32, FPassStat> Passes;
		for (const FQueueLeaf& Leaf : AsyncScan.Leaves)
		{
			if (Leaf.Start < Range.Start || Leaf.Start >= Range.End)
			{
				continue;
			}
			FPassStat& Pass = Passes.FindOrAdd(Leaf.NameId);
			++Pass.Calls;
			Pass.Busy += Async.Work.Between(Leaf.Start, Leaf.End);
			Pass.GraphicsOverlap += Graphics.Work.Between(Leaf.Start, Leaf.End);
			const int32 FirstGraphics = Algo::LowerBoundBy(GraphicsScan.Leaves, Leaf.Start,
				[](const FQueueLeaf& Other)
				{
					return Other.End;
				});
			for (int32 Index = FirstGraphics; Index < GraphicsScan.Leaves.Num() && GraphicsScan.Leaves[Index].Start < Leaf.End; ++Index)
			{
				const FQueueLeaf& Other = GraphicsScan.Leaves[Index];
				const double Overlap = FMath::Min(Leaf.End, Other.End) - FMath::Max(Leaf.Start, Other.Start);
				if (Overlap > 0.0)
				{
					Pass.PerGraphics.FindOrAdd(Other.NameId) += Overlap;
				}
			}
			const TPair<double, double>* Next = Leaf.Frame != INDEX_NONE ? GraphicsScan.Frames.Find(Leaf.Frame + 1) : nullptr;
			if (Next && Leaf.End > Next->Key)
			{
				Pass.NextFrame += Leaf.End - FMath::Max(Leaf.Start, Next->Key);
				++Pass.CrossingCalls;
			}
		}

		TArray<int32> PassIds;
		Passes.GetKeys(PassIds);
		PassIds.Sort(
			[&Passes](int32 A, int32 B)
			{
				return Passes[A].Busy > Passes[B].Busy;
			});
		PassIds.SetNum(FMath::Min(PassIds.Num(), AsyncPassLimit));
		for (int32 PassId : PassIds)
		{
			const FPassStat& Pass = Passes[PassId];
			TArray<int32> GraphicsIds;
			Pass.PerGraphics.GetKeys(GraphicsIds);
			GraphicsIds.Sort(
				[&Pass](int32 A, int32 B)
				{
					return Pass.PerGraphics[A] > Pass.PerGraphics[B];
				});
			GraphicsIds.SetNum(FMath::Min(GraphicsIds.Num(), AsyncGraphicsLimit));
			Emit(Lines, TEXT("GpuOverlap"),
				[&](FRedoxJsonWriter& Writer)
				{
					QueueHeader(Async)(Writer);
					Writer.WriteValue(TEXT("Name"), NameList[PassId]);
					Writer.WriteValue(TEXT("StartTimeSeconds"), Range.Start);
					Writer.WriteValue(TEXT("EndTimeSeconds"), Range.End);
					Writer.WriteObjectStart(TEXT("Attributes"));
					for (int32 Index = 0; Index < GraphicsIds.Num(); ++Index)
					{
						Writer.WriteValue(FString::Printf(TEXT("Graphics%d"), Index), NameList[GraphicsIds[Index]]);
					}
					Writer.WriteObjectEnd();
					Writer.WriteObjectStart(TEXT("Metrics"));
					Writer.WriteValue(TEXT("Phase"), static_cast<int64>(Phase));
					Writer.WriteValue(TEXT("Frames"), static_cast<int64>(Range.Frames()));
					Writer.WriteValue(TEXT("Calls"), Pass.Calls);
					Writer.WriteValue(TEXT("BusyUs"), ToMicroseconds(Pass.Busy));
					Writer.WriteValue(TEXT("GraphicsOverlapUs"), ToMicroseconds(Pass.GraphicsOverlap));
					Writer.WriteValue(TEXT("NextFrameUs"), ToMicroseconds(Pass.NextFrame));
					Writer.WriteValue(TEXT("CrossingCalls"), Pass.CrossingCalls);
					for (int32 Index = 0; Index < GraphicsIds.Num(); ++Index)
					{
						Writer.WriteValue(FString::Printf(TEXT("Graphics%dUs"), Index), ToMicroseconds(Pass.PerGraphics[GraphicsIds[Index]]));
					}
					Writer.WriteObjectEnd();
				});
		}
		return Stats;
	};

	static const TCHAR* const CpuGroups[] = {TEXT("GameThread"), TEXT("RenderThread"), TEXT("RHI"), TEXT("Workers")};
	for (int32 Phase : DetailedPhases)
	{
		const FPhase& Range = Phases[Phase - 1];
		for (const TCHAR* Group : CpuGroups)
		{
			TArray<FTimerRow> Rows = AggregateCpu(InGroup(Group), Range.Start, Range.End, true);
			EmitRows(Rows, Options.TopTimers, Phase, nullptr, Range.Frames(), GroupHeader(Group));
		}
		FQueueScan GraphicsScan;
		if (GraphicsQueue && bHasAsyncQueue)
		{
			GraphicsScan = ScanQueue(*GraphicsQueue, Range.Start - AsyncMarginSeconds, Range.End + AsyncMarginSeconds);
		}
		for (const FGpuQueue& Queue : Queues)
		{
			FAsyncStats Async;
			const bool bAsync = GraphicsQueue && Queue.Name.Contains(TEXT("Compute"));
			if (bAsync)
			{
				Async = AnalyzeAsync(Queue, *GraphicsQueue, GraphicsScan, Range, Phase);
			}
			EmitQueueStat(Queue, Phase, nullptr, bAsync ? &Async : nullptr);
			TArray<FTimerRow> Rows = AggregateGpu(Queue, Range.Start, Range.End, Range.Frames());
			EmitRows(Rows, Options.TopTimers, Phase, nullptr, Range.Frames(), QueueHeader(Queue));
		}
	}

	struct FOpenSpike
	{
		uint32 Depth;
		int32 NameId;
		double Start;
		double End;
		double Busy;
	};
	struct FSpikeCandidate
	{
		int32 Queue;
		int32 Phase;
		int32 NameId;
		uint32 Depth;
		double Start;
		double End;
		double Busy;
		double Median;
		int32 Instances;
	};
	constexpr double SpikeRatio = 2.5;
	constexpr double SpikeMinExcess = 1.0e-3;
	constexpr double SpikeWrapperFraction = 0.5;
	constexpr double SpikeNestedExcessFraction = 0.5;
	constexpr int32 SpikeMinInstances = 10;
	constexpr int32 SpikesPerName = 3;
	constexpr int32 SpikesPerPhase = 10;
	auto PhaseOfTime = [&Phases](double Time, bool& bInside)
	{
		for (int32 Index = 0; Index < Phases.Num(); ++Index)
		{
			if (Time <= Phases[Index].End)
			{
				bInside = Time >= Phases[Index].Start;
				return Index;
			}
		}
		bInside = false;
		return Phases.Num() - 1;
	};
	auto SpikeKey = [](int32 Queue, int32 Phase, int32 NameId)
	{
		return (static_cast<uint64>(Queue) << 48) | (static_cast<uint64>(Phase) << 32) | static_cast<uint64>(static_cast<uint32>(NameId));
	};
	const double SpikeRangeStart = Phases[0].Start;
	const double SpikeRangeEnd = Phases.Last().End;
	TMap<uint64, TArray<float>> InstanceBusy;
	TArray<FSpikeCandidate> Candidates;
	uint32 SpikeEvents = 0;
	for (int32 QueueIndex = 0; QueueIndex < Queues.Num(); ++QueueIndex)
	{
		Heartbeat();
		const FGpuQueue& Queue = Queues[QueueIndex];
		TArray<FOpenSpike, TInlineAllocator<32>> Stack;
		auto Close = [&]()
		{
			const FOpenSpike Scope = Stack.Pop(EAllowShrinking::No);
			if (Scope.NameId == INDEX_NONE)
			{
				return;
			}
			bool bInside = false;
			const int32 Phase = PhaseOfTime(Scope.Start, bInside);
			if (bInside)
			{
				InstanceBusy.FindOrAdd(SpikeKey(QueueIndex, Phase, Scope.NameId)).Add(static_cast<float>(Scope.Busy));
			}
			const bool bFrameSized = Stack.IsEmpty() || Scope.Busy > SpikeWrapperFraction * Stack[0].Busy;
			if (Scope.Busy >= SpikeMinExcess && !bFrameSized && !IsGpuIdleName(NameList[Scope.NameId]))
			{
				Candidates.Add({QueueIndex, Phase, Scope.NameId, Scope.Depth, Scope.Start, Scope.End, Scope.Busy, 0.0, 0});
			}
		};
		Timing->ReadTimeline(Queue.TimelineIndex,
			[&](const TraceServices::ITimingProfilerProvider::Timeline& Timeline)
			{
				Timeline.EnumerateEvents(SpikeRangeStart, SpikeRangeEnd,
					[&](double EventStart, double EventEnd, uint32 Depth, const TraceServices::FTimingProfilerEvent& Event)
					{
						if ((++SpikeEvents & 1023) == 0)
						{
							Heartbeat();
						}
						while (!Stack.IsEmpty() && Stack.Last().Depth >= Depth)
						{
							Close();
						}
						int32 NameId = INDEX_NONE;
						const TraceServices::FTimingProfilerTimer* Timer = Reader.GetTimer(Event.TimerIndex);
						if (Timer && Timer->Name && !Options.IsExcluded(Timer->Name))
						{
							NameId = InternName(FormatEventName(*Timing, Reader, Event.TimerIndex, true));
						}
						const double Busy = Queue.Work.Between(FMath::Max(EventStart, SpikeRangeStart), FMath::Min(EventEnd, SpikeRangeEnd));
						Stack.Add({Depth, NameId, EventStart, EventEnd, Busy});
						return TraceServices::EEventEnumerate::Continue;
					});
			});
		while (!Stack.IsEmpty())
		{
			Close();
		}
	}

	TMap<uint64, TPair<int32, double>> InstanceStats;
	for (TPair<uint64, TArray<float>>& Pair : InstanceBusy)
	{
		Pair.Value.Sort();
		InstanceStats.Add(Pair.Key, TPair<int32, double>(Pair.Value.Num(), Pair.Value[Pair.Value.Num() / 2]));
	}
	TArray<FSpikeCandidate> Spikes;
	for (FSpikeCandidate& Candidate : Candidates)
	{
		const TPair<int32, double>* Stats = InstanceStats.Find(SpikeKey(Candidate.Queue, Candidate.Phase, Candidate.NameId));
		if (!Stats || Stats->Key < SpikeMinInstances)
		{
			continue;
		}
		Candidate.Instances = Stats->Key;
		Candidate.Median = Stats->Value;
		if (Candidate.Busy > SpikeRatio * Candidate.Median && Candidate.Busy - Candidate.Median >= SpikeMinExcess)
		{
			Spikes.Add(Candidate);
		}
	}
	Spikes.Sort(
		[](const FSpikeCandidate& A, const FSpikeCandidate& B)
		{
			if (A.Queue != B.Queue)
			{
				return A.Queue < B.Queue;
			}
			return A.Start != B.Start ? A.Start < B.Start : A.Depth < B.Depth;
		});
	TArray<FSpikeCandidate> Kept;
	for (int32 Index = 0; Index < Spikes.Num(); ++Index)
	{
		const FSpikeCandidate& Outer = Spikes[Index];
		const double OuterExcess = Outer.Busy - Outer.Median;
		bool bWrapper = false;
		for (int32 Other = Index + 1; !bWrapper && Other < Spikes.Num() && Spikes[Other].Queue == Outer.Queue && Spikes[Other].Start < Outer.End;
			++Other)
		{
			const FSpikeCandidate& Inner = Spikes[Other];
			bWrapper = Inner.Depth > Outer.Depth && Inner.End <= Outer.End && Inner.Busy - Inner.Median >= SpikeNestedExcessFraction * OuterExcess;
		}
		if (!bWrapper)
		{
			Kept.Add(Outer);
		}
	}
	TMap<uint64, int32> NameSpikeTotals;
	for (const FSpikeCandidate& Spike : Kept)
	{
		++NameSpikeTotals.FindOrAdd(SpikeKey(Spike.Queue, Spike.Phase, Spike.NameId));
	}
	Kept.Sort(
		[](const FSpikeCandidate& A, const FSpikeCandidate& B)
		{
			return A.Busy - A.Median > B.Busy - B.Median;
		});
	TMap<uint64, int32> NameSpikesKept;
	TMap<int32, int32> PhaseSpikesKept;
	for (const FSpikeCandidate& Spike : Kept)
	{
		const uint64 Key = SpikeKey(Spike.Queue, Spike.Phase, Spike.NameId);
		if (++NameSpikesKept.FindOrAdd(Key) > SpikesPerName || ++PhaseSpikesKept.FindOrAdd(Spike.Phase) > SpikesPerPhase)
		{
			continue;
		}
		const FGpuQueue& Queue = Queues[Spike.Queue];
		const int32 FrameSlot = FMath::Clamp(Algo::UpperBoundBy(GameFrames, Spike.Start,
												 [](const FFrameSample& Sample)
												 {
													 return Sample.Start;
												 }) -
												 1,
			0, NumFrames - 1);
		Emit(Lines, TEXT("GpuSpike"),
			[&](FRedoxJsonWriter& Writer)
			{
				QueueHeader(Queue)(Writer);
				Writer.WriteValue(TEXT("Name"), NameList[Spike.NameId]);
				WriteScope(Writer, &GameFrames[FrameSlot]);
				Writer.WriteValue(TEXT("StartTimeSeconds"), Spike.Start);
				Writer.WriteValue(TEXT("EndTimeSeconds"), Spike.End);
				Writer.WriteObjectStart(TEXT("Metrics"));
				Writer.WriteValue(TEXT("Phase"), static_cast<int64>(Spike.Phase + 1));
				Writer.WriteValue(TEXT("DurationUs"), ToMicroseconds(Spike.Busy));
				Writer.WriteValue(TEXT("MedianUs"), ToMicroseconds(Spike.Median));
				Writer.WriteValue(TEXT("Instances"), static_cast<int64>(Spike.Instances));
				Writer.WriteValue(TEXT("NameSpikes"), static_cast<int64>(NameSpikeTotals[Key]));
				Writer.WriteObjectEnd();
			});
	}

	struct FReport
	{
		FFrameSample Span;
		const TCHAR* Role;
		int32 Phase;
		double Median;
		double Threshold;
		double Excess;
	};
	TArray<FReport> Reports;
	const int32 ShutdownFirst = Phases.Last().Last + 1;
	for (int32 Index = Phases[0].First; Index < ShutdownFirst; ++Index)
	{
		if (!IsOver(Index))
		{
			continue;
		}
		FReport Report{GameFrames[Index], TEXT("Hitch"), PhaseOf(Index), LocalMedian[Index], HitchThreshold(LocalMedian[Index]), 0.0};
		for (; Index < ShutdownFirst && IsOver(Index); ++Index)
		{
			Report.Span.LastIndex = GameFrames[Index].Index;
			Report.Span.End = GameFrames[Index].End;
			Report.Excess += GameFrames[Index].Duration() - LocalMedian[Index];
		}
		Reports.Add(Report);
	}
	Reports.Sort(
		[](const FReport& A, const FReport& B)
		{
			return A.Excess > B.Excess;
		});
	Reports.SetNum(FMath::Min(Reports.Num(), Options.MaxHitches));
	if (Phases[0].First > 0)
	{
		FFrameSample Startup = GameFrames[0];
		Startup.LastIndex = GameFrames[Phases[0].First - 1].Index;
		Startup.End = GameFrames[Phases[0].First - 1].End;
		Reports.Add({Startup, TEXT("Startup"), 1, Phases[0].Median, Phases[0].Threshold, Startup.Duration() - Phases[0].Median * Startup.Count()});
	}
	for (int32 Phase : DetailedPhases)
	{
		const FPhase& Range = Phases[Phase - 1];
		int32 Typical = Range.First;
		for (int32 Index = Range.First; Index <= Range.Last; ++Index)
		{
			Typical = FMath::Abs(GameFrames[Index].Duration() - Range.Median) < FMath::Abs(GameFrames[Typical].Duration() - Range.Median) ? Index : Typical;
		}
		Reports.Add({GameFrames[Typical], TEXT("Typical"), Phase, Range.Median, Range.Threshold, 0.0});
	}

	TMap<FString, int32> Ranks;
	for (const FReport& Report : Reports)
	{
		const FFrameSample& Frame = Report.Span;
		const int32 Rank = ++Ranks.FindOrAdd(Report.Role);
		Emit(Lines, TEXT("Hitch"),
			[&](FRedoxJsonWriter& Writer)
			{
				Writer.WriteValue(TEXT("Category"), Report.Role);
				Writer.WriteValue(TEXT("FrameIndex"), static_cast<int64>(Frame.Index));
				Writer.WriteValue(TEXT("FrameType"), TEXT("Game"));
				Writer.WriteValue(TEXT("StartTimeSeconds"), Frame.Start);
				Writer.WriteValue(TEXT("EndTimeSeconds"), Frame.End);
				Writer.WriteObjectStart(TEXT("Metrics"));
				Writer.WriteValue(TEXT("DurationUs"), ToMicroseconds(Frame.Duration()));
				Writer.WriteValue(TEXT("Frames"), Frame.Count());
				Writer.WriteValue(TEXT("LastFrameIndex"), static_cast<int64>(Frame.LastIndex));
				Writer.WriteValue(TEXT("Phase"), static_cast<int64>(Report.Phase));
				Writer.WriteValue(TEXT("MedianUs"), ToMicroseconds(Report.Median));
				Writer.WriteValue(TEXT("ThresholdUs"), ToMicroseconds(Report.Threshold));
				Writer.WriteValue(TEXT("ExcessUs"), ToMicroseconds(Report.Excess));
				Writer.WriteValue(TEXT("Rank"), static_cast<int64>(Rank));
				Writer.WriteObjectEnd();
			});
		for (const TCHAR* Group : CpuGroups)
		{
			TArray<FTimerRow> Rows = AggregateCpu(InGroup(Group), Frame.Start, Frame.End, false);
			EmitRows(Rows, Options.TopTimers, Report.Phase, &Frame, 0, GroupHeader(Group));
		}
		for (const FGpuQueue& Queue : Queues)
		{
			EmitQueueStat(Queue, Report.Phase, &Frame);
			TArray<FTimerRow> Rows = AggregateGpu(Queue, Frame.Start, Frame.End, 1);
			EmitRows(Rows, Options.TopTimers, Report.Phase, &Frame, 0, QueueHeader(Queue));
		}

		const double MinDuration = FMath::Max(1.0e-4, Frame.Duration() * 0.005);
		const int64 BaseTick = ToTicks(Frame.Start);
		Threads.EnumerateThreads(
			[&](const TraceServices::FThreadInfo& Info)
			{
				const TCHAR* const* Group = ThreadGroups.Find(Info.Id);
				uint32 TimelineIndex = 0;
				if (!Group || !Timing->GetCpuThreadTimelineIndex(Info.Id, TimelineIndex))
				{
					return;
				}
				if (FCString::Strcmp(*Group, TEXT("Workers")) == 0)
				{
					const uint32 ThreadId = Info.Id;
					TArray<FTimerRow> Rows = AggregateCpu(
						[ThreadId](uint32 Id)
						{
							return Id == ThreadId;
						},
						Frame.Start, Frame.End, false);
					double Busy = 0.0;
					for (const FTimerRow& Row : Rows)
					{
						Busy += Row.Excl;
					}
					if (Busy >= 2.0e-4)
					{
						EmitRows(Rows, 3, Report.Phase, &Frame, 0,
							[&Info](FRedoxJsonWriter& Writer)
							{
								Writer.WriteValue(TEXT("Category"), TEXT("WorkerThread"));
								Writer.WriteValue(TEXT("ThreadId"), LexToString(Info.Id));
								Writer.WriteValue(TEXT("ThreadName"), Info.Name ? Info.Name : TEXT(""));
							});
					}
					return;
				}

				FScopeColumns Columns;
				Timing->ReadTimeline(TimelineIndex,
					[&](const TraceServices::ITimingProfilerProvider::Timeline& Timeline)
					{
						Timeline.EnumerateEvents(Frame.Start, Frame.End,
							[&](double Start, double End, uint32 Depth, const TraceServices::FTimingProfilerEvent& Event)
							{
								const bool bIncomplete = !FMath::IsFinite(End);
								if (bIncomplete)
								{
									End = Session->GetDurationSeconds();
								}
								if (Columns.Defs.Num() >= FrameTreeLimit)
								{
									return TraceServices::EEventEnumerate::Stop;
								}
								if (Depth > FrameTreeMaxDepth || End - Start < MinDuration)
								{
									return TraceServices::EEventEnumerate::Continue;
								}
								const int32 Def = ResolveDef(*Timing, Reader, Event.TimerIndex, Lines);
								if (Def != INDEX_NONE)
								{
									const int64 StartTick = ToTicks(Start);
									const int32 Index = Columns.Defs.Add(Def);
									Columns.Starts.Add(StartTick);
									Columns.Durations.Add(ToTicks(End) - StartTick);
									Columns.Depths.Add(static_cast<int32>(Depth));
									if (bIncomplete)
									{
										Columns.IncompleteIndices.Add(Index);
									}
								}
								return TraceServices::EEventEnumerate::Continue;
							});
					});
				if (!Columns.IsEmpty())
				{
					EmitScopes(Lines, TEXT("FrameTree"), Columns, BaseTick,
						[&](FRedoxJsonWriter& Writer)
						{
							Writer.WriteValue(TEXT("Category"), Report.Role);
							Writer.WriteValue(TEXT("FrameIndex"), static_cast<int64>(Frame.Index));
							Writer.WriteValue(TEXT("FrameType"), TEXT("Game"));
							Writer.WriteValue(TEXT("ThreadId"), LexToString(Info.Id));
							Writer.WriteValue(TEXT("ThreadName"), Info.Name ? Info.Name : TEXT(""));
						});
				}
			});
	}

	CollectTimelineSummary(Lines, Heartbeat);
}

void FRedoxSessionExporter::CollectTimelineSummary(FLines& Lines, TFunctionRef<void()> Heartbeat)
{
	using namespace REDOX_INTERNAL;
	const TraceServices::ITimingProfilerProvider* Timing = TraceServices::ReadTimingProfilerProvider(*Session);
	if (!Timing)
	{
		return;
	}
	const TraceServices::ITimingProfilerTimerReader& Reader = Timing->GetTimerReader();
	const TraceServices::IThreadProvider& Threads = TraceServices::ReadThreadProvider(*Session);

	enum class EPsoScope : uint8
	{
		None,
		Result,
		Priority,
		Create,
	};
	TMap<const TraceServices::FTimingProfilerTimer*, EPsoScope> Kinds;
	auto KindOf = [&Kinds](const TraceServices::FTimingProfilerTimer* Timer)
	{
		if (!Timer || !Timer->Name)
		{
			return EPsoScope::None;
		}
		if (const EPsoScope* Found = Kinds.Find(Timer))
		{
			return *Found;
		}
		const FStringView Name(Timer->Name);
		const EPsoScope Kind =
			Name.StartsWith(TEXTVIEW("PSOPrecache: ")) ? EPsoScope::Result
			: Name.StartsWith(TEXTVIEW("Priority: "))  ? EPsoScope::Priority
			: FCString::Strstr(Timer->Name, TEXT("CreateComputePipelineState")) || FCString::Strstr(Timer->Name, TEXT("CreateGraphicsPipelineState"))
				? EPsoScope::Create
				: EPsoScope::None;
		Kinds.Add(Timer, Kind);
		return Kind;
	};

	struct FPsoStat
	{
		int64 Count = 0;
		double Total = 0.0;
		double Max = 0.0;
		double First = DBL_MAX;
		double Last = 0.0;
	};
	struct FPsoEvent
	{
		double Start;
		double End;
		FString Thread;
		FString Result;
		FString Create;
		FString Context;
		FString Detail;
	};
	struct FOpenScope
	{
		uint32 Depth;
		uint32 TimerIndex;
		int32 Event;
		double Start;
		double End;
		double ChildTime;
	};
	struct FLongScope
	{
		double Start;
		double End;
		double Exclusive;
		const TCHAR* Group;
		FString Thread;
		FString Name;
	};
	TMap<FString, FPsoStat> Stats;
	TArray<FPsoEvent> Events;
	TArray<FLongScope> LongScopes;
	auto AddStat = [&Stats](const TCHAR* Name, double Start, double End)
	{
		FPsoStat& Stat = Stats.FindOrAdd(Name);
		++Stat.Count;
		Stat.Total += End - Start;
		Stat.Max = FMath::Max(Stat.Max, End - Start);
		Stat.First = FMath::Min(Stat.First, Start);
		Stat.Last = FMath::Max(Stat.Last, End);
	};

	Threads.EnumerateThreads(
		[&](const TraceServices::FThreadInfo& Info)
		{
			uint32 TimelineIndex = 0;
			if (!Timing->GetCpuThreadTimelineIndex(Info.Id, TimelineIndex))
			{
				return;
			}
			Heartbeat();
			const TCHAR* Group = ThreadGroup(Info.Name);
			TArray<FOpenScope, TInlineAllocator<64>> Stack;
			auto Close = [&]()
			{
				const FOpenScope Scope = Stack.Pop(EAllowShrinking::No);
				const double Duration = Scope.End - Scope.Start;
				if (!Stack.IsEmpty())
				{
					Stack.Last().ChildTime += Duration;
				}
				if (Group && Duration - Scope.ChildTime >= LongScopeSeconds)
				{
					const TraceServices::FTimingProfilerTimer* Timer = Reader.GetTimer(Scope.TimerIndex);
					FString Name = FormatEventName(*Timing, Reader, Scope.TimerIndex, false);
					if (Timer && Timer->Name && !Options.IsExcluded(Timer->Name) && !Options.IsWait(Name))
					{
						LongScopes.Add({Scope.Start, Scope.End, Duration - Scope.ChildTime, Group, Info.Name ? Info.Name : TEXT(""), MoveTemp(Name)});
					}
				}
			};
			Timing->ReadTimeline(TimelineIndex,
				[&](const TraceServices::ITimingProfilerProvider::Timeline& Timeline)
				{
					Timeline.EnumerateEvents(0.0, Session->GetDurationSeconds(),
						[&](double Start, double End, uint32 Depth, const TraceServices::FTimingProfilerEvent& Event)
						{
							if (!FMath::IsFinite(End))
							{
								return TraceServices::EEventEnumerate::Continue;
							}
							while (!Stack.IsEmpty() && Stack.Last().Depth >= Depth)
							{
								Close();
							}
							const TraceServices::FTimingProfilerTimer* Timer = Reader.GetTimer(Event.TimerIndex);
							const EPsoScope Kind = KindOf(Timer);
							int32 Owner = Stack.IsEmpty() ? INDEX_NONE : Stack.Last().Event;
							if (Kind == EPsoScope::Result)
							{
								AddStat(Timer->Name, Start, End);
								Owner = INDEX_NONE;
								const FStringView Result = FStringView(Timer->Name).RightChop(13);
								if (Result == TEXTVIEW("Missed") || Result == TEXTVIEW("Too Late"))
								{
									Owner = Events.Add({Start, End, Info.Name ? Info.Name : TEXT(""), FString(Result)});
									for (int32 Index = Stack.Num() - 1; Index >= FMath::Max(0, Stack.Num() - 2); --Index)
									{
										const FString Name = FormatEventName(*Timing, Reader, Stack[Index].TimerIndex, false);
										FString& Context = Events[Owner].Context;
										Context = Context.IsEmpty() ? Name : Context + TEXT(" < ") + Name;
									}
								}
							}
							else if (Kind == EPsoScope::Create)
							{
								AddStat(Timer->Name, Start, End);
								if (Owner != INDEX_NONE && Events[Owner].Create.IsEmpty())
								{
									Events[Owner].Create = Timer->Name;
								}
							}
							else if (Kind == EPsoScope::None && Owner != INDEX_NONE && Events[Owner].Create.IsEmpty() &&
									 Events[Owner].Detail.Len() < 200)
							{
								FString& Detail = Events[Owner].Detail;
								const FString Name = FormatEventName(*Timing, Reader, Event.TimerIndex, false);
								Detail = Detail.IsEmpty() ? Name : Detail + TEXT(" / ") + Name;
							}
							Stack.Add({Depth, Event.TimerIndex, Owner, Start, End, 0.0});
							return TraceServices::EEventEnumerate::Continue;
						});
				});
			while (!Stack.IsEmpty())
			{
				Close();
			}
		});

	Stats.KeySort(
		[](const FString& A, const FString& B)
		{
			return A < B;
		});
	for (const TPair<FString, FPsoStat>& Pair : Stats)
	{
		Emit(Lines, TEXT("PsoStat"),
			[&](FRedoxJsonWriter& Writer)
			{
				Writer.WriteValue(TEXT("Category"), Pair.Key);
				Writer.WriteValue(TEXT("StartTimeSeconds"), Pair.Value.First);
				Writer.WriteValue(TEXT("EndTimeSeconds"), Pair.Value.Last);
				Writer.WriteObjectStart(TEXT("Metrics"));
				Writer.WriteValue(TEXT("Count"), Pair.Value.Count);
				Writer.WriteValue(TEXT("TotalUs"), ToMicroseconds(Pair.Value.Total));
				Writer.WriteValue(TEXT("MaxUs"), ToMicroseconds(Pair.Value.Max));
				Writer.WriteObjectEnd();
			});
	}
	Events.Sort(
		[](const FPsoEvent& A, const FPsoEvent& B)
		{
			return A.End - A.Start > B.End - B.Start;
		});
	for (int32 Index = 0; Index < FMath::Min(Events.Num(), PsoEventLimit); ++Index)
	{
		const FPsoEvent& Pso = Events[Index];
		Emit(Lines, TEXT("PsoEvent"),
			[&](FRedoxJsonWriter& Writer)
			{
				Writer.WriteValue(TEXT("Category"), Pso.Result);
				Writer.WriteValue(TEXT("StartTimeSeconds"), Pso.Start);
				Writer.WriteValue(TEXT("EndTimeSeconds"), Pso.End);
				Writer.WriteValue(TEXT("ThreadName"), Pso.Thread);
				if (!Pso.Create.IsEmpty())
				{
					Writer.WriteValue(TEXT("Name"), Pso.Create);
				}
				if (!Pso.Context.IsEmpty())
				{
					Writer.WriteValue(TEXT("EventName"), Pso.Context);
				}
				if (!Pso.Detail.IsEmpty())
				{
					Writer.WriteValue(TEXT("Message"), Pso.Detail);
				}
				Writer.WriteObjectStart(TEXT("Metrics"));
				Writer.WriteValue(TEXT("DurationUs"), ToMicroseconds(Pso.End - Pso.Start));
				Writer.WriteObjectEnd();
			});
	}
	LongScopes.Sort(
		[](const FLongScope& A, const FLongScope& B)
		{
			return A.Exclusive > B.Exclusive;
		});
	for (int32 Index = 0; Index < FMath::Min(LongScopes.Num(), LongScopeLimit); ++Index)
	{
		const FLongScope& Scope = LongScopes[Index];
		Emit(Lines, TEXT("LongScope"),
			[&](FRedoxJsonWriter& Writer)
			{
				Writer.WriteValue(TEXT("Category"), Scope.Group);
				Writer.WriteValue(TEXT("ThreadName"), Scope.Thread);
				Writer.WriteValue(TEXT("Name"), Scope.Name);
				Writer.WriteValue(TEXT("StartTimeSeconds"), Scope.Start);
				Writer.WriteValue(TEXT("EndTimeSeconds"), Scope.End);
				Writer.WriteObjectStart(TEXT("Metrics"));
				Writer.WriteValue(TEXT("DurationUs"), ToMicroseconds(Scope.End - Scope.Start));
				Writer.WriteValue(TEXT("ExclUs"), ToMicroseconds(Scope.Exclusive));
				Writer.WriteObjectEnd();
			});
	}
}

void FRedoxSessionExporter::PollChild()
{
	const double Now = FPlatformTime::Seconds();
	if (OwnerProcessId != 0 && Now - LastOwnerCheck >= 0.25)
	{
		LastOwnerCheck = Now;
		if (!FPlatformProcess::IsApplicationRunning(OwnerProcessId))
		{
			bStopRequested.store(true);
		}
	}
	ChildOutput += FPlatformProcess::ReadPipe(OutputRead);
	FString Line;
	int32 Newline = 0;
	while (ChildOutput.FindChar(TEXT('\n'), Newline))
	{
		Line = ChildOutput.Left(Newline).TrimEnd();
		ChildOutput.RightChopInline(Newline + 1);
		if (Line == TEXT("REDOX_READY 3"))
		{
			bReady = true;
			LastReceiverActivity = Now;
		}
		else if (Line.StartsWith(TEXT("REDOX_LIVE ")) || Line.StartsWith(TEXT("REDOX_DONE ")) || Line.StartsWith(TEXT("REDOX_FINALIZING ")))
		{
			TArray<FString> Counts;
			Line.ParseIntoArrayWS(Counts);
			if (Counts.Num() == 3)
			{
				AcknowledgedRecords = FCString::Strtoui64(*Counts[1], nullptr, 10);
				AcknowledgedEvents = FCString::Strtoui64(*Counts[2], nullptr, 10);
				LastReceiverActivity = Now;
				bDone |= Line.StartsWith(TEXT("REDOX_DONE "));
				if (Line.StartsWith(TEXT("REDOX_FINALIZING ")))
				{
					Stage = TEXT("Compressing");
				}
			}
		}
		else if (!Line.IsEmpty())
		{
			ReceiverError = Line.Left(2048);
			UE_LOG(TraceInsights, Error, TEXT("REDox receiver: %s"), *ReceiverError);
		}
	}
}

void FRedoxSessionExporter::WriteStatus(const TCHAR* State, const FString& Error)
{
	if (StatusFile.IsEmpty())
	{
		return;
	}
	IFileManager::Get().MakeDirectory(*FPaths::GetPath(StatusFile), true);
	const FString Text =
		FString::Printf(TEXT("[REDox]\nState=%s\nUpdated=%lld\nArchive=%s\nRecords=%llu\nLogicalEvents=%llu\nSentBytes=%llu\nStage=%s\nError=%s\n"),
			State, FDateTime::UtcNow().ToUnixTimestamp(), *Archive, AcknowledgedRecords, AcknowledgedEvents, SentBytes, Stage,
			*Error.Replace(TEXT("\n"), TEXT(" ")).Replace(TEXT("\r"), TEXT(" ")));
	const FString Temporary = StatusFile + TEXT(".tmp");
	if (FFileHelper::SaveStringToFile(Text, *Temporary, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
	{
		IFileManager::Get().Move(*StatusFile, *Temporary, true, true);
	}
}

uint32 FRedoxSessionExporter::Run()
{
	TFuture<void> PipeWatchdog = Async(EAsyncExecution::Thread,
		[this]()
		{
			while (!bFinished.load())
			{
				const double Started = WriteStarted.load();
				if (Started > 0.0 &&
					(FPlatformTime::Seconds() - Started >= 60.0 || (FPlatformTime::Seconds() - Started >= 15.0 && OwnerProcessId != 0 &&
																	   !FPlatformProcess::IsApplicationRunning(OwnerProcessId))))
				{
					bPipeStalled.store(true);
					FPlatformProcess::TerminateProc(Process);
					break;
				}
				FPlatformProcess::Sleep(0.1f);
			}
		});
	FLines Lines;
	Emit(Lines, TEXT("Session"),
		[&](FRedoxJsonWriter& Writer)
		{
			Writer.WriteValue(TEXT("SchemaVersion"), 3);
			Writer.WriteValue(TEXT("ProtocolVersion"), 3);
			Writer.WriteValue(TEXT("Source"), TEXT("Trace"));
			Writer.WriteValue(TEXT("SessionId"), SessionId);
			Writer.WriteValue(TEXT("SourceFile"), Session->GetName());
			Writer.WriteValue(TEXT("Name"), FEngineVersion::Current().ToString());
			Writer.WriteValue(TEXT("Message"),
				TEXT(
					"Insights analysis. Records after this one inherit its SessionId/SourceFile. Scope batches use 100 ns ticks and TimerDef ids. RDG pass/resource intervals are structural, not measured. Summary records are computed when analysis completes."));
			Writer.WriteObjectStart(TEXT("Attributes"));
			Writer.WriteValue(TEXT("TickSeconds"), TEXT("1e-7"));
			Writer.WriteValue(TEXT("Exports"), Options.DescribeExports());
			Writer.WriteValue(TEXT("Exclude"), FString::Join(Options.ExcludePatterns, TEXT(";")));
			Writer.WriteValue(TEXT("Waits"), FString::Join(Options.WaitPatterns, TEXT(";")));
			Writer.WriteValue(TEXT("MinScopeUs"), LexToString(REDOX_INTERNAL::ToMicroseconds(Options.MinScopeSeconds)));
			Writer.WriteValue(TEXT("HitchMs"), Options.HitchMilliseconds > 0.0 ? LexToString(Options.HitchMilliseconds) : FString(TEXT("auto")));
			Writer.WriteValue(TEXT("TopTimers"), LexToString(Options.TopTimers));
			Writer.WriteValue(TEXT("MaxHitches"), LexToString(Options.MaxHitches));
			Writer.WriteObjectEnd();
		});
	bool bOk = SendLines(Lines);
	bool bNaturalEnd = false;
	bool bMore = false;
	double LastStatus = 0.0;
	while (bOk)
	{
		PollChild();
		if (bStopRequested.load())
		{
			bMore = true;
			bNaturalEnd = false;
			break;
		}
		bool bComplete = false;
		{
			TraceServices::FAnalysisSessionReadScope ReadScope(*Session);
			bComplete = Session->IsAnalysisComplete();
		}
		const bool bFinal = bComplete;
		bNaturalEnd = bComplete;
		Stage = TEXT("Collecting");
		bMore = Collect(Lines, bFinal);
		Stage = TEXT("Writing");
		bOk = SendLines(Lines);
		PollChild();
		if (!FPlatformProcess::IsProcRunning(Process))
		{
			bOk = false;
		}
		if (FPlatformTime::Seconds() - LastStatus >= 1.0)
		{
			WriteStatus(bComplete ? TEXT("Draining") : AcknowledgedRecords > 1 ? TEXT("Live") : TEXT("Ready"));
			LastStatus = FPlatformTime::Seconds();
		}
		if (bStopRequested.load())
		{
			bMore = true;
			bNaturalEnd = false;
			break;
		}
		if (bFinal && !bMore)
		{
			break;
		}
		if (!bMore)
		{
			FPlatformProcess::Sleep(0.1f);
		}
	}
	if (bOk && bNaturalEnd && !bMore && Options.bSummary)
	{
		Stage = TEXT("Summarizing");
		WriteStatus(TEXT("Draining"));
		CollectSummary(Lines);
		bOk = SendLines(Lines);
	}
	if (bOk)
	{
		Stage = TEXT("Finalizing");
		if (!bStopRequested.load())
		{
			TraceServices::FAnalysisSessionReadScope ReadScope(*Session);
			if (const TraceServices::ITimingProfilerProvider* Timing = TraceServices::ReadTimingProfilerProvider(*Session))
			{
				auto AddCoverage = [&](uint32 Index, const FString& Id, const FString& Name, bool bGpu, const FCursor* Cursor)
				{
					Timing->ReadTimeline(Index,
						[&](const TraceServices::ITimingProfilerProvider::Timeline& Timeline)
						{
							Emit(Lines, TEXT("TimelineCoverage"),
								[&](FRedoxJsonWriter& Writer)
								{
									Writer.WriteValue(TEXT("Name"), Name);
									Writer.WriteValue(bGpu ? TEXT("QueueId") : TEXT("ThreadId"), Id);
									Writer.WriteValue(TEXT("Completed"), !bMore);
									Writer.WriteObjectStart(TEXT("Attributes"));
									Writer.WriteValue(TEXT("AvailableScopes"), LexToString(Timeline.GetEventCount()));
									Writer.WriteValue(TEXT("ExportedScopes"), LexToString(Cursor ? Cursor->ExportedRecords : 0));
									Writer.WriteValue(TEXT("ExcludedScopes"), LexToString(Cursor ? Cursor->ExcludedRecords : 0));
									Writer.WriteValue(TEXT("ShortScopes"), LexToString(Cursor ? Cursor->ShortRecords : 0));
									Writer.WriteValue(TEXT("AvailableEndSeconds"), FString::Printf(TEXT("%.17g"), Timeline.GetEndTime()));
									Writer.WriteValue(TEXT("ExportedEndSeconds"), FString::Printf(TEXT("%.17g"), Cursor ? Cursor->Time : -1.0));
									Writer.WriteObjectEnd();
								});
						});
				};
				TraceServices::ReadThreadProvider(*Session).EnumerateThreads(
					[&](const TraceServices::FThreadInfo& Info)
					{
						uint32 Index = 0;
						if (Timing->GetCpuThreadTimelineIndex(Info.Id, Index))
						{
							AddCoverage(Index, LexToString(Info.Id), Info.Name ? Info.Name : TEXT(""), false, CpuCursors.Find(Info.Id));
						}
					});
				bool bHasQueues = false;
				Timing->EnumerateGpuQueues(
					[&](const TraceServices::FGpuQueueInfo& Queue)
					{
						bHasQueues = true;
						uint32 Index = 0;
						if (Timing->GetGpuQueueTimelineIndex(Queue.Id, Index))
						{
							AddCoverage(Index, LexToString(Queue.Id), Queue.GetDisplayName(), true, GpuCursors.Find(Index));
						}
						if (Queue.WorkTimelineIndex != ~0u)
						{
							AddCoverage(Queue.WorkTimelineIndex, LexToString(Queue.Id), Queue.GetDisplayName() + TEXT(" Work/Wait"), true,
								GpuCursors.Find(Queue.WorkTimelineIndex));
						}
					});
				if (!bHasQueues)
				{
					uint32 Index = 0;
					if (Timing->GetGpuTimelineIndex(Index))
					{
						AddCoverage(Index, TEXT("LegacyGPU1"), TEXT("GPU1"), true, GpuCursors.Find(Index));
					}
					if (Timing->GetGpu2TimelineIndex(Index))
					{
						AddCoverage(Index, TEXT("LegacyGPU2"), TEXT("GPU2"), true, GpuCursors.Find(Index));
					}
				}
			}
		}
		Emit(Lines, TEXT("SessionEnd"),
			[&](FRedoxJsonWriter& Writer)
			{
				Writer.WriteValue(TEXT("Completed"), bNaturalEnd && !bMore);
				Writer.WriteValue(TEXT("Message"), bMore ? TEXT("Insights closed; remaining export backlog was not drained. Capture is incomplete.")
												   : bNaturalEnd ? TEXT("Analysis completed.")
																 : TEXT("Analysis closed; capture stopped."));
			});
		bOk = SendLines(Lines, false);
	}
	FPlatformProcess::ClosePipe(nullptr, InputWrite);
	InputWrite = nullptr;
	LastReceiverActivity = FPlatformTime::Seconds();
	LastStatus = 0.0;
	while (bOk && FPlatformProcess::IsProcRunning(Process))
	{
		PollChild();
		const double Now = FPlatformTime::Seconds();
		if (Now - LastReceiverActivity >= 60.0)
		{
			bOk = false;
			if (ReceiverError.IsEmpty())
			{
				ReceiverError = TEXT("REDox finalization made no progress for 60 seconds. Check the capture and receiver process.");
			}
			break;
		}
		if (Now - LastStatus >= 1.0)
		{
			WriteStatus(TEXT("Draining"));
			LastStatus = Now;
		}
		FPlatformProcess::Sleep(0.01f);
	}
	PollChild();
	int32 ExitCode = -1;
	FPlatformProcess::GetProcReturnCode(Process, &ExitCode);
	bOk &= bDone && ExitCode == 0;
	Stage = bOk ? TEXT("Finished") : TEXT("Failed");
	FString Error;
	if (!bOk)
	{
		Error =
			!ReceiverError.IsEmpty() ? ReceiverError
			: bPipeStalled.load()
				? TEXT("REDox pipe stopped receiving data; the partial capture is retained.")
				: FString::Printf(
					  TEXT("REDox did not finalize successfully (exit code %d, completion acknowledged: %s). Check the capture and Insights log."),
					  ExitCode, bDone ? TEXT("yes") : TEXT("no"));
		UE_LOG(TraceInsights, Error, TEXT("REDox export failed: %s"), *Error);
	}
	WriteStatus(bOk ? (bNaturalEnd && !bMore ? TEXT("Complete") : TEXT("Stopped")) : TEXT("Error"), Error);
	bFinished.store(true);
	PipeWatchdog.Wait();
	return bOk ? 0 : 1;
}

void FRedoxSessionExporter::Shutdown()
{
	if (Thread)
	{
		Stop();
		const double Deadline = FPlatformTime::Seconds() + 15.0;
		while (!bFinished.load() && FPlatformTime::Seconds() < Deadline)
		{
			FPlatformProcess::Sleep(0.01f);
		}
		if (!bFinished.load() && Process.IsValid())
		{
			FPlatformProcess::TerminateProc(Process);
		}
		Thread->WaitForCompletion();
		delete Thread;
		Thread = nullptr;
	}
	CloseChild();
	Session.Reset();
}

void FRedoxSessionExporter::CloseChild()
{
	if (Process.IsValid())
	{
		if (FPlatformProcess::IsProcRunning(Process))
		{
			FPlatformProcess::TerminateProc(Process);
		}
		FPlatformProcess::CloseProc(Process);
	}
	FPlatformProcess::ClosePipe(ChildInputRead, InputWrite);
	FPlatformProcess::ClosePipe(OutputRead, ChildOutputWrite);
	ChildInputRead = InputWrite = OutputRead = ChildOutputWrite = nullptr;
}

} // namespace X::Editor
