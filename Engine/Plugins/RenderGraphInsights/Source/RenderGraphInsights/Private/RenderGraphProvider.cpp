// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RenderGraphProvider.h"
#include "Dom/JsonObject.h"

namespace UE
{
namespace RenderGraphInsights
{

INSIGHTS_IMPLEMENT_RTTI(FPacket)
INSIGHTS_IMPLEMENT_RTTI(FScopePacket)
INSIGHTS_IMPLEMENT_RTTI(FResourcePacket)
INSIGHTS_IMPLEMENT_RTTI(FTexturePacket)
INSIGHTS_IMPLEMENT_RTTI(FBufferPacket)
INSIGHTS_IMPLEMENT_RTTI(FPassPacket)
INSIGHTS_IMPLEMENT_RTTI(FGraphPacket)
INSIGHTS_IMPLEMENT_RTTI(FPassIntervalPacket)

FName FRenderGraphProvider::ProviderName("RenderGraphProvider");

template <typename ObjectType>
TRDGHandle<ObjectType, uint32> ConvertTo32Bits(TRDGHandle<ObjectType, uint16> Handle)
{
	if (Handle.IsValid())
	{
		return TRDGHandle<ObjectType, uint32>(Handle.GetIndex());
	}
	return {};
}

template <typename HandleType>
HandleType SerializeHandle(const UE::Trace::IAnalyzer::FEventData& EventData, const ANSICHAR* FieldName)
{
	if (EventData.GetValue<bool>("IsHandleType32Bits"))
	{
		return EventData.GetValue<HandleType>(FieldName);
	}
	return ConvertTo32Bits(EventData.GetValue<TRDGHandle<typename HandleType::ObjectType, uint16>>(FieldName));
}

template <typename HandleType>
TArray<HandleType> SerializeHandleArray(const UE::Trace::IAnalyzer::FEventData& EventData, const ANSICHAR* FieldName)
{
	if (EventData.GetValue<bool>("IsHandleType32Bits"))
	{
		static_assert(sizeof(typename HandleType::IndexType) == 4);
		return TArray<HandleType>(EventData.GetArrayView<HandleType>(FieldName));
	}

	using HandleType16 = TRDGHandle<typename HandleType::ObjectType, uint16>;
	TConstArrayView<HandleType16> Handles = EventData.GetArrayView<HandleType16>(FieldName);
	TArray<HandleType> Result;
	Result.Reserve(Handles.Num());
	for (HandleType16 Handle : Handles)
	{
		Result.Emplace(ConvertTo32Bits(Handle));
	}
	return Result;
}

FString GetSizeName(uint32 Bytes)
{
	const uint32 KB = 1024;
	const uint32 MB = 1024 * 1024;

	if (Bytes < MB)
	{
		return FString::Printf(TEXT(" (%.3fKB)"), (float)Bytes / (float)KB);
	}
	else
	{
		return FString::Printf(TEXT(" (%.3fMB)"), (float)Bytes / (float)MB);
	}
}

FStringView GetString(const UE::Trace::IAnalyzer::FEventData& EventData, const ANSICHAR* FieldName)
{
	FStringView Value;
	EventData.GetString(FieldName, Value);
	return Value;
}

FPacket::FPacket(const UE::Trace::IAnalyzer::FOnEventContext& Context)
	: Name(GetString(Context.EventData, "Name"))
	, StartTime(Context.EventTime.AsSeconds(Context.EventData.GetValue<uint64>("StartCycles")))
	, EndTime(Context.EventTime.AsSeconds(Context.EventData.GetValue<uint64>("EndCycles")))
{}

FPassIntervalPacket::FPassIntervalPacket(const UE::Trace::IAnalyzer::FOnEventContext& Context)
	: FPacket(Context)
	, FirstPass(SerializeHandle<FRDGPassHandle>(Context.EventData, "FirstPass"))
	, LastPass(SerializeHandle<FRDGPassHandle>(Context.EventData, "LastPass"))
{}

FScopePacket::FScopePacket(const UE::Trace::IAnalyzer::FOnEventContext& Context)
	: FPassIntervalPacket(Context)
	, Depth(Context.EventData.GetValue<uint16>("Depth"))
{}

FResourcePacket::FResourcePacket(const UE::Trace::IAnalyzer::FOnEventContext& Context)
	: FPassIntervalPacket(Context)
	, Order(Context.EventData.GetValue<uint16>("Order"))
	, SizeInBytes(Context.EventData.GetValue<uint64>("SizeInBytes"))
	, Passes(SerializeHandleArray<FRDGPassHandle>(Context.EventData, "Passes"))
	, bExternal(Context.EventData.GetValue<bool>("IsExternal"))
	, bExtracted(Context.EventData.GetValue<bool>("IsExtracted"))
	, bCulled(Context.EventData.GetValue<bool>("IsCulled"))
	, bTrackingSkipped(Context.EventData.GetValue<bool>("IsTrackingSkipped"))
	, bTransient(Context.EventData.GetValue<bool>("IsTransient"))
	, bTransientUntracked(Context.EventData.GetValue<bool>("IsTransientUntracked"))
	, bTransientCacheHit(Context.EventData.GetValue<bool>("IsTransientCacheHit"))
{
	const auto TransientAllocationOffsetMins   = Context.EventData.GetArrayView<uint64>("TransientAllocationOffsetMins");
	const auto TransientAllocationOffsetMaxs   = Context.EventData.GetArrayView<uint64>("TransientAllocationOffsetMaxs");
	const auto TransientAllocationMemoryRanges = Context.EventData.GetArrayView<uint16>("TransientAllocationMemoryRanges");
	check(TransientAllocationOffsetMins.Num() == TransientAllocationOffsetMaxs.Num() && TransientAllocationOffsetMaxs.Num() == TransientAllocationMemoryRanges.Num());

	TransientAllocations.SetNum(TransientAllocationOffsetMins.Num());

	for (int32 LocalIndex = 0; LocalIndex < TransientAllocationOffsetMins.Num(); ++LocalIndex)
	{
		TransientAllocations[LocalIndex].OffsetMin = TransientAllocationOffsetMins[LocalIndex];
		TransientAllocations[LocalIndex].OffsetMax = TransientAllocationOffsetMaxs[LocalIndex];
		TransientAllocations[LocalIndex].MemoryRangeIndex = TransientAllocationMemoryRanges[LocalIndex];
	}

	TransientAcquirePass = Context.EventData.GetValue<FRDGPassHandle>("TransientAcquirePass");
	TransientDiscardPass = Context.EventData.GetValue<FRDGPassHandle>("TransientDiscardPass");

	if (Passes.Num())
	{
		FirstPass = Passes[0];
		LastPass  = Passes.Last();
	}
}

FTexturePacket::FTexturePacket(const UE::Trace::IAnalyzer::FOnEventContext& Context)
	: FResourcePacket(Context)
	, Handle(SerializeHandle<FRDGTextureHandle>(Context.EventData, "Handle"))
	, NextOwnerHandle(SerializeHandle<FRDGTextureHandle>(Context.EventData, "NextOwnerHandle"))
{
	Desc.Flags = ETextureCreateFlags(Context.EventData.GetValue<uint64>("CreateFlags"));
	Desc.Dimension = ETextureDimension(Context.EventData.GetValue<uint16>("Dimension"));
	Desc.Format = EPixelFormat(Context.EventData.GetValue<uint16>("Format"));
	Desc.Extent.X = Context.EventData.GetValue<uint32>("ExtentX");
	Desc.Extent.Y = Context.EventData.GetValue<uint32>("ExtentY");
	Desc.Depth = Context.EventData.GetValue<uint16>("Depth");
	Desc.ArraySize = Context.EventData.GetValue<uint16>("ArraySize");
	Desc.NumMips = Context.EventData.GetValue<uint8>("NumMips");
	Desc.NumSamples = Context.EventData.GetValue<uint8>("NumSamples");

	Name += GetSizeName(SizeInBytes);
}

FBufferPacket::FBufferPacket(const UE::Trace::IAnalyzer::FOnEventContext& Context)
	: FResourcePacket(Context)
	, Handle(SerializeHandle<FRDGBufferHandle>(Context.EventData, "Handle"))
	, NextOwnerHandle(SerializeHandle<FRDGBufferHandle>(Context.EventData, "NextOwnerHandle"))
{
	Desc.Usage = EBufferUsageFlags(Context.EventData.GetValue<uint32>("UsageFlags"));
	Desc.BytesPerElement = Context.EventData.GetValue<uint32>("BytesPerElement");
	Desc.NumElements = Context.EventData.GetValue<uint32>("NumElements");

	SizeInBytes = Desc.BytesPerElement * Desc.NumElements;
	Name += GetSizeName(SizeInBytes);
}

FPassPacket::FPassPacket(const UE::Trace::IAnalyzer::FOnEventContext& Context)
	: FPacket(Context)
	, Textures(SerializeHandleArray<FRDGTextureHandle>(Context.EventData, "Textures"))
	, Buffers(SerializeHandleArray<FRDGBufferHandle>(Context.EventData, "Buffers"))
	, Handle(SerializeHandle<FRDGPassHandle>(Context.EventData, "Handle"))
	, GraphicsForkPass(SerializeHandle<FRDGPassHandle>(Context.EventData, "GraphicsForkPass"))
	, GraphicsJoinPass(SerializeHandle<FRDGPassHandle>(Context.EventData, "GraphicsJoinPass"))
	, Flags(ERDGPassFlags(Context.EventData.GetValue<uint16>("Flags")))
	, Pipeline(ERHIPipeline(Context.EventData.GetValue<uint8>("Pipeline")))
	, bCulled(Context.EventData.GetValue<bool>("IsCulled"))
	, bAsyncComputeBegin(Context.EventData.GetValue<bool>("IsAsyncComputeBegin"))
	, bAsyncComputeEnd(Context.EventData.GetValue<bool>("IsAsyncComputeEnd"))
	, bSkipRenderPassBegin(Context.EventData.GetValue<bool>("SkipRenderPassBegin"))
	, bSkipRenderPassEnd(Context.EventData.GetValue<bool>("SkipRenderPassEnd"))
	, bParallelExecuteBegin(Context.EventData.GetValue<bool>("IsParallelExecuteBegin"))
	, bParallelExecuteEnd(Context.EventData.GetValue<bool>("IsParallelExecuteEnd"))
	, bParallelExecute(Context.EventData.GetValue<bool>("IsParallelExecute"))
	, bParallelExecuteAllowed(Context.EventData.GetValue<bool>("IsParallelExecuteAllowed"))
	, bParallelExecuteAsyncAllowed(Context.EventData.GetValue<bool>("IsParallelExecuteAsyncAllowed"))
{}

static const uint64 PageSize = 1024;

FGraphPacket::FGraphPacket(TraceServices::ILinearAllocator& Allocator, const UE::Trace::IAnalyzer::FOnEventContext& Context)
	: FPacket(Context)
	, Scopes(Allocator, PageSize)
	, Passes(Allocator, PageSize)
	, Textures(Allocator, PageSize)
	, Buffers(Allocator, PageSize)
	, PassCount(Context.EventData.GetValue<uint16>("PassCount"))
{
	NormalizedPassDuration = (EndTime - StartTime) / double(PassCount);

	const auto CommitSizes = Context.EventData.GetArrayView<uint64>("TransientMemoryCommitSizes");
	const auto Capacities  = Context.EventData.GetArrayView<uint64>("TransientMemoryCapacities");
	const auto Flags       = Context.EventData.GetArrayView<uint8>("TransientMemoryFlags");
	check(CommitSizes.Num() == Capacities.Num() && Capacities.Num() == Flags.Num());

	uint64 CurrentOffset = 0;
	TransientMemoryRangeByteOffsets.Reserve(CommitSizes.Num());

	for (int32 Index = 0; Index < CommitSizes.Num(); ++Index)
	{
		auto& MemoryRange = TransientAllocationStats.MemoryRanges.AddDefaulted_GetRef();
		MemoryRange.CommitSize = CommitSizes[Index];
		MemoryRange.Capacity = Capacities[Index];
		MemoryRange.Flags = (FRHITransientAllocationStats::EMemoryRangeFlags)Flags[Index];

		TransientMemoryRangeByteOffsets.Emplace(CurrentOffset);
		CurrentOffset += MemoryRange.CommitSize;
	}
}

FRenderGraphProvider::FRenderGraphProvider(TraceServices::IAnalysisSession& InSession)
	: Session(InSession)
	, GraphTimeline(Session.GetLinearAllocator())
{}

void FRenderGraphProvider::AddGraph(const UE::Trace::IAnalyzer::FOnEventContext& Context, double& OutEndTime)
{
	CurrentGraph = MakeShared<FGraphPacket>(Session.GetLinearAllocator(), Context);
	SanitizeName(CurrentGraph->Name);

	OutEndTime = CurrentGraph->EndTime;
}

void FRenderGraphProvider::AddGraphEnd()
{
	const double EndTime = CurrentGraph->EndTime;
	const uint64 EventId = GraphTimeline.EmplaceBeginEvent(CurrentGraph->StartTime, MoveTemp(CurrentGraph));
	GraphTimeline.EndEvent(EventId, EndTime);
}

bool FRenderGraphProvider::CollectRedox(uint64& GraphIndex, uint64& ItemIndex, uint32 Limit, bool bDetail,
	TArray<TSharedRef<FJsonObject>>& Records) const
{
	Session.ReadAccessCheck();
	while (GraphIndex < GraphTimeline.GetEventCount() && Records.Num() < static_cast<int32>(Limit))
	{
		const FGraphPacket& Graph = *GraphTimeline.GetEvent(GraphIndex);
		const uint64 PassEnd = 1 + Graph.Passes.Num();
		const uint64 ScopeEnd = PassEnd + Graph.Scopes.Num();
		const uint64 TextureEnd = ScopeEnd + Graph.Textures.Num();
		const uint64 End = bDetail ? TextureEnd + Graph.Buffers.Num() : 1;
		TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
		TSharedRef<FJsonObject> Attributes = MakeShared<FJsonObject>();
		TSharedRef<FJsonObject> Links = MakeShared<FJsonObject>();
		Object->SetStringField(TEXT("GraphId"), LexToString(GraphIndex));
		Object->SetNumberField(TEXT("StartTimeSeconds"), Graph.StartTime);
		Object->SetNumberField(TEXT("EndTimeSeconds"), Graph.EndTime);
		Object->SetBoolField(TEXT("SyntheticTiming"), ItemIndex != 0);
		auto Number = [&](const TCHAR* Key, auto Value) { Attributes->SetStringField(Key, LexToString(Value)); };
		auto Flag = [&](const TCHAR* Key, bool Value) { Attributes->SetStringField(Key, Value ? TEXT("true") : TEXT("false")); };
		auto Handle = [&](const TCHAR* Key, auto Value)
		{
			if (Value.IsValid())
			{
				Number(Key, Value.GetIndex());
			}
		};
		auto Handles = [&](const TCHAR* Key, const auto& Values)
		{
			TArray<TSharedPtr<FJsonValue>> Ids;
			for (auto Value : Values)
			{
				if (Value.IsValid())
				{
					Ids.Add(MakeShared<FJsonValueString>(LexToString(Value.GetIndex())));
				}
			}
			Links->SetArrayField(Key, Ids);
		};
		const FResourcePacket* Resource = nullptr;
		if (ItemIndex == 0)
		{
			Object->SetStringField(TEXT("Kind"), TEXT("RdgGraph"));
			Object->SetStringField(TEXT("Name"), Graph.Name);
			Number(TEXT("PassCount"), Graph.PassCount);
			Number(TEXT("TextureCount"), Graph.Textures.Num());
			Number(TEXT("BufferCount"), Graph.Buffers.Num());
			uint64 CommitBytes = 0;
			uint64 CapacityBytes = 0;
			for (const auto& Range : Graph.TransientAllocationStats.MemoryRanges)
			{
				CommitBytes += Range.CommitSize;
				CapacityBytes += Range.Capacity;
			}
			Number(TEXT("TransientCommitBytes"), CommitBytes);
			Number(TEXT("TransientCapacityBytes"), CapacityBytes);
		}
		else if (ItemIndex < PassEnd)
		{
			const FPassPacket& Pass = Graph.Passes[ItemIndex - 1];
			Object->SetStringField(TEXT("Kind"), TEXT("RdgPass"));
			Object->SetStringField(TEXT("Name"), Pass.Name);
			Handle(TEXT("PassId"), Pass.Handle);
			Handle(TEXT("GraphicsForkPass"), Pass.GraphicsForkPass);
			Handle(TEXT("GraphicsJoinPass"), Pass.GraphicsJoinPass);
			Number(TEXT("Flags"), static_cast<uint32>(Pass.Flags));
			Number(TEXT("Pipeline"), static_cast<uint32>(Pass.Pipeline));
			Flag(TEXT("Culled"), Pass.bCulled);
			Flag(TEXT("AsyncComputeBegin"), Pass.bAsyncComputeBegin);
			Flag(TEXT("AsyncComputeEnd"), Pass.bAsyncComputeEnd);
			Flag(TEXT("SkipRenderPassBegin"), Pass.bSkipRenderPassBegin);
			Flag(TEXT("SkipRenderPassEnd"), Pass.bSkipRenderPassEnd);
			Flag(TEXT("ParallelExecute"), Pass.bParallelExecute);
			Flag(TEXT("ParallelExecuteBegin"), Pass.bParallelExecuteBegin);
			Flag(TEXT("ParallelExecuteEnd"), Pass.bParallelExecuteEnd);
			Flag(TEXT("ParallelExecuteAllowed"), Pass.bParallelExecuteAllowed);
			Flag(TEXT("ParallelExecuteAsyncAllowed"), Pass.bParallelExecuteAsyncAllowed);
			Handles(TEXT("Textures"), Pass.Textures);
			Handles(TEXT("Buffers"), Pass.Buffers);
		}
		else if (ItemIndex < ScopeEnd)
		{
			const FScopePacket& Scope = Graph.Scopes[ItemIndex - PassEnd];
			Object->SetStringField(TEXT("Kind"), TEXT("RdgScope"));
			Object->SetStringField(TEXT("Name"), Scope.Name);
			Object->SetNumberField(TEXT("Depth"), Scope.Depth);
			Handle(TEXT("FirstPass"), Scope.FirstPass);
			Handle(TEXT("LastPass"), Scope.LastPass);
		}
		else if (ItemIndex < TextureEnd)
		{
			const FTexturePacket& Texture = Graph.Textures[ItemIndex - ScopeEnd];
			Resource = &Texture;
			Object->SetStringField(TEXT("Kind"), TEXT("RdgTexture"));
			Handle(TEXT("ResourceId"), Texture.Handle);
			Handle(TEXT("PreviousOwner"), Texture.PrevousOwnerHandle);
			Handle(TEXT("NextOwner"), Texture.NextOwnerHandle);
			Number(TEXT("Width"), Texture.Desc.Extent.X);
			Number(TEXT("Height"), Texture.Desc.Extent.Y);
			Number(TEXT("Depth"), Texture.Desc.Depth);
			Number(TEXT("ArraySize"), Texture.Desc.ArraySize);
			Number(TEXT("Mips"), Texture.Desc.NumMips);
			Number(TEXT("Samples"), Texture.Desc.NumSamples);
			Number(TEXT("Format"), static_cast<uint32>(Texture.Desc.Format));
			Number(TEXT("Dimension"), static_cast<uint32>(Texture.Desc.Dimension));
			Number(TEXT("CreateFlags"), static_cast<uint64>(Texture.Desc.Flags));
		}
		else
		{
			const FBufferPacket& Buffer = Graph.Buffers[ItemIndex - TextureEnd];
			Resource = &Buffer;
			Object->SetStringField(TEXT("Kind"), TEXT("RdgBuffer"));
			Handle(TEXT("ResourceId"), Buffer.Handle);
			Handle(TEXT("PreviousOwner"), Buffer.PrevousOwnerHandle);
			Handle(TEXT("NextOwner"), Buffer.NextOwnerHandle);
			Number(TEXT("BytesPerElement"), Buffer.Desc.BytesPerElement);
			Number(TEXT("Elements"), Buffer.Desc.NumElements);
			Number(TEXT("UsageFlags"), static_cast<uint32>(Buffer.Desc.Usage));
		}
		if (Resource)
		{
			Object->SetStringField(TEXT("Name"), Resource->Name);
			Number(TEXT("SizeBytes"), Resource->SizeInBytes);
			Handle(TEXT("FirstPass"), Resource->FirstPass);
			Handle(TEXT("LastPass"), Resource->LastPass);
			Handle(TEXT("TransientAcquirePass"), Resource->TransientAcquirePass);
			Handle(TEXT("TransientDiscardPass"), Resource->TransientDiscardPass);
			Flag(TEXT("External"), Resource->bExternal);
			Flag(TEXT("Extracted"), Resource->bExtracted);
			Flag(TEXT("Culled"), Resource->bCulled);
			Flag(TEXT("TrackingSkipped"), Resource->bTrackingSkipped);
			Flag(TEXT("Transient"), Resource->bTransient);
			Flag(TEXT("TransientUntracked"), Resource->bTransientUntracked);
			Flag(TEXT("TransientCacheHit"), Resource->bTransientCacheHit);
			Handles(TEXT("Passes"), Resource->Passes);
			TArray<TSharedPtr<FJsonValue>> Allocations;
			for (const auto& Allocation : Resource->TransientAllocations)
			{
				Allocations.Add(MakeShared<FJsonValueString>(FString::Printf(TEXT("%u:%llu:%llu"),
					Allocation.MemoryRangeIndex, Allocation.OffsetMin, Allocation.OffsetMax)));
			}
			Links->SetArrayField(TEXT("TransientAllocationsRangeMinMax"), Allocations);
		}
		Object->SetObjectField(TEXT("Attributes"), Attributes);
		Object->SetObjectField(TEXT("Links"), Links);
		Records.Add(Object);
		if (++ItemIndex >= End)
		{
			++GraphIndex;
			ItemIndex = 0;
		}
	}
	return GraphIndex < GraphTimeline.GetEventCount();
}

void FRenderGraphProvider::AddScope(FScopePacket InScope)
{
	const FPassPacket& FirstPass = *CurrentGraph->GetPass(InScope.FirstPass);
	const FPassPacket& LastPass  = *CurrentGraph->GetPass(InScope.LastPass);

	InScope.Graph = CurrentGraph.Get();
	InScope.StartTime = FirstPass.StartTime;
	InScope.EndTime = LastPass.EndTime;

	CurrentGraph->ScopeDepth = FMath::Max(CurrentGraph->ScopeDepth, InScope.Depth);
	CurrentGraph->Scopes.EmplaceBack(InScope);
}

void FRenderGraphProvider::AddPass(FPassPacket InPass)
{
	InPass.Graph = CurrentGraph.Get();

	const double NormalizedPassDuration = CurrentGraph->NormalizedPassDuration;
	const uint32 PassIndex = CurrentGraph->Passes.Num();
	InPass.StartTime = CurrentGraph->StartTime + NormalizedPassDuration * double(PassIndex);
	InPass.EndTime = InPass.StartTime + NormalizedPassDuration;

	CurrentGraph->Passes.EmplaceBack(InPass);
}

void FRenderGraphProvider::SetupResource(FResourcePacket& Resource)
{
	Resource.Graph = CurrentGraph.Get();

	if (Resource.bCulled)
	{
		return;
	}

	const FPassPacket* FirstPass = CurrentGraph->GetPass(Resource.FirstPass);
	const FPassPacket* LastPass  = CurrentGraph->GetPass(Resource.LastPass);

	if (Resource.bExternal || Resource.bTransientUntracked)
	{
		FirstPass = CurrentGraph->GetProloguePass();
	}

	if (Resource.bExtracted || Resource.bTransientUntracked)
	{
		LastPass = CurrentGraph->GetEpiloguePass();
	}

	Resource.StartTime = FirstPass->StartTime;
	Resource.EndTime = LastPass->EndTime;
}

void FRenderGraphProvider::AddTexture(const FTexturePacket InTexture)
{
	FTexturePacket& Texture = CurrentGraph->Textures.EmplaceBack(InTexture);
	Texture.Index = CurrentGraph->Textures.Num() - 1;
	SetupResource(Texture);

	if (const FTexturePacket* const* PreviousOwnerPtr = CurrentGraph->TextureHandleToPreviousOwner.Find(Texture.Handle))
	{
		const FTexturePacket* PreviousOwner = *PreviousOwnerPtr;
		Texture.PrevousOwnerHandle = PreviousOwner->Handle;
	}

	if (Texture.NextOwnerHandle.IsValid())
	{
		CurrentGraph->TextureHandleToPreviousOwner.Emplace(Texture.NextOwnerHandle, &Texture);
	}
}

void FRenderGraphProvider::AddBuffer(const FBufferPacket InBuffer)
{
	FBufferPacket& Buffer = CurrentGraph->Buffers.EmplaceBack(InBuffer);
	Buffer.Index = CurrentGraph->Buffers.Num() - 1;
	SetupResource(Buffer);

	if (const FBufferPacket* const* PreviousOwnerPtr = CurrentGraph->BufferHandleToPreviousOwner.Find(Buffer.Handle))
	{
		const FBufferPacket* PreviousOwner = *PreviousOwnerPtr;
		Buffer.PrevousOwnerHandle = PreviousOwner->Handle;
	}

	if (Buffer.NextOwnerHandle.IsValid())
	{
		CurrentGraph->BufferHandleToPreviousOwner.Emplace(Buffer.NextOwnerHandle, &Buffer);
	}
}

} //namespace RenderGraphInsights
} //namespace UE