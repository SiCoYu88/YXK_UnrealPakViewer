// Copyright 1998-2019 Epic Games, Inc. All Rights Reserved.

#include "UnrealAnalyzer.h"

FUnrealAnalyzer::FUnrealAnalyzer()
{
	IoStoreAnalyzer = MakeShared<FIoStoreAnalyzer>();
	PakAnalyzer = MakeShared<FPakAnalyzer>();
	
	Reset();
}

FUnrealAnalyzer::~FUnrealAnalyzer()
{
	Reset();

	IoStoreAnalyzer.Reset();
	PakAnalyzer.Reset();
}

bool FUnrealAnalyzer::LoadPakFiles(const TArray<FString>& InPakPaths, const TArray<FString>& InDefaultAESKeys, int32 ContainerStartIndex)
{
	bool bResult = true;

	TArray<FString> SharedDefaultAESKeys = InDefaultAESKeys;
	if (SharedDefaultAESKeys.Num() < InPakPaths.Num())
	{
		SharedDefaultAESKeys.SetNum(InPakPaths.Num());
	}

	auto ApplySharedAESKey = [&SharedDefaultAESKeys](const FString& InSharedAESKey)
	{
		if (InSharedAESKey.IsEmpty())
		{
			return;
		}

		for (FString& DefaultAESKey : SharedDefaultAESKeys)
		{
			if (DefaultAESKey.IsEmpty())
			{
				DefaultAESKey = InSharedAESKey;
			}
		}
	};

	for (const FString& DefaultAESKey : SharedDefaultAESKeys)
	{
		if (!DefaultAESKey.IsEmpty())
		{
			ApplySharedAESKey(DefaultAESKey);
			break;
		}
	}

	bool bHasPakFiles = false;
	bool bHasIoStoreFiles = false;
	for (const FString& PakPath : InPakPaths)
	{
		if (PakPath.EndsWith(TEXT(".pak"), ESearchCase::IgnoreCase))
		{
			bHasPakFiles = true;
		}
		else if (PakPath.EndsWith(TEXT(".ucas"), ESearchCase::IgnoreCase))
		{
			bHasIoStoreFiles = true;
		}
	}

	if (PakAnalyzer && bHasPakFiles)
	{
		bResult &= PakAnalyzer->LoadPakFiles(InPakPaths, SharedDefaultAESKeys);
		PakTreeRoots = PakAnalyzer->GetPakTreeRootNode();
		PakFileSummaries = PakAnalyzer->GetPakFileSumary();

		for (const FPakFileSumaryPtr& Summary : PakAnalyzer->GetPakFileSumary())
		{
			if (Summary.IsValid() && !Summary->DecryptAESKeyStr.IsEmpty())
			{
				ApplySharedAESKey(Summary->DecryptAESKeyStr);
				break;
			}
		}
	}
	
	if (IoStoreAnalyzer && bHasIoStoreFiles)
	{
		bResult &= IoStoreAnalyzer->LoadPakFiles(InPakPaths, SharedDefaultAESKeys, PakAnalyzer ? PakAnalyzer->GetPakFileSumary().Num() : 0);
		PakTreeRoots += IoStoreAnalyzer->GetPakTreeRootNode();
		PakFileSummaries += IoStoreAnalyzer->GetPakFileSumary();
	}

	FPakAnalyzerDelegates::OnPakLoadFinish.Broadcast();
	
	return bResult;
}

void FUnrealAnalyzer::ExtractFiles(const FString& InOutputPath, TArray<FPakFileEntryPtr>& InFiles)
{
	if (IoStoreAnalyzer)
	{
		IoStoreAnalyzer->ExtractFiles(InOutputPath, InFiles);
	}

	if (PakAnalyzer)
	{
		PakAnalyzer->ExtractFiles(InOutputPath, InFiles);
	}
}

void FUnrealAnalyzer::CancelExtract()
{
	if (IoStoreAnalyzer)
	{
		IoStoreAnalyzer->CancelExtract();
	}

	if (PakAnalyzer)
	{
		PakAnalyzer->CancelExtract();
	}
}

void FUnrealAnalyzer::SetExtractThreadCount(int32 InThreadCount)
{
	if (IoStoreAnalyzer)
	{
		IoStoreAnalyzer->SetExtractThreadCount(InThreadCount);
	}

	if (PakAnalyzer)
	{
		PakAnalyzer->SetExtractThreadCount(InThreadCount);
	}
}

void FUnrealAnalyzer::Reset()
{
	if (IoStoreAnalyzer)
	{
		IoStoreAnalyzer->Reset();
	}

	if (PakAnalyzer)
	{
		PakAnalyzer->Reset();
	}
}