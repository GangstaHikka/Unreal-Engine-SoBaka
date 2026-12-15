// Andriy Kalysh - 2026. All Rights Reserved.

// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "TraceServices/Model/AnalysisSession.h"

class FJsonObject;

namespace X::Editor
{

class IRedoxRenderGraphProvider : public TraceServices::IProvider
{
public:
	virtual bool CollectRedox(uint64& GraphIndex, uint64& ItemIndex, uint32 Limit, bool bDetail, TArray<TSharedRef<FJsonObject>>& Records) const = 0;
};

} // namespace X::Editor
