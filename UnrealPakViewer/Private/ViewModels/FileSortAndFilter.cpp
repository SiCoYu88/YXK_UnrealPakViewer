#include "FileSortAndFilter.h"

#include "Misc/ScopeLock.h"
#include "PakAnalyzerModule.h"
#include "ViewModels/FileColumn.h"
#include "Widgets/SPakFileView.h"

namespace
{
	constexpr int64 Megabyte = 1024 * 1024;
	constexpr int64 SizeFilterUpperBounds[] = { 1 * Megabyte, 4 * Megabyte, 8 * Megabyte, 16 * Megabyte, 32 * Megabyte, 64 * Megabyte, 128 * Megabyte };

	int32 GetSizeFilterIndex(int64 FileSize)
	{
		for (int32 Index = 0; Index < UE_ARRAY_COUNT(SizeFilterUpperBounds); ++Index)
		{
			if (FileSize <= SizeFilterUpperBounds[Index])
			{
				return Index;
			}
		}

		return UE_ARRAY_COUNT(SizeFilterUpperBounds);
	}
}

void FFileSortAndFilterTask::DoWork()
{
	TSharedPtr<SPakFileView> PakFileViewPin = WeakPakFileView.Pin();
	if (!PakFileViewPin.IsValid())
	{
		return;
	}

	TArray<FPakFileEntryPtr> FilterResult;
	IPakAnalyzerModule::Get().GetPakAnalyzer()->GetFiles(CurrentSearchText, ClassFilterMap, IndexFilterMap, FilterResult);
	FilterResult.RemoveAll([this](const FPakFileEntryPtr& File)
	{
		const int32 SizeFilterIndex = GetSizeFilterIndex(File->PakEntry.UncompressedSize);
		return !SizeFilterMap.IsValidIndex(SizeFilterIndex) || !SizeFilterMap[SizeFilterIndex];
	});

	const FFileColumn* Column = PakFileViewPin->FindCoulum(CurrentSortedColumn);
	if (!Column)
	{
		return;
	}

	if (!Column->CanBeSorted())
	{
		return;
	}

	if (CurrentSortMode == EColumnSortMode::Ascending)
	{
		FilterResult.Sort(Column->GetAscendingCompareDelegate());
	}
	else
	{
		FilterResult.Sort(Column->GetDescendingCompareDelegate());
	}

	{
		FScopeLock Lock(&CriticalSection);
		Result = MoveTemp(FilterResult);
	}

	OnWorkFinished.ExecuteIfBound(CurrentSortedColumn, CurrentSortMode, CurrentSearchText);
}

void FFileSortAndFilterTask::SetWorkInfo(FName InSortedColumn, EColumnSortMode::Type InSortMode, const FString& InSearchText, const TMap<FName, bool>& InClassFilterMap, const TMap<int32, bool>& InIndexFilterMap, const TArray<bool>& InSizeFilterMap)
{
	CurrentSortedColumn = InSortedColumn;
	CurrentSortMode = InSortMode;
	CurrentSearchText = InSearchText;
	ClassFilterMap = InClassFilterMap;
	IndexFilterMap = InIndexFilterMap;
	SizeFilterMap = InSizeFilterMap;
}

void FFileSortAndFilterTask::RetriveResult(TArray<FPakFileEntryPtr>& OutResult)
{
	FScopeLock Lock(&CriticalSection);
	OutResult = MoveTemp(Result);
}
