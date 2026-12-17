#include "AssetParseThreadWorker.h"

#include "Async/ParallelFor.h"
#include "HAL/CriticalSection.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/RunnableThread.h"
#include "IPlatformFilePak.h"
#include "Misc/Compression.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"
#include "Serialization/Archive.h"
#include "Serialization/MemoryWriter.h"
#include "Serialization/MemoryReader.h"
#include "UObject/ObjectResource.h"
#include "UObject/ObjectVersion.h"
#include "UObject/PackageFileSummary.h"

#include "CommonDefines.h"
#include "ExtractThreadWorker.h"

class FAssetParseMemoryReader : public FMemoryReader
{
public:
	explicit FAssetParseMemoryReader(const TArray<FNameEntryId>& InNameMap, const TArray<uint8>& InBytes, bool bIsPersistent = false)
		: FMemoryReader(InBytes, bIsPersistent)
		, NameMap(InNameMap)
	{
	}

	FArchive& operator<<(FName& InName) override
	{
		FArchive& Ar = *this;
		int32 NameIndex = INDEX_NONE;
		Ar << NameIndex;
		int32 Number = 0;
		Ar << Number;

		if (!Ar.IsError() && NameMap.IsValidIndex(NameIndex) && Number >= 0)
		{
			// if the name wasn't loaded (because it wasn't valid in this context)
			FNameEntryId MappedName = NameMap[NameIndex];

			// simply create the name from the NameMap's name and the serialized instance number
			InName = FName::CreateFromDisplayId(MappedName, Number);
		}
		else
		{
			Ar.SetError();
		}

		return Ar;
	}

protected:
	const TArray<FNameEntryId>& NameMap;
};

static bool FindFullPath(const TArray<FObjectImport>& Imports, const TArray<FObjectExport>& Exports,
	FPackageIndex Index, const TCHAR* Separator, FName& OutPath)
{
	// Outer references can cross between the two tables. Avoid recursion on cyclic or deep chains.
	TArray<FPackageIndex, TInlineAllocator<8>> Visited;
	FString Path;
	while (!Index.IsNull())
	{
		if (Visited.Contains(Index))
		{
			return false;
		}
		Visited.Add(Index);

		FName Name;
		if (Index.IsImport() && Imports.IsValidIndex(Index.ToImport()))
		{
			const FObjectImport& Object = Imports[Index.ToImport()];
			Name = Object.ObjectName;
			Index = Object.OuterIndex;
		}
		else if (Index.IsExport() && Exports.IsValidIndex(Index.ToExport()))
		{
			const FObjectExport& Object = Exports[Index.ToExport()];
			Name = Object.ObjectName;
			Index = Object.OuterIndex;
		}
		else
		{
			return false;
		}

		Path = Path.IsEmpty() ? Name.ToString() : Name.ToString() + Separator + Path;
		if (Path.Len() >= NAME_SIZE)
		{
			return false;
		}
	}

	OutPath = *Path;
	return true;
}

static bool IsValidDependencyRange(const FObjectExport& Export, int32 NumDependencies)
{
	const int32 First = Export.FirstExportDependency;
	const int32 A = Export.SerializationBeforeSerializationDependencies;
	const int32 B = Export.CreateBeforeSerializationDependencies;
	const int32 C = Export.SerializationBeforeCreateDependencies;
	const int32 D = Export.CreateBeforeCreateDependencies;
	if (A < 0 || B < 0 || C < 0 || D < 0)
	{
		return false;
	}

	const int64 Count = int64(A) + B + C + D;
	return First == INDEX_NONE ? Count == 0 : First >= 0 && First + Count <= NumDependencies;
}

FAssetParseThreadWorker::FAssetParseThreadWorker()
	: Thread(nullptr)
{
}

FAssetParseThreadWorker::~FAssetParseThreadWorker()
{
	Shutdown();
}

bool FAssetParseThreadWorker::Init()
{
	return true;
}

uint32 FAssetParseThreadWorker::Run()
{
	UE_LOG(LogPakAnalyzer, Display, TEXT("Asset parse worker starts."));

	FCriticalSection Mutex;
	const static bool bForceSingleThread = false;
	const int32 TotalCount = Files.Num();

	TMultiMap<FName, FName> DependsMap;
	TMap<FName, FName> ClassMap;

	// Parse assets
	ParallelFor(TotalCount, [this, &DependsMap, &ClassMap, &Mutex](int32 InIndex){
		if (StopTaskCounter.GetValue() > 0)
		{
			return;
		}

		TArray<uint8> FileBuffer;
		bool SerializeSuccess = false;

		FPakFileEntryPtr File = Files[InIndex];
		if (!Summaries.IsValidIndex(File->OwnerPakIndex) || File->PakEntry.IsDeleteRecord())
		{
			return;
		}

		const FPakFileSumary& Summary = Summaries[File->OwnerPakIndex];
		const FString PakFilePath = Summary.PakFilePath;
		const int32 PakVersion = Summary.PakInfo.Version;
		const FAES::FAESKey AESKey = Summary.DecryptAESKey;

		if (OnReadAssetContent.IsBound())
		{
			OnReadAssetContent.Execute(File, SerializeSuccess, FileBuffer);
		}
		else
		{
			FArchive* ReaderArchive = IFileManager::Get().CreateFileReader(*PakFilePath);
			if (!ReaderArchive)
			{
				UE_LOG(LogPakAnalyzer, Warning, TEXT("Cannot open %s to parse %s"), *PakFilePath, *File->Path);
				return;
			}
			ReaderArchive->Seek(File->PakEntry.Offset);

			FPakEntry EntryInfo;
			EntryInfo.Serialize(*ReaderArchive, PakVersion);

			if (EntryInfo.IndexDataEquals(File->PakEntry))
			{
				FMemoryWriter Writer(FileBuffer, false, true);

				if (EntryInfo.CompressionMethodIndex == 0)
				{
					const int64 BufferSize = 8 * 1024 * 1024; // 8MB buffer for extracting
					void* Buffer = FMemory::Malloc(BufferSize);

					if (FExtractThreadWorker::BufferedCopyFile(Writer, *ReaderArchive, File->PakEntry, Buffer, BufferSize, AESKey))
					{
						SerializeSuccess = true;
					}

					FMemory::Free(Buffer);
				}
				else
				{
					uint8* PersistantCompressionBuffer = NULL;
					int64 CompressionBufferSize = 0;
					const bool bHasRelativeCompressedChunkOffsets = PakVersion >= FPakInfo::PakFile_Version_RelativeChunkOffsets;
					//// TODO:强制设置压缩格式
					//if (File->CompressionMethod == "Unknown")
					//{
					//	File->CompressionMethod = "Oodle";
					//}
					if (FExtractThreadWorker::UncompressCopyFile(Writer, *ReaderArchive, File->PakEntry, PersistantCompressionBuffer, CompressionBufferSize, AESKey, File->CompressionMethod, bHasRelativeCompressedChunkOffsets))
					{
						SerializeSuccess = true;
					}

					FMemory::Free(PersistantCompressionBuffer);
				}
			}

			ReaderArchive->Close();
			delete ReaderArchive;
		}

		auto SkipAsset = [&](const TCHAR* Reason)
		{
			UE_LOG(LogPakAnalyzer, Warning, TEXT("Skipping metadata for %s (%s) in %s"), *File->Path, Reason, *PakFilePath);
		};
		if (!SerializeSuccess)
		{
			SkipAsset(TEXT("read failed"));
			return;
		}

		// Only publish complete metadata. Keep any registry information if parsing fails.
		FAssetSummaryPtr Parsed = MakeShared<FAssetSummary>();
		FPackageFileSummary& Package = Parsed->PackageSummary;
		TArray<FNameEntryId> NameMap;
		FAssetParseMemoryReader Reader(NameMap, FileBuffer);
		Reader << Package;

		const auto TableFits = [&Reader](int32 Offset, int32 Count, int32 MinEntrySize)
		{
			return Count == 0 || (Count > 0 && Offset >= 0 && int64(Offset) + int64(Count) * MinEntrySize <= Reader.TotalSize());
		};
		if (Reader.IsError() || Package.Tag != PACKAGE_FILE_TAG || Package.TotalHeaderSize <= 0
			|| !TableFits(Package.NameOffset, Package.NameCount, 4)
			|| !TableFits(Package.ExportOffset, Package.ExportCount, 32)
			|| !TableFits(Package.ImportOffset, Package.ImportCount, 28)
			|| (Package.PreloadDependencyCount != INDEX_NONE &&
				!TableFits(Package.PreloadDependencyOffset, Package.PreloadDependencyCount, 4)))
		{
			SkipAsset(TEXT("invalid package header or table bounds"));
			return;
		}

		// Match FLinkerLoad before reading FObjectExport's optional script offsets.
		const uint32 PackageFlags = Package.GetPackageFlags();
		Reader.SetUseUnversionedPropertySerialization((PackageFlags & PKG_UnversionedProperties) != 0);
		Reader.SetIsLoadingFromCookedPackage((PackageFlags & PKG_Cooked) != 0);

		// The summary has already set the correct byte order.
		Reader.Seek(sizeof(int32));
		int32 LegacyFileVersion = -8;
		Reader << LegacyFileVersion;

		if (LegacyFileVersion >= -7)
		{
			// UE4 pak
			Reader.SetUEVer(FPackageFileVersion(VER_LATEST_ENGINE_UE4, EUnrealEngineObjectUE5Version::INITIAL_VERSION));
		}

		// Serialize Names
		const int32 NameCount = Package.NameCount;
		if (NameCount > 0)
		{
			NameMap.Reserve(NameCount);
		}

		FNameEntrySerialized NameEntry(ENAME_LinkerConstructor);
		Reader.Seek(Package.NameOffset);

		for (int32 i = 0; i < NameCount; ++i)
		{
			Reader << NameEntry;
			if (Reader.IsError())
			{
				SkipAsset(TEXT("invalid name"));
				return;
			}
			NameMap.Emplace(FName(NameEntry).GetDisplayIndex());

			if (NameEntry.bIsWide)
			{
				Parsed->Names.Add(MakeShared<FName>(NameEntry.WideName));
			}
			else
			{
				Parsed->Names.Add(MakeShared<FName>(NameEntry.AnsiName));
			}
		}
		Parsed->Names.Shrink();

		// Serialize Export Table
		TArray<FObjectExport> Exports;
		Exports.AddZeroed(Package.ExportCount);
		Reader.Seek(Package.ExportOffset);
		for (int32 i = 0; i < Package.ExportCount; ++i)
		{
			Reader << Exports[i];
			if (Reader.IsError() || !IsValidDependencyRange(Exports[i], FMath::Max(0, Package.PreloadDependencyCount)))
			{
				SkipAsset(TEXT("invalid export or dependency range"));
				return;
			}

			FObjectExportPtrType ExportEx = MakeShared<FObjectExportEx>();
			ExportEx->Index = i;
			ExportEx->ObjectName = Exports[i].ObjectName;
			ExportEx->SerialSize = Exports[i].SerialSize;
			ExportEx->SerialOffset = Exports[i].SerialOffset;
			ExportEx->bIsAsset = Exports[i].bIsAsset;
			ExportEx->bNotForClient = Exports[i].bNotForClient;
			ExportEx->bNotForServer = Exports[i].bNotForServer;

			Parsed->ObjectExports.Add(ExportEx);
		}
		Parsed->ObjectExports.Shrink();

		// Serialize Import Table
		TArray<FObjectImport> Imports;
		Imports.AddZeroed(Package.ImportCount);
		Reader.Seek(Package.ImportOffset);
		// Older cooked UE5 packages omit PackageName. The current engine reads
		// it even with editor data stripped, consuming 40 bytes instead of 32.
		const bool bCompactImports = Reader.IsFilterEditorOnly()
			&& Reader.UEVer() >= EUnrealEngineObjectUE5Version::OPTIONAL_RESOURCES
			&& int64(Package.ExportOffset) - Package.ImportOffset == int64(Package.ImportCount) * 32;
		for (int32 i = 0; i < Package.ImportCount; ++i)
		{
			FObjectImport& Import = Imports[i];
			if (bCompactImports)
			{
				Reader << Import.ClassPackage << Import.ClassName << Import.OuterIndex << Import.ObjectName << Import.bImportOptional;
			}
			else
			{
				Reader << Import;
			}
			if (Reader.IsError())
			{
				SkipAsset(TEXT("invalid import"));
				return;
			}

			FObjectImportPtrType ImportEx = MakeShared<FObjectImportEx>();
			ImportEx->Index = i;
			ImportEx->ObjectName = Imports[i].ObjectName;
			ImportEx->ClassPackage = Imports[i].ClassPackage;
			ImportEx->ClassName = Imports[i].ClassName;

			Parsed->ObjectImports.Add(ImportEx);
		}
		Parsed->ObjectImports.Shrink();

		FName MainObjectName = *FPaths::GetBaseFilename(File->Filename.ToString());
		FName MainClassObjectName = *FString::Printf(TEXT("%s_C"), *MainObjectName.ToString());
		FName MainObjectClassName = NAME_None;
		FName MainClassObjectClassName = NAME_None;
		FName AssetClass = NAME_None;

		// Parse Export Object Path
		for (int32 i = 0; i < Parsed->ObjectExports.Num(); ++i)
		{
			const FObjectExport& Export = Exports[i];
			FObjectExportPtrType& ExportEx = Parsed->ObjectExports[i];
			if (!FindFullPath(Imports, Exports, FPackageIndex::FromExport(i), TEXT("."), ExportEx->ObjectPath))
			{
				SkipAsset(TEXT("invalid or cyclic export path"));
				return;
			}

			ParseObjectName(Imports, Exports, Export.ClassIndex, ExportEx->ClassName);
			ParseObjectName(Imports, Exports, Export.TemplateIndex, ExportEx->TemplateObject);
			ParseObjectName(Imports, Exports, Export.SuperIndex, ExportEx->Super);

			FName ObjectName = *FPaths::GetBaseFilename(ExportEx->ObjectName.ToString());
			if (ObjectName == MainObjectName)
			{
				MainObjectClassName = ExportEx->ClassName;
			}
			else if (ObjectName == MainClassObjectName)
			{
				MainClassObjectClassName = ExportEx->ClassName;
			}

			if (ExportEx->bIsAsset)
			{
				AssetClass = ExportEx->ClassName;
			}
		}

		if (MainObjectClassName == NAME_None && MainClassObjectClassName == NAME_None)
		{
			if (Parsed->ObjectExports.Num() == 1)
			{
				MainObjectClassName = Parsed->ObjectExports[0]->ClassName;
			}
			else if (!AssetClass.IsNone())
			{
				MainObjectClassName = AssetClass;
			}
		}

		if (File->AssetSummary.IsValid())
		{
			Parsed->DependencyList = File->AssetSummary->DependencyList;
			Parsed->DependentList = File->AssetSummary->DependentList;
		}
		const bool bFillDependency = Parsed->DependencyList.Num() <= 0;
		for (int32 i = 0; i < Parsed->ObjectImports.Num(); ++i)
		{
			const FObjectImport& Import = Imports[i];
			FObjectImportPtrType& ImportEx = Parsed->ObjectImports[i];

			if (!FindFullPath(Imports, Exports, FPackageIndex::FromImport(i), TEXT("/"), ImportEx->ObjectPath))
			{
				SkipAsset(TEXT("invalid or cyclic import path"));
				return;
			}

			if (bFillDependency && Import.ClassName == "Package" && !ImportEx->ObjectPath.ToString().StartsWith(TEXT("/Script")))
			{
				FPackageInfoPtr Depends = MakeShared<FPackageInfo>();
				Depends->PackageName = ImportEx->ObjectPath;
				Parsed->DependencyList.Add(Depends);
			}
		}
		Parsed->DependencyList.Shrink();

		// Serialize Preload Dependency
		TArray<FPackageIndex> PreloadDependencies;
		if (Package.PreloadDependencyCount > 0)
		{
			PreloadDependencies.AddZeroed(Package.PreloadDependencyCount);
			Reader.Seek(Package.PreloadDependencyOffset);
			for (int32 i = 0; i < Package.PreloadDependencyCount; ++i)
			{
				Reader << PreloadDependencies[i];
			}

			if (Reader.IsError())
			{
				SkipAsset(TEXT("invalid preload table"));
				return;
			}

			for (int32 i = 0; i < Exports.Num(); ++i)
			{
				const FObjectExport& Export = Exports[i];
				// All four contiguous ranges were checked before reading the table.
				int32 RunningIndex = Export.FirstExportDependency;
				auto AddDependencies = [&](int32 Count, const TCHAR* Kind)
				{
					for (int32 j = 0; j < Count; ++j)
					{
						FName ObjectName;
						if (ParseObjectPath(Parsed, PreloadDependencies[RunningIndex++], ObjectName))
						{
							FPackageInfoPtr Depends = MakeShared<FPackageInfo>();
							Depends->PackageName = ObjectName;
							Depends->ExtraInfo = Kind;
							Parsed->ObjectExports[i]->DependencyList.Add(Depends);
						}
					}
				};
				AddDependencies(Export.SerializationBeforeSerializationDependencies, TEXT("Serialization Before Serialization"));
				AddDependencies(Export.CreateBeforeSerializationDependencies, TEXT("Create Before Serialization"));
				AddDependencies(Export.SerializationBeforeCreateDependencies, TEXT("Serialization Before Create"));
				AddDependencies(Export.CreateBeforeCreateDependencies, TEXT("Create Before Create"));
				Parsed->ObjectExports[i]->DependencyList.Shrink();
			}
		}

		FScopeLock ScopeLock(&Mutex);
		if (MainObjectClassName != NAME_None || MainClassObjectClassName != NAME_None)
		{
			ClassMap.Add(File->PackagePath, MainObjectClassName != NAME_None ? MainObjectClassName : MainClassObjectClassName);
		}
		if (bFillDependency)
		{
			for (const FPackageInfoPtr& Depends : Parsed->DependencyList)
			{
				DependsMap.Add(Depends->PackageName, File->PackagePath);
			}
		}
		File->AssetSummary = MoveTemp(Parsed);
	}, bForceSingleThread);

	// Parse depends
	ParallelFor(TotalCount, [this, &DependsMap](int32 InIndex) {
		if (StopTaskCounter.GetValue() > 0)
		{
			return;
		}

		FPakFileEntryPtr File = Files[InIndex];
		if (!File->AssetSummary.IsValid())
		{
			return;
		}
		if (File->AssetSummary->DependentList.Num() > 0)
		{
			return;
		}

		TArray<FName> Assets;
		DependsMap.MultiFind(File->PackagePath, Assets);

		for (const FName& Asset : Assets)
		{
			FPackageInfoPtr Depends = MakeShared<FPackageInfo>();
			Depends->PackageName = Asset;
			File->AssetSummary->DependentList.Add(Depends);
		}
		File->AssetSummary->DependentList.Shrink();
	}, bForceSingleThread);

	OnParseFinish.ExecuteIfBound(StopTaskCounter.GetValue() > 0, ClassMap);

	StopTaskCounter.Reset();

	UE_LOG(LogPakAnalyzer, Display, TEXT("Asset parse worker exits."));

	return 0;
}

void FAssetParseThreadWorker::Stop()
{
	StopTaskCounter.Increment();
	EnsureCompletion();
	StopTaskCounter.Reset();
}

void FAssetParseThreadWorker::Exit()
{

}

void FAssetParseThreadWorker::Shutdown()
{
	Stop();

	if (Thread)
	{
		UE_LOG(LogPakAnalyzer, Log, TEXT("Shutdown asset parse worker."));

		delete Thread;
		Thread = nullptr;
	}
}

void FAssetParseThreadWorker::EnsureCompletion()
{
	if (Thread)
	{
		Thread->WaitForCompletion();
	}
}

void FAssetParseThreadWorker::StartParse(TArray<FPakFileEntryPtr>& InFiles, TArray<FPakFileSumary>& InSummaries)
{
	Shutdown();

	UE_LOG(LogPakAnalyzer, Log, TEXT("Start asset parse worker, file count: %d."), InFiles.Num());

	Files = MoveTemp(InFiles);
	Summaries = MoveTemp(InSummaries);

	Thread = FRunnableThread::Create(this, TEXT("AssetParseThreadWorker"), 0, EThreadPriority::TPri_Highest);
}

bool FAssetParseThreadWorker::ParseObjectName(const TArray<FObjectImport>& Imports, const TArray<FObjectExport>& Exports, FPackageIndex Index, FName& OutObjectName)
{
	if (Index.IsImport())
	{
		const int32 RawIndex = Index.ToImport();
		if (Imports.IsValidIndex(RawIndex))
		{
			OutObjectName = Imports[RawIndex].ObjectName;
			return true;
		}
	}
	else if (Index.IsExport())
	{
		const int32 RawIndex = Index.ToExport();
		if (Exports.IsValidIndex(RawIndex))
		{
			OutObjectName = Exports[RawIndex].ObjectName;
			return true;
		}
	}

	return false;
}

bool FAssetParseThreadWorker::ParseObjectPath(FAssetSummaryPtr InSummary, FPackageIndex Index, FName& OutFullPath)
{
	if (Index.IsImport())
	{
		const int32 RawIndex = Index.ToImport();
		if (InSummary->ObjectImports.IsValidIndex(RawIndex))
		{
			OutFullPath = InSummary->ObjectImports[RawIndex]->ObjectPath;
			return true;
		}
	}
	else if (Index.IsExport())
	{
		const int32 RawIndex = Index.ToExport();
		if (InSummary->ObjectExports.IsValidIndex(RawIndex))
		{
			OutFullPath = InSummary->ObjectExports[RawIndex]->ObjectPath;
			return true;
		}
	}

	return false;
}
